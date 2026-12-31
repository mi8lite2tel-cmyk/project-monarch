#include "emit.h"

#include "../runtime/guest_state.h"
#ifdef MONARCH_DRAFT
#include "draft.h"
#endif
#include "parallel.h"
#include "saved.h"

#include <llvm/ADT/SmallString.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/ReplaceConstant.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/DeadStoreElimination.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/GVN.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>

#include <malloc.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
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
  // Android's C library keeps its shadow call stack in x18.
  return std::unique_ptr<TargetMachine>(t->createTargetMachine(o.triple, o.cpu, "+reserve-x18", {}, Reloc::PIC_, {}, CodeGenOptLevel::Default));
}

// The compiler of the program has optimised this code already. What is left to do
// comes from the translation: addresses that are calculated twice, values that pass
// through GuestState or the x86 stack, conditions made of flags. The usual -O2 took
// three times as long and made programs less than 1% faster.
FunctionPassManager passes() {
  FunctionPassManager pm;
  auto combine = [&] { pm.addPass(InstCombinePass()); };
  pm.addPass(EarlyCSEPass(true));
  combine();
  pm.addPass(SimplifyCFGPass());
  pm.addPass(GVNPass());
  pm.addPass(DSEPass());
  combine();
  pm.addPass(SimplifyCFGPass());
  pm.addPass(ADCEPass());
  return pm;
}

// Little is worth its time in a draft. InstCombinePass would save another seventh of the
// instructions that a program executes, but take as long as TPDE itself.
[[maybe_unused]] FunctionPassManager draftPasses() {
  FunctionPassManager pm;
  pm.addPass(EarlyCSEPass(true));
  pm.addPass(SimplifyCFGPass());
  pm.addPass(ADCEPass());
  return pm;
}

void optimise(Module& m, TargetMachine& tm, FunctionPassManager pm) {
  LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
  PassBuilder pb(&tm);
  pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam); pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cam, mam);
  createModuleToFunctionPassAdaptor(std::move(pm)).run(m, mam);
}

void dump(const Module& m, const std::string& path) {
  std::error_code ec;
  raw_fd_ostream ir(path + ".ll", ec);
  m.print(ir, nullptr);
}

// Under its real name only when it is complete: a phone may stop the app at any moment.
void writeObject(const std::string& path, function_ref<void(raw_pwrite_stream&)> content) {
  std::error_code ec;
  raw_fd_ostream out(path + ".new", ec, sys::fs::OF_None);
  if (ec) throw std::runtime_error("cannot write " + path);
  content(out);
  out.close();
  if (out.has_error() || sys::fs::rename(path + ".new", path)) throw std::runtime_error("cannot write " + path);
}

void verify(const Module& m) {
  std::string why;
  raw_string_ostream os(why);
  if (verifyModule(m, &os)) throw std::runtime_error("internal error, invalid IR: " + why);
}

void prepare(Module& m, TargetMachine& tm, const BuildOptions& o) {
  m.setTargetTriple(tm.getTargetTriple().str());
  m.setDataLayout(tm.createDataLayout());
  // To x86 address 0 is like any other. LLVM would delete the access and what follows it.
  for (auto& f : m) if (!f.isDeclaration()) f.addFnAttr(Attribute::NullPointerIsValid);
  if (o.check) verify(m);
}

void compile(Module& m, TargetMachine& tm, const std::string& path, const BuildOptions& o) {
  optimise(m, tm, passes());
  if (o.dumpIr) dump(m, path);
  writeObject(path, [&](raw_pwrite_stream& out) {
    legacy::PassManager pm;
    if (tm.addPassesToEmitFile(pm, out, nullptr, CodeGenFileType::ObjectFile, !o.check)) throw std::runtime_error("target cannot emit objects");
    pm.run(m);
  });
}

[[maybe_unused]] size_t countFunctions(const Module& m) { return size_t(count_if(m, [](auto& f) { return !f.isDeclaration(); })); }

// The functions of one part, in one or two objects.
void compilePart(Module& m, TargetMachine& tm, const std::string& path, const BuildOptions& o, const std::vector<uint64_t>& functions, bool drafted, std::atomic<size_t>& drafts) {
  prepare(m, tm, o);
#ifdef MONARCH_DRAFT
  if (drafted) {
    if (auto rest = takeForLlvm(m, o.hot)) compile(*rest, tm, path.substr(0, path.size() - 2) + ".full.o", o);
    optimise(m, tm, draftPasses());
    addCounters(m, functions);
    for (auto& f : m) if (!f.isDeclaration() && f.hasExternalLinkage()) f.setLinkage(GlobalValue::WeakAnyLinkage);  // refine() makes better ones
    if (o.check) verify(m);
    if (o.dumpIr) dump(m, path);
    std::string object;
    if (draft(m, object)) {
      drafts += countFunctions(m);
      return writeObject(path, [&](raw_pwrite_stream& out) { out << object; });
    }
    if (o.check) throw std::runtime_error("internal error, TPDE has no code for something in " + path);
  }
#else
  (void)functions, (void)drafted, (void)drafts;
#endif
  compile(m, tm, path, o);
}

llvm::Function* newEntry(Module& m, uint64_t addr) {
  if (auto* old = m.getFunction(functionName(addr))) old->setName("replaced");
  auto& c = m.getContext();
  IRBuilder<> b(c);
  auto* t = FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false);
  auto* fn = llvm::Function::Create(t, GlobalValue::ExternalLinkage, functionName(addr), m);
  fn->setVisibility(GlobalValue::HiddenVisibility);
  fn->setUWTableKind(UWTableKind::Sync);
  if (auto* old = m.getFunction("replaced")) { old->replaceAllUsesWith(fn); old->eraseFromParent(); }
  return fn;
}

// Code monarchc cannot translate yet is handed to the runtime.
void emitStub(Module& m, uint64_t addr, uint64_t base) {
  auto* fn = newEntry(m, addr);
  IRBuilder<> b(BasicBlock::Create(m.getContext(), "", fn));
  auto to = m.getOrInsertFunction("monarch_fallback", FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getInt64Ty()}, false));
  Value* a = base ? (Value*)b.getInt64(addr) : b.CreatePtrToInt(b.CreateConstGEP1_64(b.getInt8Ty(), imageSymbol(m), addr), b.getInt64Ty());
  b.CreateCall(to, {fn->getArg(0), a})->setTailCall();
  b.CreateRetVoid();
}

// A function that a routine of the runtime replaces. It returns like x86 `ret`.
void emitReplacement(Module& m, uint64_t addr, const std::string& routine) {
  auto* fn = newEntry(m, addr);
  IRBuilder<> b(BasicBlock::Create(m.getContext(), "", fn));
  Value* s = fn->getArg(0);
  b.CreateCall(m.getOrInsertFunction(routine, FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false)), {s});
  Value* spField = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), s, offsetof(GuestState, gpr) + 8 * G_RSP);
  Value* sp = b.CreateLoad(b.getInt64Ty(), spField);
  b.CreateStore(b.CreateAlignedLoad(b.getInt64Ty(), b.CreateIntToPtr(sp, b.getPtrTy()), Align(1)), b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), s, offsetof(GuestState, rip)));
  b.CreateStore(b.CreateAdd(sp, b.getInt64(8)), spField);
  b.CreateRetVoid();
}

void initialise() { InitializeAllTargetInfos(); InitializeAllTargets(); InitializeAllTargetMCs(); InitializeAllAsmPrinters(); }

unsigned jobsOf(const BuildOptions& o) { return o.jobs ? o.jobs : std::max(1u, std::thread::hardware_concurrency()); }

// The target of the thread that asks.
TargetMachine& targetOf(const BuildOptions& o) {
  static thread_local std::unique_ptr<TargetMachine> tm;
  if (!tm || tm->getTargetTriple().str() != o.triple) tm = makeTarget(o);
  return *tm;
}

// Puts the function at `a` into the module.
void emitFunction(Module& m, const ElfImage& img, uint64_t a, Function& f, const Contracts& contracts, const LiftOptions& how, LiftStats& stats) {
  if (auto r = contracts.specials.replaced.find(a); r != contracts.specials.replaced.end()) return emitReplacement(m, a, r->second);
  if (!f.error.empty()) return emitStub(m, a, img.base());
  LiftStats one;
  LiftOptions lo = how;
  lo.holes = true;  // also for split-off parts that the analysis merged into this function
  Unpacked code(f, img);
  try {
    liftFunction(m, img, f, contracts, lo, one);
  } catch (LiftError&) {
    emitStub(m, a, img.base());
  }
  stats += one;
}

// Calls to addresses that are not code (corrupt or unusual input) go to the runtime.
void stubMissing(Module& m, const ElfImage& img, const Contracts& contracts) {
  for (auto& fn : make_early_inc_range(m)) {
    unsigned long long a;
    if (!fn.isDeclaration() || sscanf(fn.getName().str().c_str(), "monarch_fn_%llx", &a) != 1) continue;
    if (contracts.functions.count(a)) { fn.setVisibility(GlobalValue::HiddenVisibility); continue; }
    fn.setName("dead");
    emitStub(m, a, img.base());
    auto* stub = m.getFunction(functionName(a));
    stub->setLinkage(GlobalValue::LinkOnceODRLinkage);
    fn.replaceAllUsesWith(stub);
    fn.eraseFromParent();
  }
}

void emitData(Module& m, const ElfImage& img, const std::vector<uint64_t>& functions, const std::vector<uint64_t>& counted, const Contracts& contracts, bool program) {
  auto& c = m.getContext();
  IRBuilder<> b(c);
  auto *i32 = b.getInt32Ty(), *i64 = b.getInt64Ty();
  auto* ptr = b.getPtrTy();
  auto table = [&](StructType* t, const std::vector<Constant*>& rows) -> Constant* {
    if (rows.empty()) return ConstantPointerNull::get(ptr);
    auto* type = ArrayType::get(t, rows.size());
    return new GlobalVariable(m, type, true, GlobalValue::InternalLinkage, ConstantArray::get(type, rows), "");
  };
  // The guest image sits next to the code, so rip-relative operands become ADRP+ADD.
  constexpr uint64_t kPage = 16384;
  uint64_t size = (img.bytes().size() + kPage - 1) / kPage * kPage;
  auto* imageType = ArrayType::get(b.getInt8Ty(), size);
  Constant* content = ConstantAggregateZero::get(imageType);
  if (!program) {
    std::vector<uint8_t> bytes = img.bytes();
    bytes.resize(size);
    content = ConstantDataArray::get(c, bytes);
  }
  auto* image = new GlobalVariable(m, imageType, false, GlobalValue::ExternalLinkage, content, "__monarch_image");
  image->setVisibility(GlobalValue::HiddenVisibility);
  image->setAlignment(Align(kPage));

  auto* type = StructType::get(c, {i32, i32, i64, ptr, i64, i64, ptr, i64, ptr, i64, ptr, i64, ptr, i64, ptr, ptr, i64, i64});
  auto* used = m.getNamedGlobal("monarch_module");  // by functions in the same object, see translatePiece
  auto* module = new GlobalVariable(m, type, false, GlobalValue::ExternalLinkage, nullptr, "monarch_module");
  if (used) used->replaceAllUsesWith(module), used->eraseFromParent(), module->setName("monarch_module");
  module->setVisibility(GlobalValue::HiddenVisibility);

  std::vector<Constant*> relocations, imports;
  auto* sig = FunctionType::get(b.getVoidTy(), {ptr}, false);
  auto* entryType = StructType::get(c, {i32, i32});
  auto* entriesType = ArrayType::get(entryType, functions.size());
  auto* entries = new GlobalVariable(m, entriesType, true, GlobalValue::InternalLinkage, nullptr, "");
  std::vector<Constant*> rows;
  for (uint64_t a : functions) {
    auto* fn = cast<llvm::Function>(m.getOrInsertFunction(functionName(a), sig).getCallee());
    fn->setVisibility(GlobalValue::HiddenVisibility);
    Constant* at[] = {b.getInt64(0), b.getInt64(rows.size()), b.getInt32(1)};
    rows.push_back(ConstantStruct::get(entryType, {b.getInt32(uint32_t(a - img.base())), distance(fn, ConstantExpr::getInBoundsGetElementPtr(entriesType, entries, at))}));
  }
  entries->setInitializer(ConstantArray::get(entriesType, rows));
  std::vector<uint64_t> offered;
  for (uint64_t a : functions) if (auto* k = contracts.proven(a); k && k->offered) offered.push_back(a);
  auto* offerType = StructType::get(c, {i32, i32, i32, i32});
  auto* offersType = ArrayType::get(offerType, offered.size());
  auto* offers = new GlobalVariable(m, offersType, true, GlobalValue::InternalLinkage, nullptr, "");
  rows.clear();
  for (uint64_t a : offered) {
    // The type does not matter here, only the address is used.
    auto* fn = cast<llvm::Function>(m.getOrInsertFunction(bodyName(a), sig).getCallee());
    fn->setVisibility(GlobalValue::HiddenVisibility);
    Constant* at[] = {b.getInt64(0), b.getInt64(rows.size()), b.getInt32(1)};
    auto* k = contracts.proven(a);
    rows.push_back(ConstantStruct::get(offerType, {b.getInt32(uint32_t(a - img.base())), distance(fn, ConstantExpr::getInBoundsGetElementPtr(offersType, offers, at)), b.getInt32(k->in), b.getInt32(k->out)}));
  }
  offers->setInitializer(ConstantArray::get(offersType, rows));
  auto* relocationType = StructType::get(c, {i64, i64});
  auto* importType = StructType::get(c, {i64, ptr, i64});
  if (!program) {
    for (auto& r : img.relocations) relocations.push_back(ConstantStruct::get(relocationType, {b.getInt64(r.offset - img.base()), b.getInt64(r.addend - img.base())}));
    for (auto& r : img.imports) imports.push_back(ConstantStruct::get(importType, {b.getInt64(r.offset - img.base()), b.CreateGlobalString(r.name, "", 0, &m), b.getInt64(r.addend)}));
  }
  Constant *offsets = ConstantPointerNull::get(ptr), *counts = offsets;
  if (!counted.empty()) {
    std::vector<uint32_t> list;
    for (uint64_t a : counted) list.push_back(uint32_t(a - img.base()));
    auto* content = ConstantDataArray::get(c, list);
    offsets = new GlobalVariable(m, content->getType(), true, GlobalValue::InternalLinkage, content, "");
    auto* zero = ConstantAggregateZero::get(ArrayType::get(i64, counted.size()));
    auto* room = new GlobalVariable(m, zero->getType(), false, GlobalValue::ExternalLinkage, zero, "monarch_counts");
    room->setVisibility(GlobalValue::HiddenVisibility);
    counts = room;
  }
  module->setInitializer(ConstantStruct::get(type, {
      b.getInt32(MONARCH_ABI), b.getInt32(program), b.getInt64(img.fileHash()), image, b.getInt64(size), b.getInt64(img.base()),
      entries, b.getInt64(functions.size()), table(relocationType, relocations), b.getInt64(relocations.size()),
      table(importType, imports), b.getInt64(imports.size()), offers, b.getInt64(offered.size()), offsets, counts, b.getInt64(counted.size()), b.getInt64(0)}));
  // The only symbol a shared module exports.
  if (program) new GlobalVariable(m, ptr, true, GlobalValue::ExternalLinkage, module, "monarch_export");
}

// The parts of a file that were translated later do not lie next to its image. The runtime
// writes its address into their MonarchModule before it calls them.
void loadImageAddress(Module& m) {
  auto* image = m.getNamedGlobal("__monarch_image");
  if (!image) return;
  convertUsersOfConstantsToInstructions({image});
  for (auto& f : m) {
    if (f.isDeclaration()) continue;
    Instruction* load = nullptr;
    image->replaceUsesWithIf(PoisonValue::get(image->getType()), [&](Use& u) {
      auto* user = dyn_cast<Instruction>(u.getUser());
      if (!user || user->getFunction() != &f) return false;
      if (!load) {
        IRBuilder<> b(&f.getEntryBlock(), f.getEntryBlock().begin());
        load = b.CreateLoad(b.getPtrTy(), b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), moduleSymbol(m), offsetof(MonarchModule, base)));
      }
      u.set(load);
      return false;
    });
  }
}

// ---- contracts of functions that other files call

struct Offer { RegSet in = 0, out = 0; bool usesReturnAddress = false; };

// First file wins, like in the search of the system loader.
std::map<std::string, Offer> readOffers(const std::vector<std::string>& files) {
  std::map<std::string, Offer> all;
  for (auto& f : files) {
    std::ifstream in(f);
    if (!in) throw std::runtime_error("cannot open " + f);
    std::string name;
    for (Offer o; in >> name >> std::hex >> o.in >> o.out >> o.usesReturnAddress;) all.insert({name, o});
  }
  return all;
}

// One line per exported function: name, registers in and out, whether it looks
// at its return address. Without a contract nothing is known, so it might.
void writeOffers(const ElfImage& img, const Contracts& contracts, const std::string& path) {
  std::ofstream out(path);
  for (auto& [name, a] : img.symbols) {
    auto k = contracts.functions.find(a);
    if (k == contracts.functions.end() || img.resolvers.count(a)) continue;
    out << name << std::hex;
    if (k->second.offered) out << ' ' << k->second.in << ' ' << k->second.out << " 0\n"; else out << " 0 0 1\n";
  }
  if (!out) throw std::runtime_error("cannot write " + path);
}

Contract expected(RegSet in, RegSet out) {
  Contract k;
  k.proven = true;
  k.in = in;
  k.out = out;
  k.writes = ~(kReturnRegs | kCalleeSaved) | out;
  return k;
}

}  // namespace

void readMisaligned(const std::string& path, LiftOptions& o) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  for (std::string line; std::getline(in, line);) {
    size_t end;
    uint64_t a = std::stoull(line, &end, 16);
    if (end == line.size()) o.misaligned.insert(a); else o.misalignedKinds.insert({a, line.substr(end + 1)});
  }
}

void readHot(const std::string& path, std::set<uint64_t>& hot) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  for (uint64_t a; in >> std::hex >> a; in.ignore(1000, '\n')) hot.insert(a);
  if (!in.eof()) throw std::runtime_error(path + " is not a list of functions");
}

BuildReport build(const ElfImage& img, const BuildOptions& o) {
  auto t0 = std::chrono::steady_clock::now();
#ifndef MONARCH_DRAFT
  if (o.draft) throw std::runtime_error("this monarchc was built without TPDE and makes no drafts");
#endif
  initialise();
  if (!o.outputDir.empty()) if (auto ec = sys::fs::create_directories(o.outputDir)) throw std::runtime_error(ec.message());

  BuildReport rep;
  const unsigned jobs = jobsOf(o);
  constexpr size_t kChunk = 64;
  std::mutex mu;

  // Pass 1: find the functions, and what the lifter cannot translate. They start at unwind
  // entries, exported symbols, then at every direct call target, and at addresses taken by
  // the code itself. Assembly often has no unwind entries; where there is one, only its
  // start is a function.
  std::set<uint64_t> seen, byAddress, unsupported;
  std::vector<uint64_t> next;  // not looked at yet
  auto found = [&](uint64_t a) { if (img.isCode(a) && seen.insert(a).second) next.push_back(a); };
  for (auto& [a, r] : img.unwindRanges()) found(a);
  for (auto& [n, a] : img.symbols) found(a);
  for (uint64_t a : img.exported) found(a);
  for (auto& r : img.relocations) if (img.isCode(r.addend) && !img.unwindRange(r.addend)) found(r.addend);
  std::map<uint64_t, Function> all;
  std::map<uint64_t, LiftError> errors;
  Probe probe(img, o.lift);
  while (!next.empty()) {
    const std::vector<uint64_t> now = std::move(next);
    next.clear();
    std::vector<Function> functions(now.size());
    std::vector<std::vector<uint64_t>> taken(now.size());
    parallel(jobs, now.size(), [&](size_t n) {
      Function& f = functions[n] = buildCfg(img, now[n]);
      for (auto& [at, i] : f.insns) {
        auto& o = i.op[1];
        uint64_t t = 0;
        if (i.d.mnemonic == ZYDIS_MNEMONIC_LEA && o.mem.base == ZYDIS_REGISTER_RIP) t = i.next() + o.mem.disp.value;
        else if (img.fixed() && i.d.mnemonic == ZYDIS_MNEMONIC_MOV && o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) t = o.imm.value.u;
        if (t && img.isCode(t) && !img.unwindRange(t)) taken[n].push_back(t);
      }
      try {
        probe.check(f);
      } catch (LiftError& e) {
        std::lock_guard g(mu);
        errors.emplace(now[n], e);
      }
      f.pack();
    });
    for (size_t n = 0; n < now.size(); n++) {
      Function& f = all[now[n]] = std::move(functions[n]);
      for (uint64_t t : f.callees) { found(t); byAddress.erase(t); }
      for (uint64_t t : f.threadStarts) found(t);
      for (uint64_t t : taken[n]) if (!seen.count(t)) { found(t); byAddress.insert(t); }
    }
  }
  // Assembly keeps constants between its functions: those do not decode.
  for (uint64_t a : byAddress) if (auto f = all.find(a); f != all.end() && f->second.errorAt) all.erase(f);
  rep.functions = all.size();
  for (auto& [a, e] : errors) {
    if (!all.count(a)) continue;
    unsupported.insert(a);
    auto& f = rep.failures[e.what()];
    if (!f.functions++ || e.at < f.example) f.example = e.at;
  }
  rep.lifted = rep.functions - unsupported.size();

  // Pass 2: whole-program analysis of how functions use registers.
  ContractOptions co;
  co.jobs = jobs;
  co.observeAll = o.lift.keepFlags;
  co.specials = findSpecials(img, all);
  auto offers = readOffers(o.needs);
  for (auto& i : img.imports) if (auto it = offers.find(i.name); it != offers.end()) co.usesReturnAddress[i.offset] = it->second.usesReturnAddress;
  for (auto& r : img.relocations) if (all.count(r.addend)) co.ownSlots[r.offset] = r.addend;
  Contracts contracts = deriveContracts(img, all, unsupported, co);
  if (o.program && !o.lift.keepFlags) {
    std::set<uint64_t> exported(img.exported.begin(), img.exported.end());
    for (auto& [a, k] : contracts.functions)
      k.offered = exported.count(a) && k.proven && k.addressTaken && !k.usesReturnAddress && !(k.out & kCalleeSaved) && !co.specials.replaced.count(a);
    for (auto& i : img.imports) {
      rep.imports++;
      if (auto it = offers.find(i.name); it != offers.end() && !it->second.usesReturnAddress) contracts.slots[i.offset] = expected(it->second.in, it->second.out);
    }
    // Slots of the file's own exported functions, which other files may replace.
    for (auto& r : img.relocations) if (auto* k = contracts.proven(r.addend); k && k->offered) contracts.slots[r.offset] = expected(k->in, k->out);
    for (auto& i : img.imports) rep.expected += contracts.slots.count(i.offset);
    if (!o.outputDir.empty()) writeOffers(img, contracts, o.outputDir + "/contracts.txt");
  }
  if (o.draft && !o.outputDir.empty()) saveContracts(contracts, o.outputDir + "/analysis");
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

  // The analysis leaves many small holes. The code generator needs the room.
#ifdef __GLIBC__
  malloc_trim(0);
#endif

  // Pass 3: generate code.
  size_t chunks = (emitted.size() + kChunk - 1) / kChunk, finished = 0;
  std::atomic<size_t> drafts{0};
  constexpr double kAnalysis = 0.1;  // of the time
  parallel(jobs, chunks + 1, [&](size_t n) {
    const std::string object = o.outputDir + "/part" + std::to_string(n) + ".o";
    auto count = [&] {
      std::lock_guard g(mu);
      rep.objects++;
      if (o.progress) o.progress(kAnalysis + (1 - kAnalysis) * double(++finished) / double(chunks + 1));
    };
    if (o.resume && sys::fs::exists(object)) return count();
    LLVMContext c;
    Module m("monarch", c);
    LiftStats st;
    if (n == chunks) {
      emitData(m, img, entries, o.draft ? emitted : std::vector<uint64_t>(), contracts, o.program);
      std::set<std::string> made;
      for (auto& [a, k] : contracts.functions)
        if (k.proven && k.addressTaken && !k.onlyEntry() && made.insert(entryRoutineName(k)).second) emitEntryRoutine(m, k);
    } else {
      for (size_t i = n * kChunk; i < std::min(emitted.size(), (n + 1) * kChunk); i++) emitFunction(m, img, emitted[i], all.at(emitted[i]), contracts, o.lift, st);
      stubMissing(m, img, contracts);
    }
    if (!o.outputDir.empty()) compilePart(m, targetOf(o), object, o, emitted, o.draft && n != chunks, drafts);
    count();
    std::lock_guard g(mu);
    rep.stats += st;
  });
  rep.drafts = drafts;
  rep.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return rep;
}

void refine(const ElfImage& img, const BuildOptions& o, const std::vector<uint64_t>& functions, const std::string& name) {
  initialise();
  const Contracts contracts = loadContracts(o.outputDir + "/analysis");
  constexpr size_t kChunk = 8;  // these are often large
  const size_t chunks = (functions.size() + kChunk - 1) / kChunk;
  std::atomic<size_t> finished{0};
  parallel(jobsOf(o), chunks, [&](size_t n) {
    const std::string object = o.outputDir + "/" + name + "-" + std::to_string(n) + ".o";
    if (!o.resume || !sys::fs::exists(object)) {
      LLVMContext c;
      Module m("monarch", c);
      LiftStats ignored;
      for (size_t i = n * kChunk; i < std::min(functions.size(), (n + 1) * kChunk); i++) {
        if (!contracts.functions.count(functions[i])) continue;
        auto parts = contracts.joined.find(functions[i]);
        auto f = buildCfg(img, functions[i], parts == contracts.joined.end() ? std::set<uint64_t>() : parts->second);
        emitFunction(m, img, functions[i], f, contracts, o.lift, ignored);
      }
      stubMissing(m, img, contracts);
      auto& tm = targetOf(o);
      prepare(m, tm, o);
      compile(m, tm, object, o);
    }
    if (o.progress) o.progress(double(++finished) / double(chunks));
  });
}

void translatePiece(const ElfImage& img, const BuildOptions& o, uint64_t entry, const std::string& analysis) {
  initialise();
  if (auto ec = sys::fs::create_directories(o.outputDir)) throw std::runtime_error(ec.message());
  const bool analysed = sys::fs::exists(analysis);
  Contracts contracts = analysed ? loadContracts(analysis) : Contracts();
  auto hasEntry = [&](uint64_t a) {
    auto k = contracts.functions.find(a);
    return k != contracts.functions.end() && (k->second.addressTaken || (!k->second.proven && k->second.called));
  };
  constexpr size_t kMost = 64;  // others are found when they are called
  std::map<uint64_t, Function> all;
  std::vector<uint64_t> list{entry};
  for (size_t n = 0; n < list.size(); n++) {
    auto parts = contracts.joined.find(list[n]);
    Function& f = all[list[n]] = buildCfg(img, list[n], parts == contracts.joined.end() ? std::set<uint64_t>() : parts->second);
    if (n == 0 && !f.error.empty()) throw std::runtime_error(f.error);
    for (uint64_t t : f.callees) if (list.size() < kMost && img.isCode(t) && !hasEntry(t) && std::find(list.begin(), list.end(), t) == list.end()) list.push_back(t);
  }
  std::sort(list.begin(), list.end());
  if (!analysed) contracts.specials = findSpecials(img, all);
  contracts.functions.clear();  // all calls go through GuestState
  contracts.slots.clear();

  LLVMContext c;
  Module m("monarch", c);
  LiftStats ignored;
  for (uint64_t a : list) emitFunction(m, img, a, all.at(a), contracts, o.lift, ignored);
  for (auto& fn : m) {
    unsigned long long a;
    if (!fn.isDeclaration() || sscanf(fn.getName().str().c_str(), "monarch_fn_%llx", &a) != 1) continue;
    fn.setLinkage(GlobalValue::InternalLinkage);
    fn.setVisibility(GlobalValue::DefaultVisibility);
    IRBuilder<> b(BasicBlock::Create(c, "", &fn));
    Value* to = img.fixed() ? (Value*)b.getInt64(a) : b.CreatePtrToInt(b.CreateConstGEP1_64(b.getInt8Ty(), imageSymbol(m), a), b.getInt64Ty());
    b.CreateCall(m.getOrInsertFunction("monarch_dispatch", FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getInt64Ty()}, false)), {fn.getArg(0), to})->setTailCall();
    b.CreateRetVoid();
  }
  loadImageAddress(m);
  if (auto* image = m.getNamedGlobal("__monarch_image")) image->eraseFromParent();
  emitData(m, img, list, {}, contracts, true);
  auto* image = m.getNamedGlobal("__monarch_image");
  image->replaceAllUsesWith(ConstantPointerNull::get(image->getType()));
  image->eraseFromParent();
  auto& tm = targetOf(o);
  prepare(m, tm, o);
  compile(m, tm, o.outputDir + "/piece.o", o);
}

}  // namespace monarch
