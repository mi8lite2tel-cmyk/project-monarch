#include "lift.h"

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/MDBuilder.h>

#include <functional>

#include "../runtime/guest_state.h"

namespace monarch {

using namespace llvm;

std::string functionName(uint64_t a) {
  char s[32];
  snprintf(s, sizeof s, "monarch_fn_%llx", (unsigned long long)a);
  return s;
}

GlobalVariable* imageSymbol(Module& m) {
  if (auto* g = m.getGlobalVariable("__monarch_image")) return g;
  auto* g = new GlobalVariable(m, ArrayType::get(Type::getInt8Ty(m.getContext()), 0), false, GlobalValue::ExternalLinkage, nullptr, "__monarch_image");
  g->setVisibility(GlobalValue::HiddenVisibility);
  return g;
}

namespace {

#define M(x) ZYDIS_MNEMONIC_##x

struct Gpr { int index; int bits; bool high; };

Gpr gprOf(ZydisRegister r) {
  if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15) return {r - ZYDIS_REGISTER_RAX, 64, false};
  if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D) return {r - ZYDIS_REGISTER_EAX, 32, false};
  if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_R15W) return {r - ZYDIS_REGISTER_AX, 16, false};
  if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL) return {r - ZYDIS_REGISTER_AL, 8, false};
  if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH) return {r - ZYDIS_REGISTER_AH, 8, true};
  if (r >= ZYDIS_REGISTER_SPL && r <= ZYDIS_REGISTER_R15B) return {r - ZYDIS_REGISTER_SPL + 4, 8, false};
  return {-1, 0, false};
}

int xmmOf(ZydisRegister r) {
  return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15 ? r - ZYDIS_REGISTER_XMM0 : -1;
}

// x86 condition number (the low 4 bits of the opcode), or -1.
int conditionOf(ZydisMnemonic m) {
  switch (m) {
#define CC(n, j, s, c) case M(j): case M(s): case M(c): return n;
    CC(0, JO, SETO, CMOVO) CC(1, JNO, SETNO, CMOVNO) CC(2, JB, SETB, CMOVB) CC(3, JNB, SETNB, CMOVNB)
    CC(4, JZ, SETZ, CMOVZ) CC(5, JNZ, SETNZ, CMOVNZ) CC(6, JBE, SETBE, CMOVBE) CC(7, JNBE, SETNBE, CMOVNBE)
    CC(8, JS, SETS, CMOVS) CC(9, JNS, SETNS, CMOVNS) CC(10, JP, SETP, CMOVP) CC(11, JNP, SETNP, CMOVNP)
    CC(12, JL, SETL, CMOVL) CC(13, JNL, SETNL, CMOVNL) CC(14, JLE, SETLE, CMOVLE) CC(15, JNLE, SETNLE, CMOVNLE)
#undef CC
    default: return -1;
  }
}

class Lifter {
 public:
  Lifter(Module& m, const ElfImage& img, const Function& f, const LiftOptions& o, LiftStats& st)
      : m(m), c(m.getContext()), b(c), img(img), f(f), opt(o), st(st) {}

  llvm::Function* run();

 private:
  // ---- types and constants
  Type* iN(int n) { return b.getIntNTy(n); }
  Type* fp(int n) { return n == 32 ? b.getFloatTy() : b.getDoubleTy(); }
  FixedVectorType* vecTy(Type* e) { return FixedVectorType::get(e, 128 / e->getScalarSizeInBits()); }
  Constant* k(int bits, uint64_t v) { return ConstantInt::get(c, APInt(64, v).trunc(bits)); }
  [[noreturn]] void unsupported() { throw LiftError(ZydisMnemonicGetString(in->d.mnemonic)); }

  // ---- guest state
  Value* field(size_t off) { return b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), state, off); }
  void spill();
  void reload();
  Value* loadFlagsWord();
  void storeFlagsWord();
  Value* gprRead(int i) { return b.CreateLoad(iN(64), gpr[i]); }
  void gprWrite(int i, Value* v) { b.CreateStore(v, gpr[i]); }
  Value* readReg(ZydisRegister r);
  void writeReg(ZydisRegister r, Value* v);

  // ---- memory
  Value* imageAddress(uint64_t a) { return b.CreatePtrToInt(b.CreateConstGEP1_64(b.getInt8Ty(), imageSymbol(m), a - img.base()), iN(64)); }
  Value* address(const ZydisDecodedOperand& o, bool withSegment = true);
  MemClass classOf(const ZydisDecodedOperand& o);
  Value* load(Value* addr, Type* t, MemClass cl);
  bool misaligned() const { return opt.misaligned.count(in->addr - img.base()); }
  void store(Value* addr, Value* v, MemClass cl);
  MemClass pushClass() { return f.frameEscapes ? MemClass::Heap : MemClass::Stack; }
  void push(Value* v, MemClass cl);
  Value* pop(Type* t, MemClass cl);

  // ---- operands
  Value* read(const ZydisDecodedOperand& o);
  void write(const ZydisDecodedOperand& o, Value* v);
  Value* immediate(const ZydisDecodedOperand& o, int bits) { return k(bits, o.imm.value.u); }
  Value* readVec(const ZydisDecodedOperand& o, Type* elem);
  void writeVec(const ZydisDecodedOperand& o, Value* v);
  Value* readScalar(const ZydisDecodedOperand& o, Type* t);
  void writeLow(const ZydisDecodedOperand& o, Value* scalar);
  const ZydisDecodedOperand& op(int i) { return in->op[i]; }
  bool isMem(int i) { return op(i).type == ZYDIS_OPERAND_TYPE_MEMORY; }
  bool isReg(int i) { return op(i).type == ZYDIS_OPERAND_TYPE_REGISTER; }

  // ---- flags
  void setFlag(AllocaInst* fl, Value* v) { b.CreateStore(v, fl); cmp = {}; }
  Value* getFlag(AllocaInst* fl) { return b.CreateLoad(b.getInt1Ty(), fl); }
  Value* zero(Value* v) { return b.CreateIsNull(v); }
  Value* negative(Value* v) { return b.CreateICmpSLT(v, Constant::getNullValue(v->getType())); }
  void setSZP(Value* r);
  void setAF(Value* a, Value* x, Value* r) { setFlag(af, b.CreateTrunc(b.CreateLShr(b.CreateXor(b.CreateXor(a, x), r), 4), b.getInt1Ty())); }
  void flagsLogic(Value* r);
  Value* add(Value* a, Value* x, Value* carry);
  Value* sub(Value* a, Value* x, Value* borrow);
  Value* condition(int cc);

  // ---- control flow
  void trap(uint32_t kind);
  void trapIf(Value* cond, uint32_t kind);
  void call(const Insn& i);
  void leaveTo(uint64_t target);
  void leaveIndirect(Value* target);
  FunctionCallee external(const char* name, ArrayRef<Type*> args) {
    return m.getOrInsertFunction(name, FunctionType::get(b.getVoidTy(), args, false));
  }

  void collectRegisters();
  void at(const Insn& i) { in = &i; b.SetCurrentDebugLocation(DILocation::get(c, unsigned(i.addr - img.base()), 0, scope)); }
  void instruction(const Insn& i);
  bool integer();
  bool shifts();
  bool strings();
  bool sseMove();
  bool sseFloat();
  bool sseInteger();
  Value* locked();
  Value* toInt(Value* x, int bits);
  Value* shuffle(Value* a, Value* x, ArrayRef<int> mask) { return b.CreateShuffleVector(a, x, mask); }
  template <class F> void binary(Type* elem, F&& fn) { writeVec(op(0), fn(readVec(op(0), elem), readVec(op(1), elem))); }
  template <class F> void scalar(Type* t, F&& fn) { writeLow(op(0), fn(readScalar(op(0), t), readScalar(op(1), t))); }

  struct Compare { Value *a = nullptr, *x = nullptr; };

  Module& m;
  LLVMContext& c;
  IRBuilder<> b;
  const ElfImage& img;
  const Function& f;
  const LiftOptions& opt;
  LiftStats& st;
  llvm::Function* fn = nullptr;
  Value* state = nullptr;
  const Insn* in = nullptr;
  DISubprogram* scope = nullptr;
  AllocaInst *gpr[16] = {}, *xmm[16] = {};
  bool usesGpr[16] = {}, usesXmm[16] = {};
  AllocaInst *cf = nullptr, *pf = nullptr, *af = nullptr, *zf = nullptr, *sf = nullptr, *of = nullptr;
  Compare cmp;  // operands of the last cmp/sub while its flags are current
  std::map<uint64_t, BasicBlock*> blocks;
};

// ===== state =====

void Lifter::collectRegisters() {
  auto use = [&](ZydisRegister r) {
    if (r == ZYDIS_REGISTER_NONE) return;
    if (int x = xmmOf(r); x >= 0) usesXmm[x] = true;
    if (Gpr g = gprOf(r); g.index >= 0) usesGpr[g.index] = true;
  };
  usesGpr[G_RSP] = true;
  for (auto& [a, i] : f.insns)
    for (int n = 0; n < i.d.operand_count; n++) {
      auto& o = i.op[n];
      if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) use(o.reg.value);
      if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) { use(o.mem.base); use(o.mem.index); }
    }
}

Value* Lifter::loadFlagsWord() { return b.CreateLoad(iN(32), field(offsetof(GuestState, flags))); }

void Lifter::storeFlagsWord() {
  Value* w = b.getInt32(0);
  for (auto [fl, bit] : {std::pair{cf, FLAG_CF}, {pf, FLAG_PF}, {af, FLAG_AF}, {zf, FLAG_ZF}, {sf, FLAG_SF}, {of, FLAG_OF}})
    w = b.CreateOr(w, b.CreateSelect(getFlag(fl), b.getInt32(bit), b.getInt32(0)));
  b.CreateStore(w, field(offsetof(GuestState, flags)));
}

void Lifter::spill() {
  for (int i = 0; i < 16; i++) {
    if (usesGpr[i]) b.CreateStore(gprRead(i), field(offsetof(GuestState, gpr) + 8 * i));
    if (usesXmm[i]) b.CreateAlignedStore(b.CreateLoad(vecTy(iN(64)), xmm[i]), field(offsetof(GuestState, xmm) + 16 * i), Align(16));
  }
  if (opt.keepFlags) storeFlagsWord();
}

void Lifter::reload() {
  for (int i = 0; i < 16; i++) {
    if (usesGpr[i]) gprWrite(i, b.CreateLoad(iN(64), field(offsetof(GuestState, gpr) + 8 * i)));
    if (usesXmm[i]) b.CreateStore(b.CreateAlignedLoad(vecTy(iN(64)), field(offsetof(GuestState, xmm) + 16 * i), Align(16)), xmm[i]);
  }
  if (opt.keepFlags) {
    Value* w = loadFlagsWord();
    for (auto [fl, bit] : {std::pair{cf, FLAG_CF}, {pf, FLAG_PF}, {af, FLAG_AF}, {zf, FLAG_ZF}, {sf, FLAG_SF}, {of, FLAG_OF}})
      setFlag(fl, b.CreateIsNotNull(b.CreateAnd(w, bit)));
  }
}

Value* Lifter::readReg(ZydisRegister r) {
  Gpr g = gprOf(r);
  if (g.index < 0) unsupported();
  Value* v = gprRead(g.index);
  if (g.high) v = b.CreateLShr(v, 8);
  return b.CreateTrunc(v, iN(g.bits));
}

void Lifter::writeReg(ZydisRegister r, Value* v) {
  Gpr g = gprOf(r);
  if (g.index < 0) unsupported();
  Value* w = b.CreateZExt(v, iN(64));
  if (g.bits < 32) {
    int sh = g.high ? 8 : 0;
    uint64_t mask = ((uint64_t(1) << g.bits) - 1) << sh;
    w = b.CreateOr(b.CreateAnd(gprRead(g.index), ~mask), b.CreateShl(w, sh));
  }
  gprWrite(g.index, w);
}

// ===== memory =====

Value* Lifter::address(const ZydisDecodedOperand& o, bool withSegment) {
  auto& mem = o.mem;
  int64_t disp = mem.disp.value;
  if (in->d.address_width != 64) unsupported();
  if (mem.base == ZYDIS_REGISTER_RIP) return imageAddress(in->next() + disp);
  Value* a = nullptr;
  if (mem.base != ZYDIS_REGISTER_NONE) a = readReg(mem.base);
  if (mem.index != ZYDIS_REGISTER_NONE) {
    Value* x = b.CreateMul(readReg(mem.index), b.getInt64(mem.scale));
    a = a ? b.CreateAdd(a, x) : x;
  }
  bool segment = mem.segment == ZYDIS_REGISTER_FS || mem.segment == ZYDIS_REGISTER_GS;
  if (!segment && uint64_t(disp) >= img.base() + 4096 && mem.base == ZYDIS_REGISTER_NONE && img.base())
    a = a ? b.CreateAdd(a, imageAddress(disp)) : imageAddress(disp);  // non-PIE absolute address
  else if (disp || !a)
    a = a ? b.CreateAdd(a, b.getInt64(disp)) : b.getInt64(disp);
  if (segment && withSegment)
    a = b.CreateAdd(a, b.CreateLoad(iN(64), field(mem.segment == ZYDIS_REGISTER_FS ? offsetof(GuestState, fs_base) : offsetof(GuestState, gs_base))));
  return a;
}

MemClass Lifter::classOf(const ZydisDecodedOperand& o) {
  if (o.mem.segment == ZYDIS_REGISTER_FS) return MemClass::Stack;  // thread-local
  if (f.privateStack.count(in->addr)) return MemClass::Stack;
  if (o.mem.base == ZYDIS_REGISTER_RIP && img.isReadOnly(in->next() + o.mem.disp.value)) return MemClass::Const;
  return MemClass::Heap;
}

// x86 ordering, see docs/architecture.md 6.2. Scalars become LDAPR/STLR,
// vectors a plain access with the weakest sufficient barrier. So do scalars the
// profile has seen with misaligned addresses: LDAPR and STLR would fault there.
Value* Lifter::load(Value* addr, Type* t, MemClass cl) {
  int bits = t->getPrimitiveSizeInBits();
  Value* p = b.CreateIntToPtr(addr, b.getPtrTy());
  if (!opt.tso || cl != MemClass::Heap) return b.CreateAlignedLoad(t, p, Align(1));
  if (bits <= 64 && !misaligned()) {
    auto* l = b.CreateAlignedLoad(iN(bits), p, Align(bits / 8));
    l->setAtomic(AtomicOrdering::Acquire);
    return b.CreateBitCast(l, t);
  }
  Value* v = b.CreateAlignedLoad(t, p, Align(1));
  b.CreateIntrinsic(Intrinsic::aarch64_dmb, {}, {b.getInt32(9)});  // ISHLD
  return v;
}

void Lifter::store(Value* addr, Value* v, MemClass cl) {
  int bits = v->getType()->getPrimitiveSizeInBits();
  Value* p = b.CreateIntToPtr(addr, b.getPtrTy());
  if (!opt.tso || cl != MemClass::Heap) { b.CreateAlignedStore(v, p, Align(1)); return; }
  if (bits <= 64 && !misaligned()) {
    b.CreateAlignedStore(b.CreateBitCast(v, iN(bits)), p, Align(bits / 8))->setAtomic(AtomicOrdering::Release);
    return;
  }
  b.CreateIntrinsic(Intrinsic::aarch64_dmb, {}, {b.getInt32(10)});  // ISHST
  b.CreateAlignedStore(v, p, Align(1));
}

void Lifter::push(Value* v, MemClass cl) {
  Value* sp = b.CreateSub(gprRead(G_RSP), b.getInt64(v->getType()->getIntegerBitWidth() / 8));
  store(sp, v, cl);
  gprWrite(G_RSP, sp);
}

Value* Lifter::pop(Type* t, MemClass cl) {
  Value* sp = gprRead(G_RSP);
  Value* v = load(sp, t, cl);
  gprWrite(G_RSP, b.CreateAdd(sp, b.getInt64(t->getIntegerBitWidth() / 8)));
  return v;
}

// ===== operands =====

Value* Lifter::read(const ZydisDecodedOperand& o) {
  switch (o.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: return readReg(o.reg.value);
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: return immediate(o, op(0).size);
    case ZYDIS_OPERAND_TYPE_MEMORY: return load(address(o), iN(o.size), classOf(o));
    default: unsupported();
  }
}

void Lifter::write(const ZydisDecodedOperand& o, Value* v) {
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) writeReg(o.reg.value, v);
  else store(address(o), v, classOf(o));
}

Value* Lifter::readVec(const ZydisDecodedOperand& o, Type* elem) {
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
    int x = xmmOf(o.reg.value);
    if (x < 0) unsupported();
    return b.CreateBitCast(b.CreateLoad(vecTy(iN(64)), xmm[x]), vecTy(elem));
  }
  if (o.size != 128) unsupported();
  return b.CreateBitCast(load(address(o), vecTy(iN(64)), classOf(o)), vecTy(elem));
}

void Lifter::writeVec(const ZydisDecodedOperand& o, Value* v) {
  v = b.CreateBitCast(v, vecTy(iN(64)));
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
    int x = xmmOf(o.reg.value);
    if (x < 0) unsupported();
    b.CreateStore(v, xmm[x]);
  } else {
    store(address(o), v, classOf(o));
  }
}

Value* Lifter::readScalar(const ZydisDecodedOperand& o, Type* t) {
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) return b.CreateExtractElement(readVec(o, t), uint64_t(0));
  if (o.size != t->getPrimitiveSizeInBits()) unsupported();
  return b.CreateBitCast(load(address(o), iN(o.size), classOf(o)), t);
}

void Lifter::writeLow(const ZydisDecodedOperand& o, Value* s) {
  writeVec(o, b.CreateInsertElement(readVec(o, s->getType()), s, uint64_t(0)));
}

// ===== flags =====

void Lifter::setSZP(Value* r) {
  setFlag(zf, zero(r));
  setFlag(sf, negative(r));
  Value* n = b.CreateUnaryIntrinsic(Intrinsic::ctpop, b.CreateTrunc(r, b.getInt8Ty()));
  setFlag(pf, b.CreateNot(b.CreateTrunc(n, b.getInt1Ty())));
}

void Lifter::flagsLogic(Value* r) {
  setSZP(r);
  setFlag(cf, b.getFalse());
  setFlag(of, b.getFalse());
  setFlag(af, b.getFalse());
}

Value* Lifter::add(Value* a, Value* x, Value* carry) {
  Value* r = b.CreateAdd(a, x);
  Value* co = b.CreateICmpULT(r, a);
  if (carry) {
    Value* r2 = b.CreateAdd(r, b.CreateZExt(carry, r->getType()));
    co = b.CreateOr(co, b.CreateICmpULT(r2, r));
    r = r2;
  }
  setSZP(r);
  setAF(a, x, r);
  setFlag(cf, co);
  setFlag(of, negative(b.CreateAnd(b.CreateXor(a, r), b.CreateXor(x, r))));
  return r;
}

Value* Lifter::sub(Value* a, Value* x, Value* borrow) {
  Value* r = b.CreateSub(a, x);
  Value* co = b.CreateICmpULT(a, x);
  if (borrow) {
    Value* r2 = b.CreateSub(r, b.CreateZExt(borrow, r->getType()));
    co = b.CreateOr(co, b.CreateICmpULT(r, r2));
    r = r2;
  }
  setSZP(r);
  if (!borrow) setFlag(zf, b.CreateICmpEQ(a, x));
  setAF(a, x, r);
  setFlag(cf, co);
  setFlag(of, negative(b.CreateAnd(b.CreateXor(a, x), b.CreateXor(a, r))));
  if (!borrow) cmp = {a, x};
  return r;
}

Value* Lifter::condition(int cc) {
  Value* v = nullptr;
  int kind = cc >> 1;
  if (cmp.a && kind != 0 && kind != 4 && kind != 5) {
    static const CmpInst::Predicate p[8] = {{}, CmpInst::ICMP_ULT, CmpInst::ICMP_EQ, CmpInst::ICMP_ULE, {}, {}, CmpInst::ICMP_SLT, CmpInst::ICMP_SLE};
    v = b.CreateICmp(p[kind], cmp.a, cmp.x);
  } else {
    auto less = [&] { return b.CreateXor(getFlag(sf), getFlag(of)); };
    switch (kind) {
      case 0: v = getFlag(of); break;
      case 1: v = getFlag(cf); break;
      case 2: v = getFlag(zf); break;
      case 3: v = b.CreateOr(getFlag(cf), getFlag(zf)); break;
      case 4: v = getFlag(sf); break;
      case 5: v = getFlag(pf); break;
      case 6: v = less(); break;
      default: v = b.CreateOr(getFlag(zf), less()); break;
    }
  }
  return cc & 1 ? b.CreateNot(v) : v;
}

// ===== control flow =====

void Lifter::trap(uint32_t kind) {
  spill();
  auto* ci = b.CreateCall(external("monarch_trap", {b.getPtrTy(), iN(64), iN(32)}), {state, b.getInt64(in ? in->addr : f.entry), b.getInt32(kind)});
  ci->setDoesNotReturn();
  b.CreateUnreachable();
}

void Lifter::trapIf(Value* cond, uint32_t kind) {
  auto* bad = BasicBlock::Create(c, "trap", fn);
  auto* ok = BasicBlock::Create(c, "", fn);
  b.CreateCondBr(cond, bad, ok, MDBuilder(c).createUnlikelyBranchWeights());
  b.SetInsertPoint(bad);
  trap(kind);
  b.SetInsertPoint(ok);
}

void Lifter::call(const Insn& i) {
  Value* target = i.target() ? nullptr : read(op(0));
  Value* back = imageAddress(i.next());
  push(back, MemClass::Stack);  // only this thread reads return addresses
  spill();
  if (auto t = i.target()) b.CreateCall(external(functionName(*t).c_str(), {b.getPtrTy()}), {state});
  else b.CreateCall(external("monarch_dispatch", {b.getPtrTy(), iN(64)}), {state, target});
  auto* bad = BasicBlock::Create(c, "mismatch", fn);
  auto* ok = BasicBlock::Create(c, "", fn);
  b.CreateCondBr(b.CreateICmpEQ(b.CreateLoad(iN(64), field(offsetof(GuestState, rip))), back), ok, bad, MDBuilder(c).createLikelyBranchWeights());
  b.SetInsertPoint(bad);
  b.CreateCall(external("monarch_return_mismatch", {b.getPtrTy(), iN(64)}), {state, back})->setDoesNotReturn();
  b.CreateUnreachable();
  b.SetInsertPoint(ok);
  reload();
  cmp = {};
}

void Lifter::leaveTo(uint64_t target) {
  spill();
  auto* ci = b.CreateCall(external(functionName(target).c_str(), {b.getPtrTy()}), {state});
  ci->setTailCallKind(CallInst::TCK_MustTail);
  b.CreateRetVoid();
}

void Lifter::leaveIndirect(Value* target) {
  spill();
  b.CreateCall(external("monarch_dispatch", {b.getPtrTy(), iN(64)}), {state, target})->setTailCall();
  b.CreateRetVoid();
}

// ===== integer instructions =====

// Returns the old memory value of a locked read-modify-write.
Value* Lifter::locked() {
  AtomicRMWInst::BinOp o;
  switch (in->d.mnemonic) {
    case M(ADD): case M(XADD): case M(INC): o = AtomicRMWInst::Add; break;
    case M(SUB): case M(DEC): o = AtomicRMWInst::Sub; break;
    case M(AND): o = AtomicRMWInst::And; break;
    case M(OR): o = AtomicRMWInst::Or; break;
    case M(XOR): o = AtomicRMWInst::Xor; break;
    case M(XCHG): o = AtomicRMWInst::Xchg; break;
    default: unsupported();
  }
  int w = op(0).size;
  bool one = in->d.mnemonic == M(INC) || in->d.mnemonic == M(DEC);
  Value* v = one ? k(w, 1) : read(op(1));
  return b.CreateAtomicRMW(o, b.CreateIntToPtr(address(op(0)), b.getPtrTy()), v, Align(w / 8), AtomicOrdering::SequentiallyConsistent);
}

bool Lifter::integer() {
  auto mn = in->d.mnemonic;
  int w = op(0).size;
  Type* t = w ? iN(w) : nullptr;
  bool lock = in->d.attributes & ZYDIS_ATTRIB_HAS_LOCK;
  auto dst = [&] { return lock ? locked() : read(op(0)); };
  auto put = [&](Value* v) { if (!lock) write(op(0), v); };

  if (int cc = conditionOf(mn); cc >= 0) {
    if (in->d.meta.category == ZYDIS_CATEGORY_CMOV) {
      Value* v = read(op(1));  // x86 reads memory even when the condition is false
      write(op(0), b.CreateSelect(condition(cc), v, read(op(0))));
    } else {
      write(op(0), b.CreateZExt(condition(cc), b.getInt8Ty()));
    }
    return true;
  }

  switch (mn) {
    case M(NOP): case M(ENDBR64): case M(PAUSE): case M(PREFETCHT0): case M(PREFETCHT1): case M(PREFETCHT2):
    case M(PREFETCHNTA): case M(PREFETCHW): case M(CLD): case M(EMMS): return true;
    case M(MFENCE): b.CreateFence(AtomicOrdering::SequentiallyConsistent); return true;
    case M(LFENCE): b.CreateIntrinsic(Intrinsic::aarch64_dmb, {}, {b.getInt32(9)}); return true;
    case M(SFENCE): b.CreateIntrinsic(Intrinsic::aarch64_dmb, {}, {b.getInt32(10)}); return true;
    case M(MOV): {
      if (isReg(0) && gprOf(op(0).reg.value).index < 0) unsupported();
      if (isReg(1) && gprOf(op(1).reg.value).index < 0) unsupported();
      write(op(0), read(op(1)));
      return true;
    }
    case M(MOVZX): write(op(0), b.CreateZExt(read(op(1)), t)); return true;
    case M(MOVSX): case M(MOVSXD): write(op(0), b.CreateSExt(read(op(1)), t)); return true;
    case M(LEA): write(op(0), b.CreateTrunc(address(op(1), false), t)); return true;
    case M(ADD): { Value* a = dst(); put(add(a, read(op(1)), nullptr)); return true; }
    case M(SUB): { Value* a = dst(); put(sub(a, read(op(1)), nullptr)); return true; }
    case M(CMP): { Value* a = read(op(0)); sub(a, read(op(1)), nullptr); return true; }
    case M(ADC): case M(SBB): {
      if (lock) unsupported();
      Value *a = read(op(0)), *x = read(op(1)), *cy = getFlag(cf);
      write(op(0), mn == M(ADC) ? add(a, x, cy) : sub(a, x, cy));
      return true;
    }
    case M(INC): case M(DEC): {
      Value *a = dst(), *cy = getFlag(cf);
      Value* r = mn == M(INC) ? add(a, k(w, 1), nullptr) : sub(a, k(w, 1), nullptr);
      setFlag(cf, cy);
      put(r);
      return true;
    }
    case M(NEG): { if (lock) unsupported(); Value* a = read(op(0)); write(op(0), sub(k(w, 0), a, nullptr)); return true; }
    case M(NOT): if (lock) unsupported(); write(op(0), b.CreateNot(read(op(0)))); return true;
    case M(AND): { Value* r = b.CreateAnd(dst(), read(op(1))); flagsLogic(r); put(r); return true; }
    case M(OR): { Value* r = b.CreateOr(dst(), read(op(1))); flagsLogic(r); put(r); return true; }
    case M(XOR): {
      bool same = isReg(0) && isReg(1) && op(0).reg.value == op(1).reg.value;
      Value* r = same ? k(w, 0) : b.CreateXor(dst(), read(op(1)));
      flagsLogic(r); put(r); return true;
    }
    case M(TEST): flagsLogic(b.CreateAnd(read(op(0)), read(op(1)))); return true;
    case M(XCHG):
      if (isMem(0) || isMem(1)) {
        int mi = isMem(0) ? 0 : 1;
        Value* p = b.CreateIntToPtr(address(op(mi)), b.getPtrTy());
        Value* old = b.CreateAtomicRMW(AtomicRMWInst::Xchg, p, read(op(1 - mi)), Align(w / 8), AtomicOrdering::SequentiallyConsistent);
        write(op(1 - mi), old);
      } else {
        Value *a = read(op(0)), *x = read(op(1));
        write(op(0), x); write(op(1), a);
      }
      return true;
    case M(XADD): {
      Value *a = dst(), *x = read(op(1));
      Value* r = add(a, x, nullptr);
      write(op(1), a);
      put(r);
      return true;
    }
    case M(CMPXCHG): {
      ZydisRegister acc = w == 8 ? ZYDIS_REGISTER_AL : w == 16 ? ZYDIS_REGISTER_AX : w == 32 ? ZYDIS_REGISTER_EAX : ZYDIS_REGISTER_RAX;
      Value *want = readReg(acc), *repl = read(op(1)), *old;
      if (lock) {
        auto* x = b.CreateAtomicCmpXchg(b.CreateIntToPtr(address(op(0)), b.getPtrTy()), want, repl, Align(w / 8), AtomicOrdering::SequentiallyConsistent, AtomicOrdering::SequentiallyConsistent);
        old = b.CreateExtractValue(x, 0);
      } else {
        old = read(op(0));
        write(op(0), b.CreateSelect(b.CreateICmpEQ(old, want), repl, old));
      }
      sub(want, old, nullptr);
      Value* keep = gprRead(G_RAX);
      writeReg(acc, old);
      gprWrite(G_RAX, b.CreateSelect(b.CreateICmpEQ(old, want), keep, gprRead(G_RAX)));
      return true;
    }
    case M(BSWAP): if (w < 32) unsupported(); write(op(0), b.CreateUnaryIntrinsic(Intrinsic::bswap, read(op(0)))); return true;
    case M(CBW): writeReg(ZYDIS_REGISTER_AX, b.CreateSExt(readReg(ZYDIS_REGISTER_AL), iN(16))); return true;
    case M(CWDE): writeReg(ZYDIS_REGISTER_EAX, b.CreateSExt(readReg(ZYDIS_REGISTER_AX), iN(32))); return true;
    case M(CDQE): writeReg(ZYDIS_REGISTER_RAX, b.CreateSExt(readReg(ZYDIS_REGISTER_EAX), iN(64))); return true;
    case M(CWD): writeReg(ZYDIS_REGISTER_DX, b.CreateAShr(readReg(ZYDIS_REGISTER_AX), 15)); return true;
    case M(CDQ): writeReg(ZYDIS_REGISTER_EDX, b.CreateAShr(readReg(ZYDIS_REGISTER_EAX), 31)); return true;
    case M(CQO): writeReg(ZYDIS_REGISTER_RDX, b.CreateAShr(readReg(ZYDIS_REGISTER_RAX), 63)); return true;
    case M(PUSH): {
      bool imm = op(0).type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
      if (in->d.operand_width != 64 || (!imm && w != 64)) unsupported();
      Value* v = imm ? immediate(op(0), 64) : read(op(0));
      push(v, pushClass());
      return true;
    }
    case M(POP): {
      if (w != 64) unsupported();
      Value* v = pop(iN(64), pushClass());
      write(op(0), v);
      return true;
    }
    case M(LEAVE): {
      gprWrite(G_RSP, gprRead(G_RBP));
      gprWrite(G_RBP, pop(iN(64), pushClass()));
      return true;
    }
    case M(IMUL): case M(MUL): {
      bool sign = mn == M(IMUL);
      if (in->d.operand_count_visible > 1) {
        bool three = in->d.operand_count_visible == 3;
        Value *a = read(op(three ? 1 : 0)), *x = three ? immediate(op(2), w) : read(op(1));
        Value* r = b.CreateBinaryIntrinsic(Intrinsic::smul_with_overflow, a, x);
        Value *v = b.CreateExtractValue(r, 0), *o = b.CreateExtractValue(r, 1);
        setSZP(v); setFlag(af, b.getFalse()); setFlag(cf, o); setFlag(of, o);
        write(op(0), v);
        return true;
      }
      ZydisRegister lo = w == 8 ? ZYDIS_REGISTER_AL : w == 16 ? ZYDIS_REGISTER_AX : w == 32 ? ZYDIS_REGISTER_EAX : ZYDIS_REGISTER_RAX;
      ZydisRegister hi = w == 16 ? ZYDIS_REGISTER_DX : w == 32 ? ZYDIS_REGISTER_EDX : ZYDIS_REGISTER_RDX;
      Type* wide = iN(2 * w);
      auto ext = [&](Value* v) { return sign ? b.CreateSExt(v, wide) : b.CreateZExt(v, wide); };
      Value* r = b.CreateMul(ext(readReg(lo)), ext(read(op(0))));
      Value *l = b.CreateTrunc(r, t), *h = b.CreateTrunc(b.CreateLShr(r, w), t);
      Value* o = b.CreateICmpNE(h, sign ? b.CreateAShr(l, w - 1) : k(w, 0));
      setSZP(l); setFlag(af, b.getFalse()); setFlag(cf, o); setFlag(of, o);
      if (w == 8) writeReg(ZYDIS_REGISTER_AX, r);
      else { writeReg(lo, l); writeReg(hi, h); }
      return true;
    }
    case M(DIV): case M(IDIV): {
      bool sign = mn == M(IDIV);
      ZydisRegister lo = w == 8 ? ZYDIS_REGISTER_AL : w == 16 ? ZYDIS_REGISTER_AX : w == 32 ? ZYDIS_REGISTER_EAX : ZYDIS_REGISTER_RAX;
      ZydisRegister hi = w == 8 ? ZYDIS_REGISTER_AH : w == 16 ? ZYDIS_REGISTER_DX : w == 32 ? ZYDIS_REGISTER_EDX : ZYDIS_REGISTER_RDX;
      Value *d = read(op(0)), *l = readReg(lo), *h = readReg(hi);
      trapIf(zero(d), TRAP_DIVIDE);
      // Compilers always extend the dividend first, so it fits one register.
      Value* narrow = b.CreateICmpEQ(h, sign ? b.CreateAShr(l, w - 1) : k(w, 0));
      if (sign) {
        Value* minus1 = b.CreateICmpEQ(d, ConstantInt::getAllOnesValue(t));
        narrow = b.CreateAnd(narrow, b.CreateNot(b.CreateAnd(minus1, b.CreateICmpEQ(l, ConstantInt::get(t, APInt::getSignedMinValue(w))))));
      }
      auto *fast = BasicBlock::Create(c, "", fn), *slow = BasicBlock::Create(c, "widediv", fn), *done = BasicBlock::Create(c, "", fn);
      b.CreateCondBr(narrow, fast, slow, MDBuilder(c).createLikelyBranchWeights());
      b.SetInsertPoint(fast);
      Value *q1 = sign ? b.CreateSDiv(l, d) : b.CreateUDiv(l, d), *r1 = sign ? b.CreateSRem(l, d) : b.CreateURem(l, d);
      b.CreateBr(done);
      auto* fastEnd = b.GetInsertBlock();
      b.SetInsertPoint(slow);
      Type* wide = iN(2 * w);
      Value* n = b.CreateOr(b.CreateShl(b.CreateZExt(h, wide), w), b.CreateZExt(l, wide));
      Value* dw = sign ? b.CreateSExt(d, wide) : b.CreateZExt(d, wide);
      if (sign) trapIf(b.CreateAnd(b.CreateICmpEQ(d, ConstantInt::getAllOnesValue(t)), b.CreateICmpEQ(n, ConstantInt::get(wide, APInt::getSignedMinValue(2 * w)))), TRAP_DIVIDE);
      Value *qw = sign ? b.CreateSDiv(n, dw) : b.CreateUDiv(n, dw), *rw = sign ? b.CreateSRem(n, dw) : b.CreateURem(n, dw);
      Value* q2 = b.CreateTrunc(qw, t);
      trapIf(b.CreateICmpNE(sign ? b.CreateSExt(q2, wide) : b.CreateZExt(q2, wide), qw), TRAP_DIVIDE);
      Value* r2 = b.CreateTrunc(rw, t);
      b.CreateBr(done);
      auto* slowEnd = b.GetInsertBlock();
      b.SetInsertPoint(done);
      auto *q = b.CreatePHI(t, 2), *r = b.CreatePHI(t, 2);
      q->addIncoming(q1, fastEnd); q->addIncoming(q2, slowEnd);
      r->addIncoming(r1, fastEnd); r->addIncoming(r2, slowEnd);
      writeReg(lo, q); writeReg(hi, r);
      cmp = {};
      return true;
    }
    case M(BSF): case M(TZCNT): case M(BSR): case M(LZCNT): {
      Value* v = read(op(1));
      bool low = mn == M(BSF) || mn == M(TZCNT);
      Value* r = b.CreateBinaryIntrinsic(low ? Intrinsic::cttz : Intrinsic::ctlz, v, b.getFalse());
      if (mn == M(BSF) || mn == M(BSR)) {
        if (!low) r = b.CreateSub(k(w, w - 1), r);
        // With a zero source the destination register stays unchanged.
        Value* old = gprRead(gprOf(op(0).reg.value).index);
        write(op(0), r);
        int gi = gprOf(op(0).reg.value).index;
        gprWrite(gi, b.CreateSelect(zero(v), old, gprRead(gi)));
        setFlag(zf, zero(v));
      } else {
        write(op(0), r);
        setFlag(cf, zero(v));
        setFlag(zf, zero(r));
      }
      return true;
    }
    case M(POPCNT): {
      Value* v = read(op(1));
      write(op(0), b.CreateUnaryIntrinsic(Intrinsic::ctpop, v));
      flagsLogic(v);
      setFlag(sf, b.getFalse()); setFlag(pf, b.getFalse());
      return true;
    }
    case M(BT): case M(BTS): case M(BTR): case M(BTC): {
      if (lock || (isMem(0) && isReg(1))) unsupported();
      Value* n = b.CreateAnd(read(op(1)), k(w, w - 1));
      Value *v = read(op(0)), *bit = b.CreateShl(k(w, 1), n);
      setFlag(cf, b.CreateIsNotNull(b.CreateAnd(v, bit)));
      if (mn == M(BTS)) write(op(0), b.CreateOr(v, bit));
      if (mn == M(BTR)) write(op(0), b.CreateAnd(v, b.CreateNot(bit)));
      if (mn == M(BTC)) write(op(0), b.CreateXor(v, bit));
      return true;
    }
    case M(CPUID):
      spill();
      b.CreateCall(external("monarch_cpuid", {b.getPtrTy()}), {state});
      reload();
      return true;
    case M(STMXCSR): write(op(0), b.CreateLoad(iN(32), field(offsetof(GuestState, mxcsr)))); return true;
    default: return false;
  }
}

bool Lifter::shifts() {
  auto mn = in->d.mnemonic;
  int w = op(0).size;
  switch (mn) {
    case M(SHL): case M(SHR): case M(SAR): case M(ROL): case M(ROR): case M(SHLD): case M(SHRD): break;
    default: return false;
  }
  if (in->d.attributes & ZYDIS_ATTRIB_HAS_LOCK) unsupported();
  bool dbl = mn == M(SHLD) || mn == M(SHRD);
  if (dbl && w < 32) unsupported();
  auto& co = op(dbl ? 2 : 1);
  Value* n = co.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (Value*)b.getInt64(co.imm.value.u) : b.CreateZExt(read(co), iN(64));
  n = b.CreateAnd(n, w == 64 ? 63 : 31);
  Value *v = read(op(0)), *none = zero(n), *r, *out, *ov;
  auto bitAt = [&](Value* x, Value* i) { return b.CreateTrunc(b.CreateLShr(x, b.CreateAnd(i, 63)), b.getInt1Ty()); };
  Value* before = b.CreateSub(n, b.getInt64(1));
  if (mn == M(SHL)) {
    Value* x = b.CreateZExt(v, iN(64));
    r = b.CreateTrunc(b.CreateShl(x, n), iN(w));
    out = b.CreateAnd(b.CreateICmpULE(n, b.getInt64(w)), bitAt(x, b.CreateSub(b.getInt64(w), n)));
    ov = b.CreateXor(negative(r), out);
  } else if (mn == M(SHR) || mn == M(SAR)) {
    bool s = mn == M(SAR);
    Value* x = s ? b.CreateSExt(v, iN(64)) : b.CreateZExt(v, iN(64));
    r = b.CreateTrunc(s ? b.CreateAShr(x, n) : b.CreateLShr(x, n), iN(w));
    out = bitAt(x, before);
    ov = s ? b.getFalse() : negative(v);
  } else if (dbl) {
    Value *o = read(op(1)), *nn = b.CreateTrunc(n, iN(w));
    bool left = mn == M(SHLD);
    r = left ? b.CreateIntrinsic(iN(w), Intrinsic::fshl, {v, o, nn}) : b.CreateIntrinsic(iN(w), Intrinsic::fshr, {o, v, nn});
    out = bitAt(b.CreateZExt(v, iN(64)), left ? b.CreateSub(b.getInt64(w), n) : before);
    ov = b.CreateXor(negative(r), negative(v));
  } else {
    bool left = mn == M(ROL);
    Value* nn = b.CreateTrunc(n, iN(w));
    r = b.CreateIntrinsic(iN(w), left ? Intrinsic::fshl : Intrinsic::fshr, {v, v, nn});
    out = left ? b.CreateTrunc(r, b.getInt1Ty()) : negative(r);
    ov = left ? b.CreateXor(negative(r), out) : b.CreateXor(negative(r), negative(b.CreateShl(r, 1)));
  }
  write(op(0), r);
  // A shift by zero leaves every flag alone.
  Value* old[] = {getFlag(cf), getFlag(of), getFlag(zf), getFlag(sf), getFlag(pf), getFlag(af)};
  AllocaInst* fl[] = {cf, of, zf, sf, pf, af};
  if (mn != M(ROL) && mn != M(ROR)) { setSZP(r); setFlag(af, b.getFalse()); }
  setFlag(cf, out);
  setFlag(of, ov);
  for (int i = 0; i < 6; i++) setFlag(fl[i], b.CreateSelect(none, old[i], getFlag(fl[i])));
  return true;
}

bool Lifter::strings() {
  if (in->d.meta.category != ZYDIS_CATEGORY_STRINGOP) return false;
  int bytes;
  bool movs = false;
  switch (in->d.mnemonic) {
    case M(MOVSB): movs = true; [[fallthrough]]; case M(STOSB): bytes = 1; break;
    case M(MOVSW): movs = true; [[fallthrough]]; case M(STOSW): bytes = 2; break;
    case M(MOVSD): movs = true; [[fallthrough]]; case M(STOSD): bytes = 4; break;
    case M(MOVSQ): movs = true; [[fallthrough]]; case M(STOSQ): bytes = 8; break;
    default: unsupported();
  }
  bool rep = in->d.attributes & ZYDIS_ATTRIB_HAS_REP;
  Value *di = gprRead(G_RDI), *n = rep ? gprRead(G_RCX) : b.getInt64(1), *len = b.CreateMul(n, b.getInt64(bytes));
  Value* src = gprRead(movs ? G_RSI : G_RAX);
  Type* args[] = {iN(64), iN(64), iN(64), iN(32)};
  b.CreateCall(external(movs ? "monarch_rep_movs" : "monarch_rep_stos", args), {di, src, n, b.getInt32(bytes)});
  gprWrite(G_RDI, b.CreateAdd(di, len));
  if (movs) gprWrite(G_RSI, b.CreateAdd(src, len));
  if (rep) gprWrite(G_RCX, b.getInt64(0));
  return true;
}

// ===== SSE =====

bool Lifter::sseMove() {
  Type *i64 = iN(64), *i32 = iN(32);
  bool x0 = isReg(0) && xmmOf(op(0).reg.value) >= 0, x1 = isReg(1) && xmmOf(op(1).reg.value) >= 0;
  auto zeroExtend = [&](Value* s) { return b.CreateInsertElement(Constant::getNullValue(vecTy(s->getType())), s, uint64_t(0)); };
  switch (in->d.mnemonic) {
    case M(MOVAPS): case M(MOVUPS): case M(MOVAPD): case M(MOVUPD): case M(MOVDQA): case M(MOVDQU): case M(LDDQU): case M(MOVNTPS): case M(MOVNTPD): case M(MOVNTDQ):
      writeVec(op(0), readVec(op(1), i64));
      return true;
    case M(MOVSS): case M(MOVSD): {
      Type* t = in->d.mnemonic == M(MOVSS) ? i32 : i64;
      if (x0 && x1) writeLow(op(0), readScalar(op(1), t));
      else if (x0) writeVec(op(0), zeroExtend(readScalar(op(1), t)));
      else store(address(op(0)), readScalar(op(1), t), classOf(op(0)));
      return true;
    }
    case M(MOVD): case M(MOVQ): {
      Type* t = in->d.mnemonic == M(MOVD) ? i32 : i64;
      if (!x0 && !x1) unsupported();
      Value* v = x1 ? readScalar(op(1), t) : read(op(1));
      if (x0) writeVec(op(0), zeroExtend(v));
      else write(op(0), v);
      return true;
    }
    case M(MOVLPS): case M(MOVLPD): case M(MOVHPS): case M(MOVHPD): {
      uint64_t lane = in->d.mnemonic == M(MOVHPS) || in->d.mnemonic == M(MOVHPD);
      if (x0) writeVec(op(0), b.CreateInsertElement(readVec(op(0), i64), load(address(op(1)), i64, classOf(op(1))), lane));
      else store(address(op(0)), b.CreateExtractElement(readVec(op(1), i64), lane), classOf(op(0)));
      return true;
    }
    case M(MOVHLPS): binary(i64, [&](Value* a, Value* x) { return shuffle(a, x, {3, 1}); }); return true;
    case M(MOVLHPS): binary(i64, [&](Value* a, Value* x) { return shuffle(a, x, {0, 2}); }); return true;
    case M(MOVMSKPS): case M(MOVMSKPD): case M(PMOVMSKB): {
      Type* e = in->d.mnemonic == M(MOVMSKPS) ? i32 : in->d.mnemonic == M(MOVMSKPD) ? i64 : iN(8);
      Value* s = negative(readVec(op(1), e));
      int n = vecTy(e)->getNumElements();
      writeReg(op(0).reg.value, b.CreateZExt(b.CreateBitCast(s, iN(n)), iN(op(0).size)));
      return true;
    }
    default: return false;
  }
}

// x86 returns the "integer indefinite" value for NaN and out-of-range input.
Value* Lifter::toInt(Value* x, int bits) {
  Type* t = x->getType();
  Type* it = t->isVectorTy() ? (Type*)FixedVectorType::get(iN(bits), cast<FixedVectorType>(t)->getNumElements()) : iN(bits);
  double lim = bits == 32 ? 2147483648.0 : 9223372036854775808.0;
  bool exact = t->getScalarSizeInBits() == 64 && bits == 32;  // -2147483648.9 still truncates into range
  Value* low = exact ? b.CreateFCmpOGT(x, ConstantFP::get(t, -lim - 1)) : b.CreateFCmpOGE(x, ConstantFP::get(t, -lim));
  Value* ok = b.CreateAnd(low, b.CreateFCmpOLT(x, ConstantFP::get(t, lim)));
  Value* v = b.CreateIntrinsic(Intrinsic::fptosi_sat, {it, t}, {x});
  return b.CreateSelect(ok, v, ConstantInt::get(it, APInt::getSignedMinValue(bits)));
}

bool Lifter::sseFloat() {
  auto mn = in->d.mnemonic;
  Type *f32 = b.getFloatTy(), *f64 = b.getDoubleTy(), *i32 = iN(32);
  auto minmax = [&](CmpInst::Predicate p) { return [this, p](Value* a, Value* x) { return b.CreateSelect(b.CreateFCmp(p, a, x), a, x); }; };
  auto sqrt = [&](Value*, Value* x) { return b.CreateUnaryIntrinsic(Intrinsic::sqrt, x); };
#define ARITH(NAME, FN) \
  case M(NAME##PS): binary(f32, FN); return true; \
  case M(NAME##PD): binary(f64, FN); return true; \
  case M(NAME##SS): scalar(f32, FN); return true; \
  case M(NAME##SD): scalar(f64, FN); return true;
  auto fadd = [&](Value* a, Value* x) { return b.CreateFAdd(a, x); };
  auto fsub = [&](Value* a, Value* x) { return b.CreateFSub(a, x); };
  auto fmul = [&](Value* a, Value* x) { return b.CreateFMul(a, x); };
  auto fdiv = [&](Value* a, Value* x) { return b.CreateFDiv(a, x); };
  auto round = [&](Value* x) { return b.CreateUnaryIntrinsic(Intrinsic::roundeven, x); };
  auto lowHalf = [&](Value* v) { return shuffle(v, v, {0, 1}); };
  auto widen = [&](Value* v) { return shuffle(v, Constant::getNullValue(v->getType()), {0, 1, 2, 3}); };
  auto halfSource = [&](Type* e) -> Value* {
    if (isMem(1)) return b.CreateBitCast(load(address(op(1)), iN(64), classOf(op(1))), FixedVectorType::get(e, 2));
    return lowHalf(readVec(op(1), e));
  };
  switch (mn) {
    ARITH(ADD, fadd) ARITH(SUB, fsub) ARITH(MUL, fmul) ARITH(DIV, fdiv) ARITH(SQRT, sqrt)
    ARITH(MIN, minmax(CmpInst::FCMP_OLT)) ARITH(MAX, minmax(CmpInst::FCMP_OGT))
    case M(UCOMISS): case M(COMISS): case M(UCOMISD): case M(COMISD): {
      Type* t = mn == M(UCOMISS) || mn == M(COMISS) ? f32 : f64;
      Value *a = readScalar(op(0), t), *x = readScalar(op(1), t);
      setFlag(zf, b.CreateFCmpUEQ(a, x)); setFlag(cf, b.CreateFCmpULT(a, x)); setFlag(pf, b.CreateFCmpUNO(a, x));
      setFlag(of, b.getFalse()); setFlag(sf, b.getFalse()); setFlag(af, b.getFalse());
      return true;
    }
    case M(CVTSI2SS): writeLow(op(0), b.CreateSIToFP(read(op(1)), f32)); return true;
    case M(CVTSI2SD): writeLow(op(0), b.CreateSIToFP(read(op(1)), f64)); return true;
    case M(CVTTSS2SI): write(op(0), toInt(readScalar(op(1), f32), op(0).size)); return true;
    case M(CVTTSD2SI): write(op(0), toInt(readScalar(op(1), f64), op(0).size)); return true;
    case M(CVTSS2SI): write(op(0), toInt(round(readScalar(op(1), f32)), op(0).size)); return true;
    case M(CVTSD2SI): write(op(0), toInt(round(readScalar(op(1), f64)), op(0).size)); return true;
    case M(CVTSS2SD): writeLow(op(0), b.CreateFPExt(readScalar(op(1), f32), f64)); return true;
    case M(CVTSD2SS): writeLow(op(0), b.CreateFPTrunc(readScalar(op(1), f64), f32)); return true;
    case M(CVTDQ2PS): writeVec(op(0), b.CreateSIToFP(readVec(op(1), i32), vecTy(f32))); return true;
    case M(CVTTPS2DQ): writeVec(op(0), toInt(readVec(op(1), f32), 32)); return true;
    case M(CVTPS2DQ): writeVec(op(0), toInt(round(readVec(op(1), f32)), 32)); return true;
    case M(CVTDQ2PD): writeVec(op(0), b.CreateSIToFP(halfSource(i32), vecTy(f64))); return true;
    case M(CVTPS2PD): writeVec(op(0), b.CreateFPExt(halfSource(f32), vecTy(f64))); return true;
    case M(CVTPD2PS): writeVec(op(0), widen(b.CreateFPTrunc(readVec(op(1), f64), FixedVectorType::get(f32, 2)))); return true;
    case M(CVTTPD2DQ): writeVec(op(0), widen(toInt(readVec(op(1), f64), 32))); return true;
    case M(CVTPD2DQ): writeVec(op(0), widen(toInt(round(readVec(op(1), f64)), 32))); return true;
    case M(CMPPS): case M(CMPPD): case M(CMPSS): case M(CMPSD): {
      static const CmpInst::Predicate p[8] = {CmpInst::FCMP_OEQ, CmpInst::FCMP_OLT, CmpInst::FCMP_OLE, CmpInst::FCMP_UNO, CmpInst::FCMP_UNE, CmpInst::FCMP_UGE, CmpInst::FCMP_UGT, CmpInst::FCMP_ORD};
      auto pred = p[op(2).imm.value.u & 7];
      bool isSingle = mn == M(CMPPS) || mn == M(CMPSS), packed = mn == M(CMPPS) || mn == M(CMPPD);
      Type *t = isSingle ? f32 : f64, *it = iN(isSingle ? 32 : 64);
      if (packed) writeVec(op(0), b.CreateSExt(b.CreateFCmp(pred, readVec(op(0), t), readVec(op(1), t)), vecTy(it)));
      else writeLow(op(0), b.CreateSExt(b.CreateFCmp(pred, readScalar(op(0), t), readScalar(op(1), t)), it));
      return true;
    }
    case M(SHUFPS): { int s = op(2).imm.value.u; binary(i32, [&](Value* a, Value* x) { return shuffle(a, x, {s & 3, s >> 2 & 3, 4 + (s >> 4 & 3), 4 + (s >> 6 & 3)}); }); return true; }
    case M(SHUFPD): { int s = op(2).imm.value.u; binary(iN(64), [&](Value* a, Value* x) { return shuffle(a, x, {s & 1, 2 + (s >> 1 & 1)}); }); return true; }
    default: return false;
  }
}

bool Lifter::sseInteger() {
  auto mn = in->d.mnemonic;
  Type *i8 = iN(8), *i16 = iN(16), *i32 = iN(32), *i64 = iN(64);
  // MMX forms share these mnemonics; readVec rejects them.
  auto bin = [&](Type* e, Instruction::BinaryOps o) { binary(e, [&](Value* a, Value* x) { return b.CreateBinOp(o, a, x); }); return true; };
  auto sat = [&](Type* e, Intrinsic::ID id) { binary(e, [&](Value* a, Value* x) { return b.CreateBinaryIntrinsic(id, a, x); }); return true; };
  auto cmpv = [&](Type* e, CmpInst::Predicate p) { binary(e, [&](Value* a, Value* x) { return b.CreateSExt(b.CreateICmp(p, a, x), vecTy(e)); }); return true; };
  auto unpack = [&](Type* e, bool high) {
    int n = vecTy(e)->getNumElements();
    SmallVector<int, 16> mask;
    for (int i = 0; i < n / 2; i++) { int s = i + (high ? n / 2 : 0); mask.push_back(s); mask.push_back(n + s); }
    binary(e, [&](Value* a, Value* x) { return shuffle(a, x, mask); });
    return true;
  };
  auto wideMul = [&](Type* e, bool sign, auto&& fn) {
    auto* wt = FixedVectorType::get(iN(2 * e->getScalarSizeInBits()), vecTy(e)->getNumElements());
    auto ext = [&](Value* v) { return sign ? b.CreateSExt(v, wt) : b.CreateZExt(v, wt); };
    binary(e, [&](Value* a, Value* x) { return fn(ext(a), ext(x)); });
    return true;
  };
  auto high16 = [&](Value* a, Value* x) { return b.CreateTrunc(b.CreateLShr(b.CreateMul(a, x), 16), vecTy(i16)); };
  auto pack = [&](Type* from, Type* to, int64_t lo, int64_t hi) {
    int n = vecTy(from)->getNumElements();
    auto clamp = [&](Value* v) {
      v = b.CreateBinaryIntrinsic(Intrinsic::smax, v, ConstantInt::getSigned(v->getType(), lo));
      v = b.CreateBinaryIntrinsic(Intrinsic::smin, v, ConstantInt::getSigned(v->getType(), hi));
      return b.CreateTrunc(v, FixedVectorType::get(to, n));
    };
    SmallVector<int, 16> all;
    for (int i = 0; i < 2 * n; i++) all.push_back(i);
    Value *a = clamp(readVec(op(0), from)), *x = clamp(readVec(op(1), from));
    writeVec(op(0), shuffle(a, x, all));
    return true;
  };
  auto shift = [&](Type* e, Instruction::BinaryOps o) {
    int w = e->getScalarSizeInBits();
    Value* n = op(1).type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (Value*)b.getInt64(op(1).imm.value.u & 255) : b.CreateExtractElement(readVec(op(1), i64), uint64_t(0));
    Value *v = readVec(op(0), e), *big = b.CreateICmpUGE(n, b.getInt64(w));
    n = b.CreateSelect(big, b.getInt64(o == Instruction::AShr ? w - 1 : 0), n);
    Value* r = b.CreateBinOp(o, v, b.CreateVectorSplat(vecTy(e)->getNumElements(), b.CreateTrunc(n, e)));
    if (o != Instruction::AShr) r = b.CreateSelect(big, Constant::getNullValue(r->getType()), r);
    writeVec(op(0), r);
    return true;
  };
  auto average = [&](Type* e) {
    auto* wt = FixedVectorType::get(iN(2 * e->getScalarSizeInBits()), vecTy(e)->getNumElements());
    binary(e, [&](Value* a, Value* x) { return b.CreateTrunc(b.CreateLShr(b.CreateAdd(b.CreateAdd(b.CreateZExt(a, wt), b.CreateZExt(x, wt)), ConstantInt::get(wt, 1)), 1), vecTy(e)); });
    return true;
  };
  switch (mn) {
    case M(ANDPS): case M(ANDPD): case M(PAND): return bin(i64, Instruction::And);
    case M(ORPS): case M(ORPD): case M(POR): return bin(i64, Instruction::Or);
    case M(XORPS): case M(XORPD): case M(PXOR):
      if (isReg(1) && op(0).reg.value == op(1).reg.value) { writeVec(op(0), Constant::getNullValue(vecTy(i64))); return true; }
      return bin(i64, Instruction::Xor);
    case M(ANDNPS): case M(ANDNPD): case M(PANDN): binary(i64, [&](Value* a, Value* x) { return b.CreateAnd(b.CreateNot(a), x); }); return true;
    case M(PADDB): return bin(i8, Instruction::Add); case M(PADDW): return bin(i16, Instruction::Add);
    case M(PADDD): return bin(i32, Instruction::Add); case M(PADDQ): return bin(i64, Instruction::Add);
    case M(PSUBB): return bin(i8, Instruction::Sub); case M(PSUBW): return bin(i16, Instruction::Sub);
    case M(PSUBD): return bin(i32, Instruction::Sub); case M(PSUBQ): return bin(i64, Instruction::Sub);
    case M(PMULLW): return bin(i16, Instruction::Mul);
    case M(PADDSB): return sat(i8, Intrinsic::sadd_sat); case M(PADDSW): return sat(i16, Intrinsic::sadd_sat);
    case M(PADDUSB): return sat(i8, Intrinsic::uadd_sat); case M(PADDUSW): return sat(i16, Intrinsic::uadd_sat);
    case M(PSUBSB): return sat(i8, Intrinsic::ssub_sat); case M(PSUBSW): return sat(i16, Intrinsic::ssub_sat);
    case M(PSUBUSB): return sat(i8, Intrinsic::usub_sat); case M(PSUBUSW): return sat(i16, Intrinsic::usub_sat);
    case M(PMINUB): return sat(i8, Intrinsic::umin); case M(PMAXUB): return sat(i8, Intrinsic::umax);
    case M(PMINSW): return sat(i16, Intrinsic::smin); case M(PMAXSW): return sat(i16, Intrinsic::smax);
    case M(PAVGB): return average(i8); case M(PAVGW): return average(i16);
    case M(PCMPEQB): return cmpv(i8, CmpInst::ICMP_EQ); case M(PCMPEQW): return cmpv(i16, CmpInst::ICMP_EQ); case M(PCMPEQD): return cmpv(i32, CmpInst::ICMP_EQ);
    case M(PCMPGTB): return cmpv(i8, CmpInst::ICMP_SGT); case M(PCMPGTW): return cmpv(i16, CmpInst::ICMP_SGT); case M(PCMPGTD): return cmpv(i32, CmpInst::ICMP_SGT);
    case M(PMULHW): return wideMul(i16, true, high16);
    case M(PMULHUW): return wideMul(i16, false, high16);
    case M(PMADDWD): return wideMul(i16, true, [&](Value* a, Value* x) { Value* p = b.CreateMul(a, x); return b.CreateAdd(shuffle(p, p, {0, 2, 4, 6}), shuffle(p, p, {1, 3, 5, 7})); });
    case M(PMULUDQ): binary(i64, [&](Value* a, Value* x) { auto lo = [&](Value* v) { return b.CreateAnd(v, ConstantInt::get(v->getType(), 0xffffffffu)); }; return b.CreateMul(lo(a), lo(x)); }); return true;
    case M(PSADBW): {
      auto* w16 = FixedVectorType::get(i16, 16);
      Value* d = b.CreateSub(b.CreateZExt(readVec(op(0), i8), w16), b.CreateZExt(readVec(op(1), i8), w16));
      d = b.CreateBinaryIntrinsic(Intrinsic::abs, d, b.getFalse());
      Value* r = Constant::getNullValue(vecTy(i64));
      for (int h = 0; h < 2; h++) {
        SmallVector<int, 8> s;
        for (int i = 0; i < 8; i++) s.push_back(8 * h + i);
        r = b.CreateInsertElement(r, b.CreateZExt(b.CreateAddReduce(shuffle(d, d, s)), i64), uint64_t(h));
      }
      writeVec(op(0), r);
      return true;
    }
    case M(PACKSSWB): return pack(i16, i8, -128, 127);
    case M(PACKUSWB): return pack(i16, i8, 0, 255);
    case M(PACKSSDW): return pack(i32, i16, -32768, 32767);
    case M(PUNPCKLBW): return unpack(i8, false); case M(PUNPCKHBW): return unpack(i8, true);
    case M(PUNPCKLWD): return unpack(i16, false); case M(PUNPCKHWD): return unpack(i16, true);
    case M(PUNPCKLDQ): case M(UNPCKLPS): return unpack(i32, false); case M(PUNPCKHDQ): case M(UNPCKHPS): return unpack(i32, true);
    case M(PUNPCKLQDQ): case M(UNPCKLPD): return unpack(i64, false); case M(PUNPCKHQDQ): case M(UNPCKHPD): return unpack(i64, true);
    case M(PSLLW): return shift(i16, Instruction::Shl); case M(PSLLD): return shift(i32, Instruction::Shl); case M(PSLLQ): return shift(i64, Instruction::Shl);
    case M(PSRLW): return shift(i16, Instruction::LShr); case M(PSRLD): return shift(i32, Instruction::LShr); case M(PSRLQ): return shift(i64, Instruction::LShr);
    case M(PSRAW): return shift(i16, Instruction::AShr); case M(PSRAD): return shift(i32, Instruction::AShr);
    case M(PSLLDQ): case M(PSRLDQ): {
      int n = std::min<uint64_t>(op(1).imm.value.u, 16);
      Value *v = readVec(op(0), i8), *z = Constant::getNullValue(vecTy(i8));
      SmallVector<int, 16> s;
      for (int i = 0; i < 16; i++) s.push_back(mn == M(PSLLDQ) ? 16 - n + i : n + i);
      writeVec(op(0), mn == M(PSLLDQ) ? shuffle(z, v, s) : shuffle(v, z, s));
      return true;
    }
    case M(PSHUFD): { int s = op(2).imm.value.u; Value* v = readVec(op(1), i32); writeVec(op(0), shuffle(v, v, {s & 3, s >> 2 & 3, s >> 4 & 3, s >> 6 & 3})); return true; }
    case M(PSHUFLW): { int s = op(2).imm.value.u; Value* v = readVec(op(1), i16); writeVec(op(0), shuffle(v, v, {s & 3, s >> 2 & 3, s >> 4 & 3, s >> 6 & 3, 4, 5, 6, 7})); return true; }
    case M(PSHUFHW): { int s = op(2).imm.value.u; Value* v = readVec(op(1), i16); writeVec(op(0), shuffle(v, v, {0, 1, 2, 3, 4 + (s & 3), 4 + (s >> 2 & 3), 4 + (s >> 4 & 3), 4 + (s >> 6 & 3)})); return true; }
    case M(PEXTRW): if (!isReg(0)) unsupported(); writeReg(op(0).reg.value, b.CreateZExt(b.CreateExtractElement(readVec(op(1), i16), op(2).imm.value.u & 7), iN(op(0).size))); return true;
    case M(PINSRW): {
      Value* v = isMem(1) ? load(address(op(1)), i16, classOf(op(1))) : b.CreateTrunc(readReg(op(1).reg.value), i16);
      writeVec(op(0), b.CreateInsertElement(readVec(op(0), i16), v, op(2).imm.value.u & 7));
      return true;
    }
    default: return false;
  }
}

// ===== driver =====

void Lifter::instruction(const Insn& i) {
  st.instructions++;
  if (i.d.mnemonic != M(LEA) && i.d.mnemonic != M(NOP))
    for (int n = 0; n < i.d.operand_count_visible; n++)
      if (i.op[n].type == ZYDIS_OPERAND_TYPE_MEMORY) {
        auto cl = classOf(i.op[n]);
        if (cl == MemClass::Heap && misaligned()) st.misaligned++;
        (cl == MemClass::Heap ? st.heap : cl == MemClass::Stack ? st.stack : st.constant)++;
      }
  if (strings() || sseMove() || sseFloat() || sseInteger() || integer() || shifts()) return;
  unsupported();
}

llvm::Function* Lifter::run() {
  if (!f.error.empty()) throw LiftError(f.error);
  auto callee = m.getOrInsertFunction(functionName(f.entry), FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false));
  fn = cast<llvm::Function>(callee.getCallee());
  fn->setVisibility(GlobalValue::HiddenVisibility);
  fn->setDoesNotThrow();
  fn->addParamAttr(0, Attribute::NoAlias);
  fn->addParamAttr(0, Attribute::getWithAlignment(c, Align(64)));
  fn->addParamAttr(0, Attribute::getWithDereferenceableBytes(c, sizeof(GuestState)));
  state = fn->getArg(0);
  collectRegisters();

  // The "line number" of every ARM instruction is the image offset of the x86
  // instruction it came from. Profiles, crash reports and debuggers rely on it.
  DICompileUnit* cu = m.debug_compile_units().empty() ? nullptr : *m.debug_compile_units_begin();
  DIBuilder di(m, true, cu);
  if (!cu) {
    m.addModuleFlag(Module::Warning, "Debug Info Version", DEBUG_METADATA_VERSION);
    cu = di.createCompileUnit(dwarf::DW_LANG_C, di.createFile("x86", "."), "monarchc", true, "", 0, "", DICompileUnit::LineTablesOnly);
  }
  scope = di.createFunction(cu->getFile(), fn->getName(), "", cu->getFile(), unsigned(f.entry - img.base()), di.createSubroutineType({}), 0, DINode::FlagZero, DISubprogram::SPFlagDefinition);
  fn->setSubprogram(scope);
  b.SetCurrentDebugLocation(DILocation::get(c, unsigned(f.entry - img.base()), 0, scope));
  di.finalizeSubprogram(scope);

  auto* entry = BasicBlock::Create(c, "entry", fn);
  b.SetInsertPoint(entry);
  for (int i = 0; i < 16; i++) {
    if (usesGpr[i]) gpr[i] = b.CreateAlloca(iN(64));
    if (usesXmm[i]) xmm[i] = b.CreateAlloca(vecTy(iN(64)));
  }
  for (auto* fl : {&cf, &pf, &af, &zf, &sf, &of}) {
    *fl = b.CreateAlloca(b.getInt1Ty());
    b.CreateStore(b.getFalse(), *fl);
  }
  reload();
  for (uint64_t a : f.leaders) if (f.insns.count(a)) blocks[a] = BasicBlock::Create(c, "", fn);
  if (!blocks.count(f.entry)) throw LiftError("no code");
  b.CreateBr(blocks[f.entry]);
  auto go = [&](uint64_t a) { auto it = blocks.find(a); return it == blocks.end() ? nullptr : it->second; };

  for (auto& [start, bb] : blocks) {
    b.SetInsertPoint(bb);
    cmp = {};
    for (uint64_t a = start;;) {
      auto it = f.insns.find(a);
      if (it == f.insns.end()) { trap(TRAP_UNREACHABLE); break; }  // after a call that does not return
      if (a != start) if (auto* next = go(a)) { b.CreateBr(next); break; }
      const Insn& i = it->second;
      auto cat = i.d.meta.category;
      at(i);
      if (cat == ZYDIS_CATEGORY_RET) {
        st.instructions++;
        Value* back = pop(iN(64), MemClass::Stack);
        if (i.d.operand_count_visible) gprWrite(G_RSP, b.CreateAdd(gprRead(G_RSP), b.getInt64(i.op[0].imm.value.u)));
        b.CreateStore(back, field(offsetof(GuestState, rip)));
        spill();
        b.CreateRetVoid();
        break;
      }
      if (i.d.mnemonic == M(UD2) || i.d.mnemonic == M(INT3) || i.d.mnemonic == M(HLT)) {
        trap(i.d.mnemonic == M(INT3) ? TRAP_INT3 : TRAP_UD);
        break;
      }
      if (cat == ZYDIS_CATEGORY_CALL) { st.instructions++; call(i); a = i.next(); continue; }
      if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
        st.instructions++;
        if (auto t = i.target()) {
          if (auto* n = go(*t)) b.CreateBr(n); else leaveTo(*t);
          break;
        }
        // `jmp [rip+slot]` is an import stub, not a switch.
        if (isMem(0) && op(0).mem.base == ZYDIS_REGISTER_RIP) st.importStubs++; else st.indirectJumps++;
        Value* target = read(op(0));
        if (auto sw = f.switches.find(a); sw != f.switches.end()) {
          st.resolvedJumps++;
          auto* other = BasicBlock::Create(c, "", fn);
          auto* s = b.CreateSwitch(b.CreateSub(target, imageAddress(img.base())), other, sw->second.size());
          for (uint64_t t : sw->second) if (auto* n = go(t)) s->addCase(b.getInt64(t - img.base()), n);
          b.SetInsertPoint(other);
        }
        leaveIndirect(target);
        break;
      }
      if (cat == ZYDIS_CATEGORY_COND_BR) {
        st.instructions++;
        int cc = conditionOf(i.d.mnemonic);
        if (cc < 0 || !i.target()) unsupported();
        auto side = [&](uint64_t t, bool taken) -> BasicBlock* {
          if (auto* n = go(t)) return n;
          IRBuilderBase::InsertPointGuard g(b);
          auto* out = BasicBlock::Create(c, "", fn);
          b.SetInsertPoint(out);
          if (taken) leaveTo(t); else trap(TRAP_UNREACHABLE);
          return out;
        };
        Value* v = condition(cc);
        auto *yes = side(*i.target(), true), *no = side(i.next(), false);
        b.CreateCondBr(v, yes, no);
        break;
      }
      instruction(i);
      a = i.next();
    }
  }
  return fn;
}

}  // namespace

llvm::Function* liftFunction(Module& m, const ElfImage& img, const Function& f, const LiftOptions& o, LiftStats& st) {
  Lifter l(m, img, f, o, st);
  try {
    return l.run();
  } catch (LiftError&) {
    if (auto* fn = m.getFunction(functionName(f.entry))) {
      fn->deleteBody();
      fn->setSubprogram(nullptr);
      fn->setVisibility(GlobalValue::DefaultVisibility);
    }
    throw;
  }
}

}  // namespace monarch
