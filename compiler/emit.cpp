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
  auto& c = m.getContext();
  IRBuilder<> b(c);
  auto* t = FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false);
  auto* fn = llvm::Function::Create(t, GlobalValue::ExternalLinkage, functionName(addr), m);
  fn->setVisibility(GlobalValue::HiddenVisibility);
  b.SetInsertPoint(BasicBlock::Create(c, "", fn));
  auto to = m.getOrInsertFunction("monarch_fallback", FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getInt64Ty()}, false));
  Value* a = b.CreatePtrToInt(b.CreateConstGEP1_64(b.getInt8Ty(), imageSymbol(m), addr - base), b.getInt64Ty());
  b.CreateCall(to, {fn->getArg(0), a})->setTailCall();
  b.CreateRetVoid();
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
  std::vector<Function> fns;
  while (!queue.empty()) {
    fns.push_back(buildCfg(img, queue.front()));
    queue.pop_front();
    for (uint64_t t : fns.back().callees) found(t);
  }

  BuildReport rep;
  rep.functions = fns.size();
  std::mutex mu;
  std::string failure;
  constexpr size_t kChunk = 64;
  size_t chunks = (fns.size() + kChunk - 1) / kChunk;
  std::atomic<size_t> next{0};
  auto worker = [&] {
    try {
      auto tm = makeTarget(o);
      for (size_t n; (n = next++) <= chunks;) {
        LLVMContext c;
        Module m("monarch", c);
        LiftStats st;
        std::map<std::string, size_t> failures;
        size_t ok = 0;
        if (n == chunks) {
          std::vector<uint64_t> all(seen.begin(), seen.end());
          emitData(m, img, all);
        } else {
          for (size_t i = n * kChunk; i < std::min(fns.size(), (n + 1) * kChunk); i++) {
            LiftStats one;
            try {
              liftFunction(m, img, fns[i], o.lift, one);
              ok++;
              st.instructions += one.instructions; st.heap += one.heap; st.stack += one.stack; st.constant += one.constant;
              st.indirectJumps += one.indirectJumps; st.resolvedJumps += one.resolvedJumps; st.importStubs += one.importStubs; st.misaligned += one.misaligned;
            } catch (LiftError& e) {
              failures[e.what()]++;
              if (auto* old = m.getFunction(functionName(fns[i].entry))) { old->setName("dead"); }
              emitStub(m, fns[i].entry, img.base());
              if (auto* old = m.getFunction("dead")) { old->replaceAllUsesWith(m.getFunction(functionName(fns[i].entry))); old->eraseFromParent(); }
            }
          }
        }
        // Calls to addresses that are not code (corrupt or unusual input) also go to the runtime.
        if (n < chunks)
          for (auto& fn : make_early_inc_range(m)) {
            unsigned long long a;
            if (fn.isDeclaration() && sscanf(fn.getName().str().c_str(), "monarch_fn_%llx", &a) == 1) {
              if (!seen.count(a)) { fn.setName("dead"); emitStub(m, a, img.base()); fn.replaceAllUsesWith(m.getFunction(functionName(a))); m.getFunction(functionName(a))->setLinkage(GlobalValue::LinkOnceODRLinkage); fn.eraseFromParent(); }
              else fn.setVisibility(GlobalValue::HiddenVisibility);
            }
          }
        if (!o.outputDir.empty()) compile(m, *tm, o.outputDir + "/part" + std::to_string(n) + ".o", o.dumpIr);
        std::lock_guard g(mu);
        rep.lifted += ok;
        rep.objects++;
        for (auto& [k, v] : failures) rep.failures[k] += v;
        rep.stats.instructions += st.instructions; rep.stats.heap += st.heap; rep.stats.stack += st.stack; rep.stats.constant += st.constant;
        rep.stats.indirectJumps += st.indirectJumps; rep.stats.resolvedJumps += st.resolvedJumps; rep.stats.importStubs += st.importStubs; rep.stats.misaligned += st.misaligned;
      }
    } catch (std::exception& e) {
      std::lock_guard g(mu);
      if (failure.empty()) failure = e.what();
      next = chunks + 1;
    }
  };
  unsigned jobs = o.jobs ? o.jobs : std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;
  for (unsigned i = 0; i < jobs; i++) pool.emplace_back(worker);
  for (auto& t : pool) t.join();
  if (!failure.empty()) throw std::runtime_error(failure);
  rep.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return rep;
}

}  // namespace monarch
