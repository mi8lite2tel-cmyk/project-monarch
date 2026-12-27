#include "emit.h"

#include <llvm/ADT/SmallString.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <set>
#include <thread>

namespace monarch {
using namespace llvm;
namespace {

std::unique_ptr<TargetMachine> makeTarget(const BuildOptions& o) {
  std::string err;
  auto* t = TargetRegistry::lookupTarget(o.triple, err);
  if (!t) throw std::runtime_error(err);
  return std::unique_ptr<TargetMachine>(t->createTargetMachine(o.triple, o.cpu, "", {}, Reloc::PIC_, {}, CodeGenOptLevel::Default));
}

void compile(Module& m, TargetMachine& tm, const std::string& path, bool dumpIr) {
  m.setTargetTriple(tm.getTargetTriple().str());
  m.setDataLayout(tm.createDataLayout());
  std::string why;
  raw_string_ostream os(why);
  if (verifyModule(m, &os)) throw std::runtime_error("internal error, invalid IR: " + why);

  LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
  PassBuilder pb(&tm);
  pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam); pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cam, mam);
  pb.buildPerModuleDefaultPipeline(OptimizationLevel::O2).run(m, mam);

  std::error_code ec;
  if (dumpIr) { raw_fd_ostream ir(path + ".ll", ec); m.print(ir, nullptr); }
  raw_fd_ostream out(path, ec, sys::fs::OF_None);
  if (ec) throw std::runtime_error("cannot write " + path);
  legacy::PassManager pm;
  if (tm.addPassesToEmitFile(pm, out, nullptr, CodeGenFileType::ObjectFile)) throw std::runtime_error("target cannot emit objects");
  pm.run(m);
}

// Code monarchc cannot translate yet is handed to the runtime.
void emitStub(Module& m, uint64_t addr, uint64_t base) {
  if (auto* old = m.getFunction(functionName(addr))) old->setName("replaced");
  auto& c = m.getContext();
  IRBuilder<> b(c);
  auto* t = FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false);
  auto* fn = llvm::Function::Create(t, GlobalValue::ExternalLinkage, functionName(addr), m);
  fn->setVisibility(GlobalValue::HiddenVisibility);
  b.SetInsertPoint(BasicBlock::Create(c, "", fn));
  auto to = m.getOrInsertFunction("monarch_fallback", FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getInt64Ty()}, false));
  Value* a = base ? (Value*)b.getInt64(addr) : b.CreatePtrToInt(b.CreateConstGEP1_64(b.getInt8Ty(), imageSymbol(m), addr), b.getInt64Ty());
  b.CreateCall(to, {fn->getArg(0), a})->setTailCall();
  b.CreateRetVoid();
  if (auto* old = m.getFunction("replaced")) { old->replaceAllUsesWith(fn); old->eraseFromParent(); }
}

void emitData(Module& m, const ElfImage& img, const std::vector<uint64_t>& functions) {
  auto& c = m.getContext();
  IRBuilder<> b(c);
  Type *i64 = b.getInt64Ty(), *ptr = b.getPtrTy();
  auto define = [&](Constant* init, const char* name, bool constant) {
    auto* g = new GlobalVariable(m, init->getType(), constant, GlobalValue::ExternalLinkage, init, name);
    g->setVisibility(GlobalValue::HiddenVisibility);
    return g;
  };
  auto table = [&](StructType* t, std::vector<Constant*>& rows, const char* name, const char* count) {
    define(b.getInt64(rows.size()), count, true);
    if (rows.empty()) rows.push_back(Constant::getNullValue(t));
    define(ConstantArray::get(ArrayType::get(t, rows.size()), rows), name, true);
  };
  // The guest image sits next to the code, so rip-relative operands become ADRP+ADD.
  StringRef raw(reinterpret_cast<const char*>(img.bytes().data()), img.bytes().size());
  auto* image = define(ConstantDataArray::getString(c, raw, false), "__monarch_image", false);
  image->setAlignment(Align(16384));
  define(b.getInt64(raw.size()), "__monarch_image_size", true);
  define(b.getInt64(img.base()), "__monarch_image_base", true);

  std::vector<Constant*> rows;
  auto* ft = StructType::get(c, {i64, ptr});
  auto* sig = FunctionType::get(b.getVoidTy(), {ptr}, false);
  for (uint64_t a : functions)
    rows.push_back(ConstantStruct::get(ft, {b.getInt64(a - img.base()), cast<Constant>(m.getOrInsertFunction(functionName(a), sig).getCallee())}));
  table(ft, rows, "__monarch_functions", "__monarch_function_count");

  rows.clear();
  auto* rt = StructType::get(c, {i64, i64});
  for (auto& r : img.relocations) rows.push_back(ConstantStruct::get(rt, {b.getInt64(r.offset - img.base()), b.getInt64(r.addend - img.base())}));
  table(rt, rows, "__monarch_relocations", "__monarch_relocation_count");

  rows.clear();
  auto* it = StructType::get(c, {i64, ptr, i64});
  for (auto& r : img.imports) rows.push_back(ConstantStruct::get(it, {b.getInt64(r.offset - img.base()), b.CreateGlobalString(r.name, "", 0, &m), b.getInt64(r.addend)}));
  table(it, rows, "__monarch_imports", "__monarch_import_count");
}

}  // namespace

BuildReport build(const ElfImage& img, const BuildOptions& o) {
  auto t0 = std::chrono::steady_clock::now();
  InitializeAllTargetInfos(); InitializeAllTargets(); InitializeAllTargetMCs(); InitializeAllAsmPrinters();
  if (!o.outputDir.empty()) if (auto ec = sys::fs::create_directories(o.outputDir)) throw std::runtime_error(ec.message());

  // Function discovery: unwind entries, exported symbols, then every direct call target.
  std::set<uint64_t> seen;
  std::deque<uint64_t> queue;
  auto found = [&](uint64_t a) { if (img.isCode(a) && seen.insert(a).second) queue.push_back(a); };
  for (auto& [a, r] : img.unwindRanges()) found(a);
  for (auto& [n, a] : img.symbols) found(a);
  for (auto& r : img.relocations) if (img.isCode(r.addend) && !img.unwindRange(r.addend)) found(r.addend);
  std::map<uint64_t, Function> all;
  while (!queue.empty()) {
    uint64_t a = queue.front();
    queue.pop_front();
    auto& f = all[a] = buildCfg(img, a);
    for (uint64_t t : f.callees) found(t);
  }
  BuildReport rep;
  rep.functions = all.size();
  unsigned jobs = o.jobs ? o.jobs : std::max(1u, std::thread::hardware_concurrency());
  auto parallel = [&](size_t count, auto&& task) {
    std::atomic<size_t> next{0};
    std::mutex mu;
    std::string failure;
    auto worker = [&] {
      try {
        for (size_t n; (n = next++) < count;) task(n);
      } catch (std::exception& e) {
        std::lock_guard g(mu);
        if (failure.empty()) failure = e.what();
        next = count;
      }
    };
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < jobs; i++) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
    if (!failure.empty()) throw std::runtime_error(failure);
  };
  constexpr size_t kChunk = 64;
  std::mutex mu;

  // Pass 1: find out what the lifter cannot translate.
  std::vector<uint64_t> order;
  for (auto& [a, f] : all) order.push_back(a);
  std::set<uint64_t> unsupported;
  const Contracts none;
  parallel((order.size() + kChunk - 1) / kChunk, [&](size_t n) {
    LLVMContext c;
    Module m("probe", c);
    for (size_t i = n * kChunk; i < std::min(order.size(), (n + 1) * kChunk); i++) {
      LiftStats ignored;
      try {
        liftFunction(m, img, all.at(order[i]), none, o.lift, ignored);
      } catch (LiftError& e) {
        std::lock_guard g(mu);
        unsupported.insert(order[i]);
        rep.failures[e.what()]++;
      }
    }
  });
  rep.lifted = rep.functions - unsupported.size();

  // Pass 2: whole-program analysis of how functions use registers.
  ContractOptions co;
  co.observeAll = o.lift.keepFlags;
  Contracts contracts = deriveContracts(img, all, unsupported, co);
  std::vector<uint64_t> entries;  // functions reachable through monarch_dispatch
  std::vector<uint64_t> emitted;
  for (auto& [a, k] : contracts.functions) {
    if (k.proven) {
      rep.proven++;
      rep.averageIn += popcount(k.in);
      rep.averageOut += popcount(k.out);
      if (k.addressTaken) entries.push_back(a);
    } else {
      // Pieces of other functions look like broken functions of their own.
      if (!k.called && !k.addressTaken) { rep.dropped++; continue; }
      entries.push_back(a);
    }
    emitted.push_back(a);
  }
  if (rep.proven) { rep.averageIn /= rep.proven; rep.averageOut /= rep.proven; }
  rep.entries = entries.size();

  // Pass 3: generate code.
  size_t chunks = (emitted.size() + kChunk - 1) / kChunk;
  parallel(chunks + 1, [&](size_t n) {
    static thread_local std::unique_ptr<TargetMachine> tm;
    if (!tm) tm = makeTarget(o);
    LLVMContext c;
    Module m("monarch", c);
    LiftStats st;
    if (n == chunks) {
      emitData(m, img, entries);
    } else {
      for (size_t i = n * kChunk; i < std::min(emitted.size(), (n + 1) * kChunk); i++) {
        uint64_t a = emitted[i];
        if (!all.at(a).error.empty()) { emitStub(m, a, img.base()); continue; }
        LiftStats one;
        LiftOptions lo = o.lift;
        lo.holes = true;  // also for split-off parts that the analysis merged into this function
        try {
          liftFunction(m, img, all.at(a), contracts, lo, one);
        } catch (LiftError&) {
          emitStub(m, a, img.base());
        }
        st += one;
      }
      // Calls to addresses that are not code (corrupt or unusual input) go to the runtime.
      for (auto& fn : make_early_inc_range(m)) {
        unsigned long long a;
        if (!fn.isDeclaration() || sscanf(fn.getName().str().c_str(), "monarch_fn_%llx", &a) != 1) continue;
        if (seen.count(a)) { fn.setVisibility(GlobalValue::HiddenVisibility); continue; }
        fn.setName("dead");
        emitStub(m, a, img.base());
        auto* stub = m.getFunction(functionName(a));
        stub->setLinkage(GlobalValue::LinkOnceODRLinkage);
        fn.replaceAllUsesWith(stub);
        fn.eraseFromParent();
      }
    }
    if (!o.outputDir.empty()) compile(m, *tm, o.outputDir + "/part" + std::to_string(n) + ".o", o.dumpIr);
    std::lock_guard g(mu);
    rep.objects++;
    rep.stats += st;
  });
  rep.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return rep;
}

}  // namespace monarch
