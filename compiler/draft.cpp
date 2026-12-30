#include "draft.h"

#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <tpde-llvm/LLVMCompiler.hpp>

namespace monarch {
using namespace llvm;
namespace {

// A function returns up to eight values in registers of each kind. LLVM uses more, because
// the calling convention of Monarch says so.
bool returnsMuch(Type* t) {
  auto* s = dyn_cast<StructType>(t);
  if (!s) return false;
  auto vectors = count_if(s->elements(), [](Type* e) { return e->isVectorTy(); });
  return vectors > 8 || s->getNumElements() - vectors > 8;
}

bool hasCode(const CallBase& call) {
  if (returnsMuch(call.getType())) return false;
  const bool vector = call.getType()->isVectorTy();
  switch (call.getIntrinsicID()) {
    // A chain of jumps from function to function must not fill the stack.
    case Intrinsic::not_intrinsic: return !call.isMustTailCall() && !(isa<CallInst>(call) && cast<CallInst>(call).isTailCall() && call.getCalledFunction() && call.getCalledFunction()->getName() == "monarch_dispatch");
    // These would become calls of the C library.
    case Intrinsic::floor: case Intrinsic::ceil: case Intrinsic::trunc: case Intrinsic::roundeven: return false;
    case Intrinsic::aarch64_neon_tbl1: return false;
    case Intrinsic::uadd_sat: case Intrinsic::usub_sat: case Intrinsic::sadd_sat: case Intrinsic::ssub_sat:
    case Intrinsic::smax: case Intrinsic::smin: case Intrinsic::umax: case Intrinsic::umin: case Intrinsic::abs: case Intrinsic::sqrt:
      return !vector;
    default: return true;
  }
}

bool hasCode(const Instruction& i) {
  if (auto* call = dyn_cast<CallBase>(&i)) return hasCode(*call);
  switch (i.getOpcode()) {
    case Instruction::FCmp: case Instruction::SIToFP: case Instruction::UIToFP: case Instruction::FPToSI: case Instruction::FPToUI: case Instruction::FPExt: case Instruction::FPTrunc:
      return !i.getType()->isVectorTy();
    case Instruction::AtomicCmpXchg: return i.getOperand(1)->getType()->getPrimitiveSizeInBits() <= 64;
    default: return true;
  }
}

bool isHot(const Function& f, const std::set<uint64_t>& hot) {
  unsigned long long a;
  const std::string name = f.getName().str();
  return (sscanf(name.c_str(), "monarch_body_%llx", &a) == 1 || sscanf(name.c_str(), "monarch_fn_%llx", &a) == 1) && hot.count(a);
}

void dropUnused(Module& m) {
  for (auto& g : make_early_inc_range(m.globals())) if (g.use_empty() && g.hasLocalLinkage()) g.eraseFromParent();
}

// TPDE makes the address of a field anew for each load or store when it stands right
// before it. Otherwise it would keep the addresses of all registers on the stack.
void keepAddressesClose(Function& f) {
  Argument* state = nullptr;
  for (auto& a : f.args()) if (a.hasSwiftSelfAttr()) state = &a;
  if (!state) return;
  for (auto& bb : f) for (auto& i : make_early_inc_range(bb)) {
    if (auto* s = dyn_cast<StoreInst>(&i); s && s->isSimple() && isa<UndefValue>(s->getValueOperand())) { s->eraseFromParent(); continue; }
    auto* field = dyn_cast<GetElementPtrInst>(&i);
    if (!field || field->getPointerOperand() != state || !field->hasAllConstantIndices()) continue;
    for (Use& u : make_early_inc_range(field->uses())) {
      auto* user = cast<Instruction>(u.getUser());
      if (isa<PHINode>(user) || user == field->getNextNode()) continue;
      auto* near = field->clone();
      near->insertBefore(user->getIterator());
      u.set(near);
    }
    if (field->use_empty()) field->eraseFromParent();
  }
}

}  // namespace

std::unique_ptr<Module> takeForLlvm(Module& m, const std::set<uint64_t>& hot) {
  std::set<const GlobalValue*> out;
  for (auto& f : m) {
    if (f.isDeclaration()) continue;
    // After setjmp returns once more, the stack has to look as if nothing had been stored since.
    if (isHot(f, hot) || returnsMuch(f.getReturnType()) || f.callsFunctionThatReturnsTwice() || any_of(f, [](auto& bb) { return any_of(bb, [](auto& i) { return !hasCode(i); }); })) out.insert(&f);
  }
  if (out.empty()) return nullptr;
  ValueToValueMapTy map;
  auto other = CloneModule(m, map, [&](const GlobalValue* g) { return !isa<Function>(g) || out.count(g); });
  for (auto* g : out) m.getFunction(g->getName())->deleteBody();
  dropUnused(*other);
  dropUnused(m);
  return other;
}

bool draft(Module& m, std::string& object) {
  thread_local auto compiler = tpde_llvm::LLVMCompiler::create(Triple(m.getTargetTriple()));
  if (!compiler) return false;
  for (auto& f : m) keepAddressesClose(f);
  std::vector<uint8_t> bytes;
  if (!compiler->compile_to_elf(m, bytes)) return false;
  object.assign(bytes.begin(), bytes.end());
  return true;
}

}  // namespace monarch
