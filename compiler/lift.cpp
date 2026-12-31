#include "lift.h"

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Support/xxhash.h>

#include <array>
#include <deque>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "../runtime/guest_state.h"

namespace monarch {

using namespace llvm;

std::string functionName(uint64_t a) {
  char s[32];
  snprintf(s, sizeof s, "monarch_fn_%llx", (unsigned long long)a);
  return s;
}

std::string bodyName(uint64_t a) {
  char s[32];
  snprintf(s, sizeof s, "monarch_body_%llx", (unsigned long long)a);
  return s;
}

GlobalVariable* moduleSymbol(Module& m) {
  auto* i8 = Type::getInt8Ty(m.getContext());
  auto* g = cast<GlobalVariable>(m.getOrInsertGlobal("monarch_module", i8));
  if (g->isDeclaration()) g->setVisibility(GlobalValue::HiddenVisibility);
  return g;
}

Constant* distance(Constant* to, Constant* from) {
  auto* i64 = Type::getInt64Ty(to->getContext());
  return ConstantExpr::getTrunc(ConstantExpr::getSub(ConstantExpr::getPtrToInt(to, i64), ConstantExpr::getPtrToInt(from, i64)), Type::getInt32Ty(to->getContext()));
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

// Arguments keep the System V order, so forwarded ones tend to stay in place.
constexpr int kOrder[16] = {G_RDI, G_RSI, G_RDX, G_RCX, 8, 9, G_RSP, G_RAX, 10, 11, G_RBX, G_RBP, 12, 13, 14, 15};
constexpr int kReturnOrder[16] = {G_RAX, G_RDX, G_RCX, G_RSI, G_RDI, 8, 9, 10, 11, G_RBX, G_RBP, 12, 13, 14, 15, G_RSP};

FunctionType* bodyType(LLVMContext& c, const Contract& k) {
  Type *i64 = Type::getInt64Ty(c), *vec = FixedVectorType::get(i64, 2);
  SmallVector<Type*, 16> args{PointerType::getUnqual(c)}, rets;
  for (int r : kOrder) if (k.in & gprBit(r)) args.push_back(i64);
  for (int r : kReturnOrder) if (r != G_RSP && k.out & gprBit(r)) rets.push_back(i64);
  for (int r = 0; r < 16; r++) {
    if (k.in & xmmBit(r)) args.push_back(vec);
    if (k.out & xmmBit(r)) rets.push_back(vec);
  }
  Type* ret = rets.empty() ? Type::getVoidTy(c) : rets.size() == 1 ? rets[0] : (Type*)StructType::get(c, rets);
  return FunctionType::get(ret, args, false);
}

class Lifter {
 public:
  Lifter(Module& m, const ElfImage& img, const Function& f, const Contracts& all, const LiftOptions& o, LiftStats& st)
      : m(m), c(m.getContext()), b(c), img(img), f(f), all(all), own(all.proven(f.entry)), opt(o), st(st) {}

  llvm::Function* run();

 private:
  // ---- types and constants
  Type* iN(int n) { return b.getIntNTy(n); }
  Type* fp(int n) { return n == 32 ? b.getFloatTy() : b.getDoubleTy(); }
  FixedVectorType* vecTy(Type* e) { return FixedVectorType::get(e, 128 / e->getScalarSizeInBits()); }
  Constant* k(int bits, uint64_t v) { return ConstantInt::get(c, APInt(64, v).trunc(bits)); }
  [[noreturn]] void unsupported() { throw LiftError(ZydisMnemonicGetString(in->d.mnemonic), in->addr); }

  // ---- guest state
  Value* field(size_t off);
  void spill(RegSet which = kAllRegs);
  void reload(RegSet which = kAllRegs);
  void forget(RegSet which);  // values nobody may look at
  Value* missing(Type* t);
  Value* loadFlagsWord();
  void storeFlagsWord();
  Value* flagsWord();
  void setFlags(Value* word, int which);
  Value* gprRead(int i) { return get(i); }
  void gprWrite(int i, Value* v) { set(i, v); }
  Value* xmmRead(int i) { return get(16 + i); }
  void xmmWrite(int i, Value* v) { set(16 + i, v); }

  // ---- values of registers and flags, see "values" below
  enum Cell { cf = 32, pf, af, zf, sf, of, kCells };  // 0-15 general registers, 16-31 vector registers
  struct Later {  // a flag that is computed when somebody reads it
    struct Def { Value* v = nullptr; const Later* later = nullptr; explicit operator bool() const { return v || later; } };
    enum Kind { Zero, Equal, Negative, Parity, Carry4, Below, AddOverflow, SubOverflow, Bit, FloatEqual, FloatBelow, Unordered, Choice, Differ } kind;
    Value *a = nullptr, *x = nullptr, *r = nullptr;
    Def yes = {}, no = {};
  };
  using Def = Later::Def;
  using Defs = std::array<Def, kCells>;
  Type* typeOf(int cell) { return cell < 16 ? iN(64) : cell < 32 ? (Type*)vecTy(iN(64)) : b.getInt1Ty(); }
  void set(int cell, Value* v) { (*here())[cell] = {v, nullptr}; }
  Value* get(int cell);
  Defs* here();
  Def find(int cell, BasicBlock* bb);
  Value* compute(const Def& d, IRBuilder<>& at);
  void connect();
  Value* readReg(ZydisRegister r);
  void writeReg(ZydisRegister r, Value* v);

  // ---- memory
  Value* imageAddress(uint64_t a) {
    if (img.fixed()) return b.getInt64(a);
    return b.CreatePtrToInt(b.CreateConstGEP1_64(b.getInt8Ty(), imageSymbol(m), a - img.base()), iN(64));
  }
  Value* address(const Operand& o, bool withSegment = true);
  MemClass classOf(const Operand& o);
  Value* load(Value* addr, Type* t, MemClass cl);
  bool misaligned(char kind, int bytes);
  void store(Value* addr, Value* v, MemClass cl);
  MemClass pushClass() { return f.frameEscapes ? MemClass::Heap : MemClass::Stack; }
  void push(Value* v, MemClass cl);
  Value* pop(Type* t, MemClass cl);

  // ---- operands
  Value* read(const Operand& o);
  void write(const Operand& o, Value* v);
  Value* immediate(const Operand& o, int bits) { return k(bits, o.imm.value.u); }
  Value* readVec(const Operand& o, Type* elem);
  void writeVec(const Operand& o, Value* v);
  Value* readScalar(const Operand& o, Type* t);
  void writeLow(const Operand& o, Value* scalar);
  const Operand& op(int i) { return in->op[i]; }
  bool isMem(int i) { return op(i).type == ZYDIS_OPERAND_TYPE_MEMORY; }
  bool isReg(int i) { return op(i).type == ZYDIS_OPERAND_TYPE_REGISTER; }

  // ---- flags
  void setFlag(int fl, Value* v) { set(fl, v); cmp = {}; }
  void setFlag(int fl, const Def& d) { (*here())[fl] = d; cmp = {}; }
  void setFlag(int fl, const Later& how) { setFlag(fl, later(how)); }
  Def later(const Later& how) { return {nullptr, &laters.emplace_back(how)}; }
  Value* getFlag(int fl) { return get(fl); }
  Value* zero(Value* v) { return b.CreateIsNull(v); }
  Value* negative(Value* v) { return b.CreateICmpSLT(v, Constant::getNullValue(v->getType())); }
  void setSZP(Value* r);
  void setAF(Value* a, Value* x, Value* r) { setFlag(af, {Later::Carry4, a, x, r}); }
  void flagsLogic(Value* r);
  Value* add(Value* a, Value* x, Value* carry);
  Value* sub(Value* a, Value* x, Value* borrow);
  Value* condition(int cc);

  // ---- control flow
  CallBase* callOut(FunctionCallee to, ArrayRef<Value*> args);
  BasicBlock* landing(uint64_t pad);
  BasicBlock* leftByException();
  void callSetjmp(SaveMask mask);
  void systemCall();
  void trap(uint32_t kind);
  void trapIf(Value* cond, uint32_t kind);
  FunctionType* bodyType(const Contract& k) { return monarch::bodyType(c, k); }
  FunctionCallee body(uint64_t a, const Contract& k);
  void callBody(FunctionCallee to, const Contract& k);
  void callUnknown(Value* target, std::optional<uint64_t> address, Value* back, uint64_t slot = 0);
  void callExpected(Value* target, const Contract& k, Value* back, uint64_t slot);
  void leave();
  void leaveEntry(Value* sp);
  DISubprogram* describe(llvm::Function*);
  void call(const Insn& i);
  void leaveTo(uint64_t target);
  void leaveIndirect(Value* target);
  void leaveIntoUnknown(Value* target);
  FunctionCallee external(const char* name, ArrayRef<Type*> args, Type* result = nullptr) {
    return m.getOrInsertFunction(name, FunctionType::get(result ? result : b.getVoidTy(), args, false));
  }

  void collectRegisters();
  void at(const Insn& i) {
    in = &i;
    if (scope) b.SetCurrentDebugLocation(DILocation::get(c, unsigned(i.addr - img.base()), 0, scope));
  }
  void instruction(const Insn& i);
  bool integer();
  bool shifts();
  bool x87(), sse4(), compareStrings(int bytes, bool cmps), strings();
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
  const Contracts& all;
  const Contract* own;  // null: the function keeps all registers in GuestState between calls
  bool direct = false;  // with a contract, but only unknown callers: its body is the entry for them
  Value* entryStack = nullptr;  // of a direct function: where its return address is
  const LiftOptions& opt;
  LiftStats& st;
  llvm::Function* fn = nullptr;
  Value* state = nullptr;
  const Insn* in = nullptr;
  Value* resumeStack = nullptr;  // rsp before the current call
  BasicBlock* left = nullptr;    // see leftByException()
  std::map<uint64_t, BasicBlock*> closedPads;  // see landing()
  DISubprogram* scope = nullptr;
  bool usesGpr[16] = {}, usesXmm[16] = {};
  std::unordered_map<BasicBlock*, Defs> defs;  // at the end of each block, as far as it is written
  std::deque<Later> laters;
  std::vector<std::pair<PHINode*, int>> open;  // their operands are filled in by connect()
  BasicBlock* current = nullptr;               // the block `currentDefs` belongs to
  Defs* currentDefs = nullptr;
  std::map<std::pair<BasicBlock*, size_t>, Value*> fields;
  bool backward = false;  // the direction flag: std only counts until the end of its block
  Compare cmp;  // operands of the last cmp/sub while its flags are current
  std::map<uint64_t, BasicBlock*> blocks;
  std::unordered_set<BasicBlock*> joins;  // blocks of the x86 code: what leads to them is known at the end
};

// ===== values =====

// Registers and flags become SSA values while the code is read (Braun et al.,
// "Simple and Efficient Construction of Static Single Assignment Form", 2013).
// Nothing is made for a register or flag that nobody reads. Most flags are of
// that kind, and removing them later took most of the time of a translation.

Lifter::Defs* Lifter::here() {
  if (auto* bb = b.GetInsertBlock(); bb != current) {
    current = bb;
    currentDefs = &defs[bb];
  }
  return currentDefs;
}

Value* Lifter::field(size_t off) {
  auto make = [&] { return b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), state, off); };
  if (b.GetInsertPoint() != b.GetInsertBlock()->end()) return make();
  Value*& at = fields[{b.GetInsertBlock(), off}];
  if (!at) at = make();
  return at;
}

Value* Lifter::get(int cell) {
  Def& d = (*here())[cell];
  if (!d) {
    Def found = find(cell, b.GetInsertBlock());
    d = found;
  }
  if (!d.v) d = {compute(d, b), nullptr};
  return d.v;
}

// What the cell holds at the end of the block, for the current block: now.
Lifter::Def Lifter::find(int cell, BasicBlock* bb) {
  SmallVector<Defs*, 8> way;
  Def d;
  for (;;) {
    Defs& at = defs[bb];
    if ((d = at[cell])) break;
    way.push_back(&at);
    BasicBlock* from = joins.count(bb) ? nullptr : bb->getSinglePredecessor();
    if (!from) {
      auto* phi = PHINode::Create(typeOf(cell), 2, "", bb->begin());
      open.push_back({phi, cell});
      d = {phi, nullptr};
      break;
    }
    bb = from;
  }
  for (Defs* at : way) (*at)[cell] = d;
  return d;
}

Value* Lifter::compute(const Def& d, IRBuilder<>& at) {
  if (d.v) return d.v;
  const Later& l = *d.later;
  auto below0 = [&](Value* v) { return at.CreateICmpSLT(v, Constant::getNullValue(v->getType())); };
  switch (l.kind) {
    case Later::Zero: return at.CreateIsNull(l.r);
    case Later::Equal: return at.CreateICmpEQ(l.a, l.x);
    case Later::Negative: return below0(l.r);
    case Later::Parity: return at.CreateNot(at.CreateTrunc(at.CreateUnaryIntrinsic(Intrinsic::ctpop, at.CreateTrunc(l.r, at.getInt8Ty())), at.getInt1Ty()));
    case Later::Carry4: return at.CreateTrunc(at.CreateLShr(at.CreateXor(at.CreateXor(l.a, l.x), l.r), 4), at.getInt1Ty());
    case Later::Below: return at.CreateICmpULT(l.a, l.x);
    case Later::AddOverflow: return below0(at.CreateAnd(at.CreateXor(l.a, l.r), at.CreateXor(l.x, l.r)));
    case Later::SubOverflow: return below0(at.CreateAnd(at.CreateXor(l.a, l.x), at.CreateXor(l.a, l.r)));
    case Later::Bit: return at.CreateTrunc(at.CreateLShr(l.a, l.x), at.getInt1Ty());
    case Later::FloatEqual: return at.CreateFCmpUEQ(l.a, l.x);
    case Later::FloatBelow: return at.CreateFCmpULT(l.a, l.x);
    case Later::Unordered: return at.CreateFCmpUNO(l.a, l.x);
    case Later::Differ: {
      Value* first = compute(l.yes, at);
      return at.CreateXor(first, compute(l.no, at));
    }
    case Later::Choice: {
      Value* yes = compute(l.yes, at);
      return at.CreateSelect(l.a, yes, compute(l.no, at));
    }
  }
  llvm_unreachable("kind of flag");
}

// All blocks are complete now: fills in where the values of each join come from.
void Lifter::connect() {
  for (size_t i = 0; i < open.size(); i++) {  // grows on the way
    auto [phi, cell] = open[i];
    for (BasicBlock* from : predecessors(phi->getParent())) {
      Def d = find(cell, from);
      if (!d.v) {
        IRBuilder<> end(from->getTerminator());
        d = {compute(d, end), nullptr};
        defs[from][cell] = d;
      }
      phi->addIncoming(d.v, from);
    }
  }
  // Most registers are the same on all ways into a block.
  std::vector<PHINode*> todo;
  std::unordered_set<PHINode*> gone;
  for (auto& [phi, cell] : open) todo.push_back(phi);
  while (!todo.empty()) {
    PHINode* phi = todo.back();
    todo.pop_back();
    if (gone.count(phi)) continue;
    Value* same = nullptr;
    bool differ = false;
    for (Value* v : phi->incoming_values()) if (v != phi) { differ |= same && v != same; same = v; }
    if (differ) continue;
    for (User* u : phi->users()) if (auto* other = dyn_cast<PHINode>(u); other && other != phi) todo.push_back(other);
    phi->replaceAllUsesWith(same ? same : UndefValue::get(phi->getType()));
    gone.insert(phi);
  }
  for (PHINode* phi : gone) phi->eraseFromParent();
}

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

Value* Lifter::flagsWord() {
  Value* w = b.getInt32(0);
  for (auto [fl, bit] : {std::pair{cf, FLAG_CF}, {pf, FLAG_PF}, {af, FLAG_AF}, {zf, FLAG_ZF}, {sf, FLAG_SF}, {of, FLAG_OF}})
    w = b.CreateOr(w, b.CreateSelect(getFlag(fl), b.getInt32(bit), b.getInt32(0)));
  return w;
}

void Lifter::storeFlagsWord() { b.CreateStore(flagsWord(), field(offsetof(GuestState, flags))); }

void Lifter::setFlags(Value* w, int which) {
  for (auto [fl, bit] : {std::pair{cf, FLAG_CF}, {pf, FLAG_PF}, {af, FLAG_AF}, {zf, FLAG_ZF}, {sf, FLAG_SF}, {of, FLAG_OF}})
    if (which & bit) setFlag(fl, b.CreateIsNotNull(b.CreateAnd(w, bit)));
}

void Lifter::spill(RegSet which) {
  for (int i = 0; i < 16; i++) {
    if (usesGpr[i] && which & gprBit(i)) b.CreateStore(gprRead(i), field(offsetof(GuestState, gpr) + 8 * i));
    if (usesXmm[i] && which & xmmBit(i)) b.CreateAlignedStore(xmmRead(i), field(offsetof(GuestState, xmm) + 16 * i), Align(16));
  }
  if (opt.keepFlags) storeFlagsWord();
}

void Lifter::reload(RegSet which) {
  for (int i = 0; i < 16; i++) {
    if (usesGpr[i] && which & gprBit(i)) gprWrite(i, b.CreateLoad(iN(64), field(offsetof(GuestState, gpr) + 8 * i)));
    if (usesXmm[i] && which & xmmBit(i)) xmmWrite(i, b.CreateAlignedLoad(vecTy(iN(64)), field(offsetof(GuestState, xmm) + 16 * i), Align(16)));
  }
  if (opt.keepFlags) setFlags(loadFlagsWord(), ~0);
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

Value* Lifter::address(const Operand& o, bool withSegment) {
  auto& mem = o.mem;
  int64_t disp = mem.disp.value;
  if (in->d.address_width != 64) {  // counts in 32 bits and wraps around
    Type* i32 = iN(32);
    Value* a = b.getInt32(uint32_t(disp));
    if (mem.base == ZYDIS_REGISTER_EIP || (mem.segment == ZYDIS_REGISTER_FS || mem.segment == ZYDIS_REGISTER_GS)) unsupported();
    if (mem.base != ZYDIS_REGISTER_NONE) a = b.CreateAdd(a, readReg(mem.base));
    if (mem.index != ZYDIS_REGISTER_NONE) a = b.CreateAdd(a, b.CreateMul(readReg(mem.index), ConstantInt::get(i32, mem.scale)));
    return b.CreateZExt(a, iN(64));
  }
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

MemClass Lifter::classOf(const Operand& o) {
  if (o.mem.segment == ZYDIS_REGISTER_FS) return MemClass::Stack;  // thread-local
  if (f.privateStack.count(in->addr)) return MemClass::Stack;
  if (o.mem.base == ZYDIS_REGISTER_RIP && img.isReadOnly(in->next() + o.mem.disp.value)) return MemClass::Const;
  return MemClass::Heap;
}

// x86 ordering, see docs/architecture.md 6.2. Scalars become LDAPR/STLR,
// vectors a plain access with the weakest sufficient barrier. So do scalars that
// use misaligned addresses, where LDAPR and STLR would fault: the profile has seen
// them, or the offset is no multiple of the size. Compilers write such an offset
// when they set several small fields at once, and the object itself is aligned.
bool Lifter::misaligned(char kind, int bytes) {
  bool yes = false;
  for (unsigned i = 0; i < in->d.operand_count_visible; i++) {
    auto& o = in->op[i];
    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
    uint64_t at = o.mem.disp.value + (o.mem.base == ZYDIS_REGISTER_RIP ? in->next() : 0);
    yes |= at % bytes != 0;
  }
  yes = yes || opt.misaligned.count(in->addr - img.base()) || opt.misalignedKinds.count({f.entry, kind + std::to_string(bytes)});
  st.misaligned += yes;
  return yes;
}

Value* Lifter::load(Value* addr, Type* t, MemClass cl) {
  int bits = t->getPrimitiveSizeInBits();
  Value* p = b.CreateIntToPtr(addr, b.getPtrTy());
  if (!opt.tso || cl != MemClass::Heap) return b.CreateAlignedLoad(t, p, Align(1));
  if (bits <= 64 && !misaligned('l', bits / 8)) {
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
  if (bits <= 64 && !misaligned('s', bits / 8)) {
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

Value* Lifter::read(const Operand& o) {
  switch (o.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: return readReg(o.reg.value);
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: return immediate(o, op(0).size);
    case ZYDIS_OPERAND_TYPE_MEMORY: return load(address(o), iN(o.size), classOf(o));
    default: unsupported();
  }
}

void Lifter::write(const Operand& o, Value* v) {
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) writeReg(o.reg.value, v);
  else store(address(o), v, classOf(o));
}

Value* Lifter::readVec(const Operand& o, Type* elem) {
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
    int x = xmmOf(o.reg.value);
    if (x < 0) unsupported();
    return b.CreateBitCast(xmmRead(x), vecTy(elem));
  }
  if (o.size != 128) unsupported();
  return b.CreateBitCast(load(address(o), vecTy(iN(64)), classOf(o)), vecTy(elem));
}

void Lifter::writeVec(const Operand& o, Value* v) {
  v = b.CreateBitCast(v, vecTy(iN(64)));
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
    int x = xmmOf(o.reg.value);
    if (x < 0) unsupported();
    xmmWrite(x, v);
  } else {
    store(address(o), v, classOf(o));
  }
}

Value* Lifter::readScalar(const Operand& o, Type* t) {
  if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) return b.CreateExtractElement(readVec(o, t), uint64_t(0));
  if (o.size != t->getPrimitiveSizeInBits()) unsupported();
  return b.CreateBitCast(load(address(o), iN(o.size), classOf(o)), t);
}

void Lifter::writeLow(const Operand& o, Value* s) {
  writeVec(o, b.CreateInsertElement(readVec(o, s->getType()), s, uint64_t(0)));
}

// ===== flags =====

void Lifter::setSZP(Value* r) {
  setFlag(zf, {Later::Zero, nullptr, nullptr, r});
  setFlag(sf, {Later::Negative, nullptr, nullptr, r});
  setFlag(pf, {Later::Parity, nullptr, nullptr, r});
}

void Lifter::flagsLogic(Value* r) {
  setSZP(r);
  setFlag(cf, b.getFalse());
  setFlag(of, b.getFalse());
  setFlag(af, b.getFalse());
}

Value* Lifter::add(Value* a, Value* x, Value* carry) {
  Value *r = b.CreateAdd(a, x), *co = nullptr;
  if (carry) {
    Value* r2 = b.CreateAdd(r, b.CreateZExt(carry, r->getType()));
    co = b.CreateOr(b.CreateICmpULT(r, a), b.CreateICmpULT(r2, r));
    r = r2;
  }
  setSZP(r);
  setAF(a, x, r);
  if (co) setFlag(cf, co); else setFlag(cf, {Later::Below, r, a});
  setFlag(of, {Later::AddOverflow, a, x, r});
  return r;
}

Value* Lifter::sub(Value* a, Value* x, Value* borrow) {
  Value *r = b.CreateSub(a, x), *co = nullptr;
  if (borrow) {
    Value* r2 = b.CreateSub(r, b.CreateZExt(borrow, r->getType()));
    co = b.CreateOr(b.CreateICmpULT(a, x), b.CreateICmpULT(r, r2));
    r = r2;
  }
  setSZP(r);
  if (!borrow) setFlag(zf, {Later::Equal, a, x});
  setAF(a, x, r);
  if (co) setFlag(cf, co); else setFlag(cf, {Later::Below, a, x});
  setFlag(of, {Later::SubOverflow, a, x, r});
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
  if (!own) spill();
  auto* ci = b.CreateCall(external("monarch_trap", {b.getPtrTy(), iN(64), iN(32)}), {state, imageAddress(in ? in->addr : f.entry), b.getInt32(kind)});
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

Value* Lifter::missing(Type* t) {
  if (!opt.junk) return UndefValue::get(t);
  return t->isVectorTy() ? (Value*)ConstantInt::get(t, 0xbad0bad1bad2bad3) : b.getInt64(0xdead10ccdead10cc);
}

void Lifter::forget(RegSet which) {
  for (int i = 0; i < 16; i++) {
    if (usesGpr[i] && i != G_RSP && which & gprBit(i)) gprWrite(i, missing(iN(64)));
    if (usesXmm[i] && which & xmmBit(i)) xmmWrite(i, missing(vecTy(iN(64))));
  }
}

constexpr int kKept[6] = {G_RBX, G_RBP, 12, 13, 14, 15};  // see leftByException()

FunctionCallee Lifter::body(uint64_t a, const Contract& k) {
  auto callee = m.getOrInsertFunction(bodyName(a), bodyType(k));
  auto* g = cast<llvm::Function>(callee.getCallee());
  if (g->isDeclaration()) {
    g->setVisibility(GlobalValue::HiddenVisibility);
    g->addParamAttr(0, Attribute::SwiftSelf);  // keeps GuestState in x20
  }
  return callee;
}

// Calls a function whose contract is known: only the registers it needs go in,
// only the registers somebody looks at come back.
void Lifter::callBody(FunctionCallee to, const Contract& k) {
  SmallVector<Value*, 16> args{state};
  for (int r : kOrder) if (k.in & gprBit(r)) args.push_back(gprRead(r));
  for (int r = 0; r < 16; r++) if (k.in & xmmBit(r)) args.push_back(xmmRead(r));
  if (opt.keepFlags) storeFlagsWord();
  auto* ci = callOut(to, args);
  ci->addParamAttr(0, Attribute::SwiftSelf);
  forget(k.writes & ~k.out);
  unsigned n = 0, total = popcount(k.out & ~gprBit(G_RSP));
  auto next = [&]() -> Value* { return total == 1 ? (Value*)ci : b.CreateExtractValue(ci, n++); };
  for (int r : kReturnOrder) if (r != G_RSP && k.out & gprBit(r)) gprWrite(r, next());
  for (int r = 0; r < 16; r++) if (k.out & xmmBit(r)) xmmWrite(r, next());
  if (opt.keepFlags) reload(0);
  cmp = {};
}

// A function of another file whose contract was known when this file was built.
// It may be another version or replaced by a third file, so the call compares
// the target with the one the runtime has approved for this slot.
void Lifter::callExpected(Value* target, const Contract& k, Value* back, uint64_t slot) {
  auto* i64 = iN(64);
  auto* type = StructType::get(c, {i64, b.getPtrTy()});  // MonarchBinding
  char name[40];
  snprintf(name, sizeof name, "monarch_binding_%llx", (unsigned long long)slot);
  auto* cell = m.getNamedGlobal(name);
  if (!cell) {
    auto* none = m.getNamedGlobal("monarch_unbound");
    if (!none) {
      none = new GlobalVariable(m, type, true, GlobalValue::LinkOnceODRLinkage, ConstantStruct::get(type, {ConstantInt::get(i64, ~0ull), ConstantPointerNull::get(b.getPtrTy())}), "monarch_unbound");
      none->setVisibility(GlobalValue::HiddenVisibility);
    }
    cell = new GlobalVariable(m, b.getPtrTy(), false, GlobalValue::LinkOnceODRLinkage, none, name);
    cell->setVisibility(GlobalValue::HiddenVisibility);
  }
  auto *fast = BasicBlock::Create(c, "expected", fn), *slow = BasicBlock::Create(c, "", fn), *join = BasicBlock::Create(c, "", fn);
  auto* binding = b.CreateAlignedLoad(b.getPtrTy(), cell, Align(8));
  binding->setAtomic(AtomicOrdering::Monotonic);  // the runtime replaces it at any time, the binding itself never changes
  auto* approved = b.CreateLoad(i64, binding);
  b.CreateCondBr(b.CreateICmpEQ(approved, target), fast, slow, MDBuilder(c).createLikelyBranchWeights());
  b.SetInsertPoint(fast);
  auto* code = b.CreateLoad(b.getPtrTy(), b.CreateStructGEP(type, binding, 1));
  callBody({bodyType(k), code}, k);
  b.CreateBr(join);
  b.SetInsertPoint(slow);
  if (back) store(gprRead(G_RSP), back, MemClass::Stack);
  spill(kArgumentRegs | gprBit(G_RSP));
  callOut(external("monarch_import", {b.getPtrTy(), i64, b.getPtrTy(), i64}), {state, target, cell, b.getInt64(k.in | uint64_t(k.out) << 32)});
  forget(~(kReturnRegs | kCalleeSaved));
  reload(kReturnRegs);
  b.CreateBr(join);
  b.SetInsertPoint(join);
  cmp = {};
}

// The callee is only known at run time (or could not be analysed), so the
// System V convention applies and registers travel through GuestState.
// rsp must already point at the return address slot.
void Lifter::callUnknown(Value* target, std::optional<uint64_t> address, Value* back, uint64_t slot) {
  if (auto k = all.slots.find(slot); slot && k != all.slots.end()) return callExpected(target, k->second, back, slot);
  if (back) store(gprRead(G_RSP), back, MemClass::Stack);
  spill(opt.keepFlags ? kAllRegs : kArgumentRegs | gprBit(G_RSP));
  if (address) callOut(external(functionName(*address).c_str(), {b.getPtrTy()}), {state});
  else callOut(external("monarch_dispatch", {b.getPtrTy(), iN(64)}), {state, target});
  if (!opt.keepFlags) forget(~(kReturnRegs | kCalleeSaved));
  reload((opt.keepFlags ? kAllRegs : kReturnRegs) & ~gprBit(G_RSP));
  cmp = {};
}

void Lifter::leave() {
  if (opt.keepFlags) storeFlagsWord();
  if (direct) {
    spill(own->out & ~gprBit(G_RSP));
    leaveEntry(entryStack);
    return;
  }
  SmallVector<Value*, 16> v;
  for (int r : kReturnOrder) if (r != G_RSP && own->out & gprBit(r)) v.push_back(gprRead(r));
  for (int r = 0; r < 16; r++) if (own->out & xmmBit(r)) v.push_back(xmmRead(r));
  if (v.empty()) b.CreateRetVoid();
  else if (v.size() == 1) b.CreateRet(v[0]);
  else b.CreateAggregateRet(v.data(), v.size());
}

// Any call that may end in an exception. When the function handles exceptions
// here, LLVM keeps the values its handler needs, like for ordinary C++.
CallBase* Lifter::callOut(FunctionCallee to, ArrayRef<Value*> args) {
  auto pad = in && in->d.meta.category == ZYDIS_CATEGORY_CALL ? f.pads.find(in->addr) : f.pads.end();
  auto* unwind = pad != f.pads.end() ? landing(pad->second) : leftByException();
  if (!unwind) return b.CreateCall(to, args);
  auto* next = BasicBlock::Create(c, "", fn);
  auto* call = b.CreateInvoke(to, next, unwind, args);
  b.SetInsertPoint(next);
  return call;
}

// The way from a call into the x86 landing pad. The type list of the ARM table
// holds a MonarchCallSite: with it the runtime asks the personality routine of
// the program about the x86 call, see runtime/unwind.cpp.
BasicBlock* Lifter::landing(uint64_t pad) {
  uint64_t call = in->next();
  const Range* part = img.unwindRange(call - 1);
  // The personality routine finds nothing for such a call, whichever it is, and ends the program.
  BasicBlock** closed = pad ? nullptr : &closedPads[part->start];
  if (closed && *closed) return *closed;
  const Handlers& h = *img.handlers(part->start);
  auto* module = moduleSymbol(m);
  auto rel = [&](uint64_t a) { return b.getInt32(uint32_t(a - img.base())); };
  auto* i32 = b.getInt32Ty();
  auto* t = StructType::get(c, {i32, i32, i32, i32, i32});
  auto* site = new GlobalVariable(m, t, true, GlobalValue::InternalLinkage, nullptr, "site");
  site->setInitializer(ConstantStruct::get(t, {
      distance(module, site), rel(call), rel(part->start), rel(h.table), ConstantInt::get(i32, uint32_t(h.personality - img.base()) | uint32_t(h.personalityInSlot) << 31)}));
  site->setAlignment(Align(4));
  if (!fn->hasPersonalityFn()) fn->setPersonalityFn(cast<Constant>(m.getOrInsertFunction("monarch_personality", FunctionType::get(i32, true)).getCallee()));

  IRBuilderBase::InsertPointGuard guard(b);
  auto* bb = BasicBlock::Create(c, "unwind", fn);
  if (closed) *closed = bb;
  b.SetInsertPoint(bb);
  auto* lp = b.CreateLandingPad(StructType::get(c, {b.getPtrTy(), i32}), 1);
  lp->addClause(site);
  auto to = pad ? blocks.find(pad) : blocks.end();
  if (to == blocks.end()) { trap(TRAP_UNREACHABLE); return bb; }  // the personality routine ends the program first
  // Here the unwinder has restored the callee-saved registers; the others are lost.
  gprWrite(G_RSP, resumeStack);
  forget(~kCalleeSaved);
  gprWrite(G_RAX, b.CreatePtrToInt(b.CreateExtractValue(lp, 0), iN(64)));
  gprWrite(G_RDX, b.CreateZExt(b.CreateExtractValue(lp, 1), iN(64)));
  b.CreateBr(to->second);
  return bb;
}

// A function with a contract that preserves rbx, rbp and r12-r15 leaves them
// alone in GuestState: a caller without a contract still has its own values there.
// A function without a contract does write them, and puts them back when it
// returns. An exception passes it by, so here it puts them back on the way.
BasicBlock* Lifter::leftByException() {
  if (own) return nullptr;
  if (left) return left;
  IRBuilderBase::InsertPointGuard guard(b);
  b.SetInsertPoint(&fn->getEntryBlock(), fn->getEntryBlock().begin());
  SmallVector<std::pair<int, Value*>, 6> found;
  for (int r : kKept) if (usesGpr[r]) found.push_back({r, b.CreateLoad(iN(64), field(offsetof(GuestState, gpr) + 8 * r))});
  if (found.empty()) return nullptr;
  if (!fn->hasPersonalityFn()) fn->setPersonalityFn(cast<Constant>(m.getOrInsertFunction("monarch_personality", FunctionType::get(b.getInt32Ty(), true)).getCallee()));
  left = BasicBlock::Create(c, "left", fn);
  b.SetInsertPoint(left);
  auto* lp = b.CreateLandingPad(StructType::get(c, {b.getPtrTy(), b.getInt32Ty()}), 0);
  lp->setCleanup(true);
  for (auto& [r, v] : found) b.CreateStore(v, field(offsetof(GuestState, gpr) + 8 * r));
  b.CreateCall(external("monarch_unwind_on", {b.getPtrTy()}), {b.CreateExtractValue(lp, 0)})->setDoesNotReturn();
  b.CreateUnreachable();
  return left;
}

// setjmp: the ARM stack position goes into this frame, the guest registers into
// the x86 buffer. After longjmp everything is taken from GuestState, so nothing
// depends on what LLVM kept in registers in between. What the callers have in
// GuestState (see above) waits in the frame.
void Lifter::callSetjmp(SaveMask mask) {
  IRBuilder<> top(&fn->getEntryBlock(), fn->getEntryBlock().begin());
  auto* place = top.CreateAlloca(ArrayType::get(iN(64), MONARCH_PLACE_WORDS));
  place->setAlignment(Align(16));
  auto callers = [&](bool keep) {
    if (!own) return;
    int n = MONARCH_PLACE_CALLERS;
    for (int r : kKept) {
      Value *there = field(offsetof(GuestState, gpr) + 8 * r), *here = b.CreateConstInBoundsGEP1_64(iN(64), place, n++);
      b.CreateStore(b.CreateLoad(iN(64), keep ? there : here), keep ? here : there);
    }
  };
  Value* wanted = mask == SaveMask::Argument ? b.CreateTrunc(gprRead(G_RSI), iN(32)) : b.getInt32(mask == SaveMask::Yes);
  Value* env = gprRead(G_RDI);
  callers(true);
  spill(kCalleeSaved | gprBit(G_RSP));
  b.CreateCall(external("monarch_setjmp_save", {b.getPtrTy(), iN(64), iN(32), b.getPtrTy()}), {state, env, wanted, place});
  auto enter = external("monarch_setjmp_enter", {b.getPtrTy()}, iN(32));
  cast<llvm::Function>(enter.getCallee())->addFnAttr(Attribute::ReturnsTwice);
  auto* again = b.CreateCall(enter, {place});
  again->addFnAttr(Attribute::ReturnsTwice);
  auto *first = BasicBlock::Create(c, "", fn), *second = BasicBlock::Create(c, "", fn), *next = BasicBlock::Create(c, "", fn);
  b.CreateCondBr(b.CreateIsNull(again), first, second);
  b.SetInsertPoint(first);
  forget(~kCalleeSaved);
  gprWrite(G_RAX, b.getInt64(0));
  b.CreateBr(next);
  b.SetInsertPoint(second);
  forget(~kCalleeSaved);
  reload(kCalleeSaved | gprBit(G_RSP) | gprBit(G_RAX));
  b.CreateBr(next);
  b.SetInsertPoint(next);
  callers(false);
  cmp = {};
}

void Lifter::systemCall() {
  Value* r;
  if (in->startsThread) {  // the runtime copies all registers for the new thread
    SmallVector<std::pair<Value*, Value*>, 6> callers;
    if (own) for (int g : kKept) {
      Value* there = field(offsetof(GuestState, gpr) + 8 * g);
      callers.push_back({b.CreateLoad(iN(64), there), there});
    }
    spill(0xffff);
    r = b.CreateCall(external("monarch_clone", {b.getPtrTy(), iN(64)}, iN(64)), {state, imageAddress(in->next())});
    for (auto& [v, there] : callers) b.CreateStore(v, there);
  } else {
    SmallVector<Value*, 8> args{state};
    for (int g : {int(G_RAX), int(G_RDI), int(G_RSI), int(G_RDX), 10, 8, 9}) args.push_back(gprRead(g));
    SmallVector<Type*, 8> types(8, iN(64));
    types[0] = b.getPtrTy();
    r = b.CreateCall(external("monarch_syscall", types, iN(64)), args);
  }
  gprWrite(G_RAX, r);
  forget(gprBit(G_RCX) | gprBit(11));
}

void Lifter::call(const Insn& i) {
  if (auto mask = all.specials.setjmpCall(i)) return callSetjmp(*mask);
  resumeStack = gprRead(G_RSP);
  Value* target = i.target() ? nullptr : read(op(0));
  Value* back = imageAddress(i.next());
  const Contract* k = i.target() ? all.proven(*i.target()) : nullptr;
  if (own || k) {
    Value* sp = gprRead(G_RSP);
    gprWrite(G_RSP, b.CreateSub(sp, b.getInt64(8)));
    if (k && k->importSlot) callUnknown(b.CreateAlignedLoad(iN(64), b.CreateIntToPtr(imageAddress(k->importSlot), b.getPtrTy()), Align(8)), {}, back, k->importSlot);
    else if (k) {
      if (k->usesReturnAddress || opt.keepFlags) store(gprRead(G_RSP), back, MemClass::Stack);
      callBody(body(*i.target(), *k), *k);
    } else callUnknown(target, i.target(), back, i.slot());
    gprWrite(G_RSP, sp);
    return;
  }
  push(back, MemClass::Stack);  // only this thread reads return addresses
  spill();
  if (auto t = i.target()) callOut(external(functionName(*t).c_str(), {b.getPtrTy()}), {state});
  else callOut(external("monarch_dispatch", {b.getPtrTy(), iN(64)}), {state, target});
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
  const Contract* k = all.proven(target);
  if (own) {
    if (k) callBody(body(target, *k), *k); else callUnknown(nullptr, target, nullptr);
    leave();
    return;
  }
  spill();
  if (k && !k->addressTaken) {
    // This function stayed in GuestState form, the target has no such entry.
    callBody(body(target, *k), *k);
    spill();
    leaveEntry(gprRead(G_RSP));
    return;
  }
  auto* ci = b.CreateCall(external(functionName(target).c_str(), {b.getPtrTy()}), {state});
  ci->setTailCallKind(CallInst::TCK_MustTail);
  b.CreateRetVoid();
}

void Lifter::leaveIndirect(Value* target) {
  if (own) {
    auto& o = in->op[0];
    if (f.openJumps.count(in->addr)) return leaveIntoUnknown(target);
    // This may be a switch that nobody recognised, and then registers without a place in the convention still matter.
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER || o.mem.index != ZYDIS_REGISTER_NONE) spill(gprBit(11) | kVectorRegs);
    callUnknown(target, {}, nullptr, in->slot());
    leave();
    return;
  }
  spill();
  b.CreateCall(external("monarch_dispatch", {b.getPtrTy(), iN(64)}), {state, target})->setTailCall();
  b.CreateRetVoid();
}

// The way on from a switch whose list was not complete. The code there belongs to this function: it needs all
// registers and the stack, and ends with the `ret` of this function. It takes the registers off the stack that
// this function was to save, but saves without a use were left out. A caller without a contract may still have
// its own values of them in GuestState, so these come back afterwards.
void Lifter::leaveIntoUnknown(Value* target) {
  SmallVector<std::pair<Value*, Value*>, 6> kept;
  for (int r : kKept) {
    Value* at = field(offsetof(GuestState, gpr) + 8 * r);
    kept.push_back({at, b.CreateLoad(iN(64), at)});
  }
  spill();
  callOut(external("monarch_dispatch", {b.getPtrTy(), iN(64)}), {state, target});
  forget(kAllRegs);
  reload((kReturnRegs | own->out) & ~gprBit(G_RSP));
  for (auto& [at, value] : kept) b.CreateStore(value, at);
  leave();
}

// Back to a caller that knows nothing: it finds the registers in GuestState,
// and the return address leaves the guest stack.
void Lifter::leaveEntry(Value* sp) {
  b.CreateStore(b.CreateAlignedLoad(iN(64), b.CreateIntToPtr(sp, b.getPtrTy()), Align(1)), field(offsetof(GuestState, rip)));
  b.CreateStore(b.CreateAdd(sp, b.getInt64(8)), field(offsetof(GuestState, gpr) + 8 * G_RSP));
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
    case M(PREFETCHNTA): case M(PREFETCHW): case M(EMMS): return true;
    case M(RDSSPD): case M(RDSSPQ): return true;  // without a shadow stack the register stays as it was
    case M(STD): backward = true; return true;
    case M(CLD): backward = false; return true;
    case M(MFENCE): b.CreateFence(AtomicOrdering::SequentiallyConsistent); return true;
    case M(LFENCE): b.CreateIntrinsic(Intrinsic::aarch64_dmb, {}, {b.getInt32(9)}); return true;
    case M(SFENCE): b.CreateIntrinsic(Intrinsic::aarch64_dmb, {}, {b.getInt32(10)}); return true;
    case M(MOV): {
      if (own && own->elided.count(in->addr)) return true;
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
      bool same = mn == M(SBB) && isReg(0) && isReg(1) && op(0).reg.value == op(1).reg.value;  // all bits = carry
      Value *a = same ? k(w, 0) : read(op(0)), *x = same ? k(w, 0) : read(op(1)), *cy = getFlag(cf);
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
    case M(CMPXCHG8B): case M(CMPXCHG16B): {  // the pairs dx:ax and cx:bx
      Type *half = iN(w / 2), *whole = iN(w);
      auto pair = [&](int high, int low) {
        auto part = [&](int r) { return b.CreateZExt(b.CreateTrunc(gprRead(r), half), whole); };
        return b.CreateOr(b.CreateShl(part(high), w / 2), part(low));
      };
      auto* x = b.CreateAtomicCmpXchg(b.CreateIntToPtr(address(op(0)), b.getPtrTy()), pair(G_RDX, G_RAX), pair(G_RCX, G_RBX), Align(w / 8), AtomicOrdering::SequentiallyConsistent, AtomicOrdering::SequentiallyConsistent);
      Value *old = b.CreateExtractValue(x, 0), *equal = b.CreateExtractValue(x, 1);
      gprWrite(G_RAX, b.CreateSelect(equal, gprRead(G_RAX), b.CreateZExtOrTrunc(b.CreateTrunc(old, half), iN(64))));
      gprWrite(G_RDX, b.CreateSelect(equal, gprRead(G_RDX), b.CreateZExtOrTrunc(b.CreateLShr(old, w / 2), iN(64))));
      setFlag(zf, equal);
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
      if (own && own->elided.count(in->addr)) { gprWrite(G_RSP, b.CreateSub(gprRead(G_RSP), b.getInt64(8))); return true; }
      Value* v = imm ? immediate(op(0), 64) : read(op(0));
      push(v, pushClass());
      return true;
    }
    case M(POP): {
      if (w != 64) unsupported();
      if (own && own->elided.count(in->addr)) { gprWrite(G_RSP, b.CreateAdd(gprRead(G_RSP), b.getInt64(8))); return true; }
      Value* v = pop(iN(64), pushClass());
      write(op(0), v);
      return true;
    }
    case M(LEAVE): {
      gprWrite(G_RSP, gprRead(G_RBP));
      if (own && own->elided.count(in->addr)) gprWrite(G_RSP, b.CreateAdd(gprRead(G_RSP), b.getInt64(8)));
      else gprWrite(G_RBP, pop(iN(64), pushClass()));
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
      Value* n = b.CreateAnd(read(op(1)), k(w, w - 1));
      Value* bit = b.CreateShl(k(w, 1), n);
      if (isMem(0) && (isReg(1) || lock)) {
        // A bit number in a register reaches beyond the operand.
        Value* p = address(op(0));
        if (isReg(1)) p = b.CreateAdd(p, b.CreateMul(b.CreateAShr(b.CreateSExt(read(op(1)), iN(64)), Log2_32(w)), b.getInt64(w / 8)));
        MemClass cl = classOf(op(0));
        Value* v;
        if (lock) {
          auto o = mn == M(BTS) ? AtomicRMWInst::Or : mn == M(BTR) ? AtomicRMWInst::And : AtomicRMWInst::Xor;
          v = b.CreateAtomicRMW(o, b.CreateIntToPtr(p, b.getPtrTy()), mn == M(BTR) ? b.CreateNot(bit) : bit, Align(w / 8), AtomicOrdering::SequentiallyConsistent);
        } else {
          v = load(p, t, cl);
          if (mn != M(BT)) store(p, mn == M(BTS) ? b.CreateOr(v, bit) : mn == M(BTR) ? b.CreateAnd(v, b.CreateNot(bit)) : b.CreateXor(v, bit), cl);
        }
        setFlag(cf, b.CreateIsNotNull(b.CreateAnd(v, bit)));
        return true;
      }
      Value* v = read(op(0));
      setFlag(cf, b.CreateIsNotNull(b.CreateAnd(v, bit)));
      if (mn == M(BTS)) write(op(0), b.CreateOr(v, bit));
      if (mn == M(BTR)) write(op(0), b.CreateAnd(v, b.CreateNot(bit)));
      if (mn == M(BTC)) write(op(0), b.CreateXor(v, bit));
      return true;
    }
    case M(SYSCALL): systemCall(); return true;
    case M(LAHF): writeReg(ZYDIS_REGISTER_AH, b.CreateTrunc(b.CreateOr(b.CreateAnd(flagsWord(), 0xff), 2), iN(8))); return true;
    case M(SAHF): setFlags(b.CreateZExt(readReg(ZYDIS_REGISTER_AH), iN(32)), 0xff); return true;
    case M(PUSHFQ): {
      auto* system = b.CreateZExt(b.CreateAlignedLoad(iN(16), field(offsetof(GuestState, system_flags)), Align(2)), iN(32));
      // Bit 1 is always set, and so is IF (bit 9) in a program.
      push(b.CreateZExt(b.CreateOr(b.CreateOr(flagsWord(), 0x202 | (backward ? FLAG_DF : 0)), b.CreateShl(system, 16)), iN(64)), pushClass());
      return true;
    }
    case M(POPFQ): {
      Value* w = b.CreateTrunc(pop(iN(64), pushClass()), iN(32));
      setFlags(w, ~0);
      b.CreateAlignedStore(b.CreateTrunc(b.CreateLShr(b.CreateAnd(w, FLAG_AC | FLAG_ID), 16), iN(16)), field(offsetof(GuestState, system_flags)), Align(2));
      backward = false;  // code that restores flags with the direction flag set is not supported
      return true;
    }
    case M(CLC): setFlag(cf, b.getFalse()); return true;
    case M(STC): setFlag(cf, b.getTrue()); return true;
    case M(CMC): setFlag(cf, b.CreateNot(getFlag(cf))); return true;
    case M(CPUID):
      spill(gprBit(G_RAX) | gprBit(G_RCX));
      b.CreateCall(external("monarch_cpuid", {b.getPtrTy()}), {state});
      reload(gprBit(G_RAX) | gprBit(G_RBX) | gprBit(G_RCX) | gprBit(G_RDX));
      return true;
    case M(RDTSC): {
      Value* t = b.CreateCall(external("monarch_time", {}, iN(64)), {});
      gprWrite(G_RAX, b.CreateAnd(t, 0xffffffffu));
      gprWrite(G_RDX, b.CreateLShr(t, 32));
      return true;
    }
    case M(STMXCSR): write(op(0), b.CreateXor(b.CreateLoad(iN(32), field(offsetof(GuestState, mxcsr))), uint64_t(MXCSR_RESET))); return true;
    case M(LDMXCSR): b.CreateCall(external("monarch_set_mxcsr", {b.getPtrTy(), iN(32)}), {state, read(op(0))}); return true;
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
  Value *v = read(op(0)), *none = zero(n), *r;
  Def out, ov;
  auto bitAt = [&](Value* x, Value* i) { return later({Later::Bit, x, b.CreateAnd(i, 63)}); };
  auto top = [&](Value* x) { return later({Later::Negative, nullptr, nullptr, x}); };
  auto differ = [&](Def a, Def x) { return later({Later::Differ, nullptr, nullptr, nullptr, a, x}); };
  const Def no = {b.getFalse(), nullptr};
  Value* before = b.CreateSub(n, b.getInt64(1));
  if (mn == M(SHL)) {
    Value* x = b.CreateZExt(v, iN(64));
    r = b.CreateTrunc(b.CreateShl(x, n), iN(w));
    out = later({Later::Choice, b.CreateICmpULE(n, b.getInt64(w)), nullptr, nullptr, bitAt(x, b.CreateSub(b.getInt64(w), n)), no});
    ov = differ(top(r), out);
  } else if (mn == M(SHR) || mn == M(SAR)) {
    bool s = mn == M(SAR);
    Value* x = s ? b.CreateSExt(v, iN(64)) : b.CreateZExt(v, iN(64));
    r = b.CreateTrunc(s ? b.CreateAShr(x, n) : b.CreateLShr(x, n), iN(w));
    out = bitAt(x, before);
    ov = s ? no : top(v);
  } else if (dbl) {
    Value *o = read(op(1)), *nn = b.CreateTrunc(n, iN(w));
    bool left = mn == M(SHLD);
    r = left ? b.CreateIntrinsic(iN(w), Intrinsic::fshl, {v, o, nn}) : b.CreateIntrinsic(iN(w), Intrinsic::fshr, {o, v, nn});
    out = bitAt(b.CreateZExt(v, iN(64)), left ? b.CreateSub(b.getInt64(w), n) : before);
    ov = differ(top(r), top(v));
  } else {
    bool left = mn == M(ROL);
    Value* nn = b.CreateTrunc(n, iN(w));
    r = b.CreateIntrinsic(iN(w), left ? Intrinsic::fshl : Intrinsic::fshr, {v, v, nn});
    out = left ? later({Later::Bit, r, k(w, 0)}) : top(r);
    ov = differ(top(r), left ? out : later({Later::Bit, r, k(w, w - 2)}));
  }
  write(op(0), r);
  auto change = [&] {
    if (mn != M(ROL) && mn != M(ROR)) { setSZP(r); setFlag(af, b.getFalse()); }
    setFlag(cf, out);
    setFlag(of, ov);
  };
  // A shift by zero leaves every flag alone.
  if (auto* known = dyn_cast<ConstantInt>(none)) {
    if (known->isZero()) change();
    return true;
  }
  Defs& now = *here();
  std::array<Def, 6> old;
  for (int i = 0; i < 6; i++) old[i] = now[cf + i] ? now[cf + i] : find(cf + i, b.GetInsertBlock());
  change();
  for (int i = 0; i < 6; i++) setFlag(cf + i, Later{Later::Choice, none, nullptr, nullptr, old[i], now[cf + i] ? now[cf + i] : old[i]});
  return true;
}

// cmps compares [rsi] with [rdi], scas compares rax with [rdi]. The runtime finds
// where the loop stops; the last comparison is repeated here for the flags.
bool Lifter::compareStrings(int bytes, bool cmps) {
  if (backward) unsupported();
  Type *i64 = iN(64), *i32 = iN(32), *t = iN(8 * bytes);
  auto attributes = in->d.attributes;
  bool untilDifferent = attributes & ZYDIS_ATTRIB_HAS_REPE, untilEqual = attributes & ZYDIS_ATTRIB_HAS_REPNE;
  Value *di = gprRead(G_RDI), *left = cmps ? gprRead(G_RSI) : gprRead(G_RAX), *n = b.getInt64(1);
  if (untilDifferent || untilEqual) {
    Value* count = gprRead(G_RCX);
    n = b.CreateCall(external(cmps ? "monarch_rep_cmps" : "monarch_rep_scas", {i64, i64, i64, i32, i32}, i64),
                     {di, left, count, b.getInt32(bytes), b.getInt32(untilEqual)});
    gprWrite(G_RCX, b.CreateSub(count, n));
  }
  Value* moved = b.CreateMul(n, b.getInt64(bytes));
  gprWrite(G_RDI, b.CreateAdd(di, moved));
  if (cmps) gprWrite(G_RSI, b.CreateAdd(left, moved));
  auto *some = BasicBlock::Create(c, "", fn), *next = BasicBlock::Create(c, "", fn);
  b.CreateCondBr(b.CreateIsNull(n), next, some);  // no iteration leaves the flags alone
  b.SetInsertPoint(some);
  Value* last = b.CreateSub(moved, b.getInt64(bytes));
  Value* a = cmps ? load(b.CreateAdd(left, last), t, MemClass::Heap) : b.CreateTrunc(left, t);
  sub(a, load(b.CreateAdd(di, last), t, MemClass::Heap), nullptr);
  b.CreateBr(next);
  b.SetInsertPoint(next);
  cmp = {};
  return true;
}

bool Lifter::strings() {
  if (in->d.meta.category != ZYDIS_CATEGORY_STRINGOP) return false;
  int bytes;
  bool movs = false;
  switch (in->d.mnemonic) {
    case M(CMPSB): return compareStrings(1, true); case M(CMPSW): return compareStrings(2, true);
    case M(CMPSD): return compareStrings(4, true); case M(CMPSQ): return compareStrings(8, true);
    case M(SCASB): return compareStrings(1, false); case M(SCASW): return compareStrings(2, false);
    case M(SCASD): return compareStrings(4, false); case M(SCASQ): return compareStrings(8, false);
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
  if (backward) { bytes = -bytes; len = b.CreateNeg(len); }
  b.CreateCall(external(movs ? "monarch_rep_movs" : "monarch_rep_stos", args), {di, src, n, b.getInt32(bytes)});
  gprWrite(G_RDI, b.CreateAdd(di, len));
  if (movs) gprWrite(G_RSI, b.CreateAdd(src, len));
  if (rep) gprWrite(G_RCX, b.getInt64(0));
  return true;
}

// ===== x87 =====

// Only the runtime knows the register stack: x87 code is rare, see runtime/x87.cpp.
bool Lifter::x87() {
  auto mn = in->d.mnemonic;
  Type *p = b.getPtrTy(), *i32 = iN(32), *i64 = iN(64);
  const Operand* mem = nullptr;
  int st[2] = {0, 0}, n = 0;  // visible stack registers
  for (int k = 0; k < in->d.operand_count; k++) {
    auto& o = op(k);
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) mem = &o;
    else if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.visibility != ZYDIS_OPERAND_VISIBILITY_HIDDEN && o.reg.value >= ZYDIS_REGISTER_ST0 && o.reg.value <= ZYDIS_REGISTER_ST7) st[n++] = o.reg.value - ZYDIS_REGISTER_ST0;
  }
  auto num = [&](int v) { return b.getInt32(v); };
  auto kind = [&]() -> Value* {
    bool real = mem->element_type != ZYDIS_ELEMENT_TYPE_INT;
    switch (mem->size) {
      case 16: return num(X87_I16);
      case 32: return num(real ? X87_F32 : X87_I32);
      case 64: return num(real ? X87_F64 : X87_I64);
      case 80: return num(X87_F80);
      default: unsupported();
    }
  };
  auto call = [&](const char* name, ArrayRef<Type*> types, ArrayRef<Value*> args) { return b.CreateCall(external(name, types), args); };
  auto arithmetic = [&](int code, bool pop) {
    if (mem) call("monarch_x87_arithmetic_memory", {p, i32, i64, i32}, {state, num(code), address(*mem), kind()});
    else call("monarch_x87_arithmetic", {p, i32, i32, i32, i32}, {state, num(code), num(st[0]), num(st[1]), num(pop)});
    return true;
  };
  auto reg = [&](int code, int i) { call("monarch_x87_register", {p, i32, i32}, {state, num(code), num(i)}); return true; };
  auto store = [&](int pops, int extra) {
    call("monarch_x87_store", {p, i64, i32, i32}, {state, address(*mem), b.CreateOr(kind(), extra), num(pops)});
    return true;
  };
  auto compare = [&](int pops) {
    if (mem) call("monarch_x87_compare_memory", {p, i64, i32, i32}, {state, address(*mem), kind(), num(pops)});
    else b.CreateCall(external("monarch_x87_compare", {p, i32, i32, i32}, i32), {state, num(n ? st[n - 1] : 1), num(pops), num(1)});
    return true;
  };
  auto compareFlags = [&](int pops) {
    for (int fl : {of, sf, af}) setFlag(fl, b.getFalse());
    Value* f = b.CreateZExt(b.CreateCall(external("monarch_x87_compare", {p, i32, i32, i32}, i32), {state, num(st[1]), num(pops), num(0)}), i64);
    for (auto [fl, bit] : {std::pair{cf, FLAG_CF}, {pf, FLAG_PF}, {zf, FLAG_ZF}}) setFlag(fl, b.CreateIsNotNull(b.CreateAnd(f, bit)));
    return true;
  };
  auto moveIf = [&](int cc) {
    auto *then = BasicBlock::Create(c, "", fn), *next = BasicBlock::Create(c, "", fn);
    b.CreateCondBr(condition(cc), then, next);
    b.SetInsertPoint(then);
    reg(X87_MOVE, st[1]);
    b.CreateBr(next);
    b.SetInsertPoint(next);
    return true;
  };
  switch (mn) {
    case M(FLD): if (!mem) return reg(X87_PUSH, st[0]); [[fallthrough]];
    case M(FILD): call("monarch_x87_load", {p, i64, i32}, {state, address(*mem), kind()}); return true;
    case M(FST): return mem ? store(0, 0) : reg(X87_COPY, st[0]);
    case M(FSTP): return mem ? store(1, 0) : reg(X87_COPY_POP, st[0]);
    case M(FIST): return store(0, 0);
    case M(FISTP): return store(1, 0);
    case M(FISTTP): return store(1, X87_TRUNCATE);
    case M(FADD): case M(FIADD): return arithmetic(X87_ADD, false); case M(FADDP): return arithmetic(X87_ADD, true);
    case M(FSUB): case M(FISUB): return arithmetic(X87_SUB, false); case M(FSUBP): return arithmetic(X87_SUB, true);
    case M(FSUBR): case M(FISUBR): return arithmetic(X87_SUBR, false); case M(FSUBRP): return arithmetic(X87_SUBR, true);
    case M(FMUL): case M(FIMUL): return arithmetic(X87_MUL, false); case M(FMULP): return arithmetic(X87_MUL, true);
    case M(FDIV): case M(FIDIV): return arithmetic(X87_DIV, false); case M(FDIVP): return arithmetic(X87_DIV, true);
    case M(FDIVR): case M(FIDIVR): return arithmetic(X87_DIVR, false); case M(FDIVRP): return arithmetic(X87_DIVR, true);
    case M(FCOM): case M(FUCOM): case M(FICOM): return compare(0);
    case M(FCOMP): case M(FUCOMP): case M(FICOMP): return compare(1);
    case M(FCOMPP): case M(FUCOMPP): return compare(2);
    case M(FCOMI): case M(FUCOMI): return compareFlags(0);
    case M(FCOMIP): case M(FUCOMIP): return compareFlags(1);
    case M(FCMOVB): return moveIf(2); case M(FCMOVNB): return moveIf(3);
    case M(FCMOVE): return moveIf(4); case M(FCMOVNE): return moveIf(5);
    case M(FCMOVBE): return moveIf(6); case M(FCMOVNBE): return moveIf(7);
    case M(FCMOVU): return moveIf(10); case M(FCMOVNU): return moveIf(11);
    case M(FXCH): return reg(X87_EXCHANGE, st[0]);
    case M(FFREEP): return reg(X87_POP, 0);
    case M(FFREE): case M(FNCLEX): case M(FWAIT): case M(FNOP): return true;
    case M(FLD1): return reg(X87_ONE, 0);
    case M(FLDZ): return reg(X87_ZERO, 0);
    case M(FCHS): return reg(X87_NEGATE, 0);
    case M(FABS): return reg(X87_ABS, 0);
    case M(FSQRT): return reg(X87_SQRT, 0);
    case M(FRNDINT): return reg(X87_ROUND, 0);
    case M(FPREM): return reg(X87_REMAINDER, 0);
    case M(FXAM): return reg(X87_EXAMINE, 0);
    case M(FTST): return reg(X87_TEST, 0);
    case M(FPREM1): return reg(X87_REMAINDER_NEAREST, 0);
    case M(FLDPI): return reg(X87_PI, 0);
    case M(FLDL2T): return reg(X87_LOG2_10, 0);
    case M(FLDL2E): return reg(X87_LOG2_E, 0);
    case M(FLDLG2): return reg(X87_LOG10_2, 0);
    case M(FLDLN2): return reg(X87_LN_2, 0);
    case M(FSCALE): return reg(X87_SCALE, 1);
    case M(FXTRACT): return reg(X87_EXTRACT, 0);
    case M(FYL2X): return reg(X87_Y_LOG2_X, 1);
    case M(FYL2XP1): return reg(X87_Y_LOG2_X1, 1);
    case M(FPATAN): return reg(X87_ARCTANGENT, 1);
    case M(F2XM1): return reg(X87_EXP2_M1, 0);
    case M(FSIN): return reg(X87_SINE, 0);
    case M(FCOS): return reg(X87_COSINE, 0);
    case M(FSINCOS): return reg(X87_SINE_COSINE, 0);
    case M(FPTAN): return reg(X87_TANGENT, 0);
    case M(FNSTENV): case M(FLDENV):
      call("monarch_x87_environment", {p, i64, i32}, {state, address(*mem), num(mn == M(FLDENV))});
      return true;
    case M(FXSAVE): case M(FXSAVE64): case M(FXRSTOR): case M(FXRSTOR64): {
      bool restore = mn == M(FXRSTOR) || mn == M(FXRSTOR64);
      if (!restore) spill(kVectorRegs);
      call("monarch_x87_registers", {p, i64, i32}, {state, address(*mem), num(restore)});
      if (restore) reload(kVectorRegs);
      return true;
    }
    case M(FNINIT): return reg(X87_RESET, 0);
    case M(FNSTSW): case M(FNSTCW):
      write(op(0), b.CreateTrunc(b.CreateCall(external(mn == M(FNSTSW) ? "monarch_x87_status" : "monarch_x87_control", {p}, i32), {state}), iN(16)));
      return true;
    case M(FLDCW): call("monarch_x87_set_control", {p, i32}, {state, b.CreateZExt(read(op(0)), i32)}); return true;
    default: return false;
  }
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
  auto reciprocal = [&](Value* v) {
    if (mn == M(RSQRTSS) || mn == M(RSQRTPS)) v = b.CreateUnaryIntrinsic(Intrinsic::sqrt, v);
    return b.CreateFDiv(ConstantFP::get(v->getType(), 1.0), v);
  };
  switch (mn) {
    ARITH(ADD, fadd) ARITH(SUB, fsub) ARITH(MUL, fmul) ARITH(DIV, fdiv) ARITH(SQRT, sqrt)
    ARITH(MIN, minmax(CmpInst::FCMP_OLT)) ARITH(MAX, minmax(CmpInst::FCMP_OGT))
    case M(UCOMISS): case M(COMISS): case M(UCOMISD): case M(COMISD): {
      Type* t = mn == M(UCOMISS) || mn == M(COMISS) ? f32 : f64;
      Value *a = readScalar(op(0), t), *x = readScalar(op(1), t);
      setFlag(zf, {Later::FloatEqual, a, x}); setFlag(cf, {Later::FloatBelow, a, x}); setFlag(pf, {Later::Unordered, a, x});
      setFlag(of, b.getFalse()); setFlag(sf, b.getFalse()); setFlag(af, b.getFalse());
      return true;
    }
    // x86 only promises 12 bits here and processors differ; these are the exact values.
    case M(RCPSS): case M(RSQRTSS): writeLow(op(0), reciprocal(readScalar(op(1), f32))); return true;
    case M(RCPPS): case M(RSQRTPS): writeVec(op(0), reciprocal(readVec(op(1), f32))); return true;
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

// SSE3, SSSE3, SSE4.1 and the parts of SSE4.2 that compilers use on their own.
bool Lifter::sse4() {
  auto mn = in->d.mnemonic;
  Type *i8 = iN(8), *i16 = iN(16), *i32 = iN(32), *i64 = iN(64), *f32 = b.getFloatTy(), *f64 = b.getDoubleTy();
  auto count = [&](Type* e) { return int(128 / e->getScalarSizeInBits()); };
  auto splat = [&](Type* e, int64_t v) { return ConstantInt::getSigned(vecTy(e), v); };
  auto done = [&](Value* v) { writeVec(op(0), v); return true; };
  auto pick = [&](Type* e, Intrinsic::ID id) { binary(e, [&](Value* a, Value* x) { return b.CreateBinaryIntrinsic(id, a, x); }); return true; };
  auto duplicate = [&](Type* e, ArrayRef<int> lanes) { Value* v = readVec(op(1), e); return done(shuffle(v, v, lanes)); };
  // Immediate or sign-bit selection: lane i comes from the source where the mask is set.
  auto blend = [&](Type* e) {
    SmallVector<int, 16> lanes;
    int n = count(e), imm = int(op(2).imm.value.u);
    for (int i = 0; i < n; i++) lanes.push_back(imm >> i & 1 ? n + i : i);
    return done(shuffle(readVec(op(0), e), readVec(op(1), e), lanes));
  };
  auto blendBySign = [&](Type* e) {
    Value* mask = b.CreateICmpSLT(readVec(op(2), e), splat(e, 0));
    return done(b.CreateSelect(mask, readVec(op(1), e), readVec(op(0), e)));
  };
  auto extend = [&](Type* from, Type* to, bool sign) {
    int n = count(to), bits = n * from->getScalarSizeInBits();
    auto* t = FixedVectorType::get(from, n);
    Value* v = isMem(1) ? load(address(op(1)), iN(bits), classOf(op(1))) : b.CreateTrunc(b.CreateBitCast(readVec(op(1), i64), iN(128)), iN(bits));
    v = b.CreateBitCast(v, t);
    return done(sign ? b.CreateSExt(v, vecTy(to)) : b.CreateZExt(v, vecTy(to)));
  };
  auto extract = [&](Type* e) {
    Value* v = b.CreateExtractElement(readVec(op(1), e), uint64_t(op(2).imm.value.u & (count(e) - 1)));
    if (isReg(0)) writeReg(op(0).reg.value, b.CreateZExtOrTrunc(v, iN(op(0).size)));
    else store(address(op(0)), v, classOf(op(0)));
    return true;
  };
  auto insert = [&](Type* e) {
    Value* v = isMem(1) ? load(address(op(1)), e, classOf(op(1))) : b.CreateTrunc(readReg(op(1).reg.value), e);
    return done(b.CreateInsertElement(readVec(op(0), e), v, uint64_t(op(2).imm.value.u & (count(e) - 1))));
  };
  auto rounded = [&](Value* v) {
    static const Intrinsic::ID modes[] = {Intrinsic::roundeven, Intrinsic::floor, Intrinsic::ceil, Intrinsic::trunc};
    int imm = int(op(2).imm.value.u);
    return b.CreateUnaryIntrinsic(imm & 4 ? Intrinsic::roundeven : modes[imm & 3], v);
  };
  // Joins neighbours: {a0 op a1, a2 op a3, x0 op x1, ...}
  auto horizontal = [&](Type* e, auto&& fn) {
    int n = count(e);
    SmallVector<int, 16> even, odd;
    for (int i = 0; i < n; i++) { even.push_back(2 * i); odd.push_back(2 * i + 1); }
    binary(e, [&](Value* a, Value* x) { return fn(shuffle(a, x, even), shuffle(a, x, odd)); });
    return true;
  };
  auto alternate = [&](Type* e) {
    SmallVector<int, 4> lanes;
    for (int i = 0; i < count(e); i++) lanes.push_back(i & 1 ? count(e) + i : i);
    binary(e, [&](Value* a, Value* x) { return shuffle(b.CreateFSub(a, x), b.CreateFAdd(a, x), lanes); });
    return true;
  };
  auto absolute = [&](Type* e) { return done(b.CreateBinaryIntrinsic(Intrinsic::abs, readVec(op(1), e), b.getFalse())); };
  auto sign = [&](Type* e) {
    binary(e, [&](Value* a, Value* x) {
      Value* v = b.CreateSelect(b.CreateICmpSLT(x, splat(e, 0)), b.CreateNeg(a), a);
      return b.CreateSelect(b.CreateICmpEQ(x, splat(e, 0)), splat(e, 0), v);
    });
    return true;
  };
  auto fadd = [&](Value* a, Value* x) { return b.CreateFAdd(a, x); };
  auto fsub = [&](Value* a, Value* x) { return b.CreateFSub(a, x); };
  auto add = [&](Value* a, Value* x) { return b.CreateAdd(a, x); };
  auto dot = [&](Type* e) {
    int n = count(e), imm = int(op(2).imm.value.u);
    Value* p = b.CreateFMul(readVec(op(0), e), readVec(op(1), e));
    auto term = [&](int i) { return imm >> (4 + i) & 1 ? b.CreateExtractElement(p, uint64_t(i)) : ConstantFP::get(e, 0.0); };
    Value* sum = b.CreateFAdd(term(0), term(1));
    if (n == 4) sum = b.CreateFAdd(sum, b.CreateFAdd(term(2), term(3)));
    Value* r = Constant::getNullValue(vecTy(e));
    for (int i = 0; i < n; i++) if (imm >> i & 1) r = b.CreateInsertElement(r, sum, uint64_t(i));
    return done(r);
  };
  switch (mn) {
    case M(MOVSHDUP): return duplicate(i32, {1, 1, 3, 3});
    case M(MOVSLDUP): return duplicate(i32, {0, 0, 2, 2});
    case M(MOVDDUP): return done(b.CreateVectorSplat(2, readScalar(op(1), i64)));
    case M(HADDPS): return horizontal(f32, fadd); case M(HADDPD): return horizontal(f64, fadd);
    case M(HSUBPS): return horizontal(f32, fsub); case M(HSUBPD): return horizontal(f64, fsub);
    case M(PHADDW): return horizontal(i16, add); case M(PHADDD): return horizontal(i32, add);
    case M(ADDSUBPS): return alternate(f32); case M(ADDSUBPD): return alternate(f64);
    case M(PABSB): return absolute(i8); case M(PABSW): return absolute(i16); case M(PABSD): return absolute(i32);
    case M(PSIGNB): return sign(i8); case M(PSIGNW): return sign(i16); case M(PSIGND): return sign(i32);
    case M(PSHUFB):  // TBL gives zero for every index above 15, so only bit 7 and the low bits may stay
      binary(i8, [&](Value* a, Value* x) { return b.CreateIntrinsic(Intrinsic::aarch64_neon_tbl1, {vecTy(i8)}, {a, b.CreateAnd(x, splat(i8, int8_t(0x8f)))}); });
      return true;
    case M(PALIGNR): {
      int n = int(op(2).imm.value.u);
      Value *hi = readVec(op(0), i8), *lo = readVec(op(1), i8), *zero = splat(i8, 0);
      if (n >= 32) return done(zero);
      if (n >= 16) { lo = hi; hi = zero; n -= 16; }
      SmallVector<int, 16> lanes;
      for (int i = 0; i < 16; i++) lanes.push_back(n + i);
      return done(shuffle(lo, hi, lanes));
    }
    case M(PMADDUBSW): {
      auto* w = FixedVectorType::get(i32, 16);
      Value* p = b.CreateMul(b.CreateZExt(readVec(op(0), i8), w), b.CreateSExt(readVec(op(1), i8), w));
      p = b.CreateAdd(shuffle(p, p, {0, 2, 4, 6, 8, 10, 12, 14}), shuffle(p, p, {1, 3, 5, 7, 9, 11, 13, 15}));
      p = b.CreateBinaryIntrinsic(Intrinsic::smin, b.CreateBinaryIntrinsic(Intrinsic::smax, p, ConstantInt::getSigned(p->getType(), -32768)), ConstantInt::get(p->getType(), 32767));
      return done(b.CreateTrunc(p, vecTy(i16)));
    }
    case M(PMULHRSW): {
      auto* w = FixedVectorType::get(i32, 8);
      Value* p = b.CreateMul(b.CreateSExt(readVec(op(0), i16), w), b.CreateSExt(readVec(op(1), i16), w));
      return done(b.CreateTrunc(b.CreateLShr(b.CreateAdd(b.CreateLShr(p, 14), ConstantInt::get(w, 1)), 1), vecTy(i16)));
    }
    case M(BLENDPS): return blend(i32); case M(BLENDPD): return blend(i64); case M(PBLENDW): return blend(i16);
    case M(BLENDVPS): return blendBySign(i32); case M(BLENDVPD): return blendBySign(i64); case M(PBLENDVB): return blendBySign(i8);
    case M(EXTRACTPS): case M(PEXTRD): return extract(i32); case M(PEXTRB): return extract(i8); case M(PEXTRQ): return extract(i64);
    case M(PINSRB): return insert(i8); case M(PINSRD): return insert(i32); case M(PINSRQ): return insert(i64);
    case M(INSERTPS): {
      int imm = int(op(2).imm.value.u);
      Value* v = isMem(1) ? load(address(op(1)), i32, classOf(op(1))) : b.CreateExtractElement(readVec(op(1), i32), uint64_t(imm >> 6 & 3));
      v = b.CreateInsertElement(readVec(op(0), i32), v, uint64_t(imm >> 4 & 3));
      for (int i = 0; i < 4; i++) if (imm >> i & 1) v = b.CreateInsertElement(v, b.getInt32(0), uint64_t(i));
      return done(v);
    }
    case M(PMOVZXBW): return extend(i8, i16, false); case M(PMOVZXBD): return extend(i8, i32, false); case M(PMOVZXBQ): return extend(i8, i64, false);
    case M(PMOVZXWD): return extend(i16, i32, false); case M(PMOVZXWQ): return extend(i16, i64, false); case M(PMOVZXDQ): return extend(i32, i64, false);
    case M(PMOVSXBW): return extend(i8, i16, true); case M(PMOVSXBD): return extend(i8, i32, true); case M(PMOVSXBQ): return extend(i8, i64, true);
    case M(PMOVSXWD): return extend(i16, i32, true); case M(PMOVSXWQ): return extend(i16, i64, true); case M(PMOVSXDQ): return extend(i32, i64, true);
    case M(PMINSB): return pick(i8, Intrinsic::smin); case M(PMAXSB): return pick(i8, Intrinsic::smax);
    case M(PMINUW): return pick(i16, Intrinsic::umin); case M(PMAXUW): return pick(i16, Intrinsic::umax);
    case M(PMINSD): return pick(i32, Intrinsic::smin); case M(PMAXSD): return pick(i32, Intrinsic::smax);
    case M(PMINUD): return pick(i32, Intrinsic::umin); case M(PMAXUD): return pick(i32, Intrinsic::umax);
    case M(PMULLD): binary(i32, [&](Value* a, Value* x) { return b.CreateMul(a, x); }); return true;
    case M(PMULDQ): {
      auto low = [&](int k) { Value* v = readVec(op(k), i32); return b.CreateSExt(shuffle(v, v, {0, 2}), vecTy(i64)); };
      return done(b.CreateMul(low(0), low(1)));
    }
    case M(PCMPEQQ): binary(i64, [&](Value* a, Value* x) { return b.CreateSExt(b.CreateICmpEQ(a, x), vecTy(i64)); }); return true;
    case M(PCMPGTQ): binary(i64, [&](Value* a, Value* x) { return b.CreateSExt(b.CreateICmpSGT(a, x), vecTy(i64)); }); return true;
    case M(PACKUSDW): {
      auto clamp = [&](Value* v) { return b.CreateTrunc(b.CreateBinaryIntrinsic(Intrinsic::smin, b.CreateBinaryIntrinsic(Intrinsic::smax, v, splat(i32, 0)), splat(i32, 65535)), FixedVectorType::get(i16, 4)); };
      return done(shuffle(clamp(readVec(op(0), i32)), clamp(readVec(op(1), i32)), {0, 1, 2, 3, 4, 5, 6, 7}));
    }
    case M(PTEST): {
      Value *a = b.CreateBitCast(readVec(op(0), i64), iN(128)), *x = b.CreateBitCast(readVec(op(1), i64), iN(128)), *zero = ConstantInt::get(iN(128), 0);
      setFlag(zf, b.CreateICmpEQ(b.CreateAnd(a, x), zero));
      setFlag(cf, b.CreateICmpEQ(b.CreateAnd(b.CreateNot(a), x), zero));
      for (int fl : {of, sf, af, pf}) setFlag(fl, b.getFalse());
      return true;
    }
    case M(ROUNDPS): return done(rounded(readVec(op(1), f32))); case M(ROUNDPD): return done(rounded(readVec(op(1), f64)));
    case M(ROUNDSS): writeLow(op(0), rounded(readScalar(op(1), f32))); return true;
    case M(ROUNDSD): writeLow(op(0), rounded(readScalar(op(1), f64))); return true;
    case M(DPPS): return dot(f32); case M(DPPD): return dot(f64);
    case M(MOVNTDQA): return done(readVec(op(1), i64));
    case M(CRC32): {
      int w = op(1).size;
      auto id = w == 8 ? Intrinsic::aarch64_crc32cb : w == 16 ? Intrinsic::aarch64_crc32ch : w == 32 ? Intrinsic::aarch64_crc32cw : Intrinsic::aarch64_crc32cx;
      Value *seed = b.CreateTrunc(read(op(0)), i32), *v = b.CreateZExt(read(op(1)), w == 64 ? i64 : i32);
      write(op(0), b.CreateZExt(b.CreateIntrinsic(id, {}, {seed, v}), iN(op(0).size)));
      return true;
    }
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
  if ((mn == M(PCMPEQB) || mn == M(PCMPEQW) || mn == M(PCMPEQD)) && isReg(1) && op(0).reg.value == op(1).reg.value) {
    writeVec(op(0), Constant::getAllOnesValue(vecTy(i64)));
    return true;
  }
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
        (cl == MemClass::Heap ? st.heap : cl == MemClass::Stack ? st.stack : st.constant)++;
      }
  if (strings() || sseMove() || sseFloat() || sseInteger() || integer() || shifts() || sse4() || x87()) return;
  unsupported();
}

// The "line number" of every ARM instruction is the image offset of the x86
// instruction it came from. Profiles, crash reports and debuggers rely on it.
DISubprogram* Lifter::describe(llvm::Function* function) {
  DICompileUnit* cu = m.debug_compile_units().empty() ? nullptr : *m.debug_compile_units_begin();
  DIBuilder di(m, true, cu);
  if (!cu) {
    m.addModuleFlag(Module::Warning, "Debug Info Version", DEBUG_METADATA_VERSION);
    cu = di.createCompileUnit(dwarf::DW_LANG_C, di.createFile("x86", "."), "monarchc", true, "", 0, "", DICompileUnit::LineTablesOnly);
  }
  auto* sp = di.createFunction(cu->getFile(), function->getName(), "", cu->getFile(), unsigned(f.entry - img.base()), di.createSubroutineType({}), 0, DINode::FlagZero, DISubprogram::SPFlagDefinition);
  function->setSubprogram(sp);
  b.SetCurrentDebugLocation(DILocation::get(c, unsigned(f.entry - img.base()), 0, sp));
  di.finalizeSubprogram(sp);
  return sp;
}

llvm::Function* Lifter::run() {
  if (!f.error.empty()) throw LiftError(f.error, f.errorAt);
  direct = own && own->onlyEntry();
  auto callee = own && !direct ? body(f.entry, *own) : m.getOrInsertFunction(functionName(f.entry), FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false));
  fn = cast<llvm::Function>(callee.getCallee());
  fn->setVisibility(GlobalValue::HiddenVisibility);
  fn->setUWTableKind(UWTableKind::Sync);  // exceptions walk the ARM stack
  fn->addParamAttr(0, Attribute::NoAlias);
  fn->addParamAttr(0, Attribute::getWithAlignment(c, Align(64)));
  fn->addParamAttr(0, Attribute::getWithDereferenceableBytes(c, sizeof(GuestState)));
  state = fn->getArg(0);
  collectRegisters();
  if (!all.functions.empty()) for (int r = 0; r < 16; r++) usesGpr[r] = usesXmm[r] = true;

  if (opt.lines) scope = describe(fn);

  auto* entry = BasicBlock::Create(c, "entry", fn);
  b.SetInsertPoint(entry);
  for (int cell = 0; cell < cf; cell++) set(cell, UndefValue::get(typeOf(cell)));
  for (int fl : {cf, pf, af, zf, sf, of}) setFlag(fl, b.getFalse());
  if (own) {
    forget(~own->in);
    if (direct) {
      reload(own->in);
      entryStack = own->in & gprBit(G_RSP) ? gprRead(G_RSP) : b.CreateLoad(iN(64), field(offsetof(GuestState, gpr) + 8 * G_RSP));
    } else {
      unsigned n = 1;
      for (int r : kOrder) if (own->in & gprBit(r)) gprWrite(r, fn->getArg(n++));
      for (int r = 0; r < 16; r++) if (own->in & xmmBit(r)) xmmWrite(r, fn->getArg(n++));
    }
    if (!(own->in & gprBit(G_RSP))) gprWrite(G_RSP, missing(iN(64)));
    if (opt.keepFlags) reload(0);
  } else {
    reload();
  }
  for (uint64_t a : f.leaders) if (f.insns.count(a)) joins.insert(blocks[a] = BasicBlock::Create(c, "", fn));
  if (!blocks.count(f.entry)) throw LiftError("no code");
  b.CreateBr(blocks[f.entry]);
  auto go = [&](uint64_t a) { auto it = blocks.find(a); return it == blocks.end() ? nullptr : it->second; };

  for (auto& [start, bb] : blocks) {
    b.SetInsertPoint(bb);
    cmp = {};
    backward = false;
    for (uint64_t a = start;;) {
      auto it = f.insns.find(a);
      if (it == f.insns.end()) { trap(TRAP_UNREACHABLE); break; }  // after a call that does not return
      const Insn& i = it->second;
      auto cat = i.d.meta.category;
      at(i);
      if (backward && (go(a) || cat == ZYDIS_CATEGORY_RET || cat == ZYDIS_CATEGORY_CALL || cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR)) {
        if (!opt.holes) unsupported();
        trap(TRAP_UNSUPPORTED);
        break;
      }
      if (a != start) if (auto* next = go(a)) { b.CreateBr(next); break; }
      if (i.d.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) {  // into another segment: only data that looks like code
        if (!opt.holes) unsupported();
        trap(TRAP_UNSUPPORTED);
        break;
      }
      if (cat == ZYDIS_CATEGORY_RET) {
        st.instructions++;
        if (own) { leave(); break; }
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
      if (cat == ZYDIS_CATEGORY_UNCOND_BR && i.d.mnemonic != M(JMP)) {  // xabort
        if (!opt.holes) unsupported();
        trap(TRAP_UNSUPPORTED);
        break;
      }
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
          if (own && !f.openJumps.count(a)) { trap(TRAP_UNREACHABLE); break; }
        }
        leaveIndirect(target);
        break;
      }
      if (cat == ZYDIS_CATEGORY_COND_BR) {
        st.instructions++;
        int cc = conditionOf(i.d.mnemonic);
        bool counter = i.d.mnemonic == M(JRCXZ) || i.d.mnemonic == M(JECXZ);
        if ((cc < 0 && !counter) || !i.target()) {
          if (!opt.holes) unsupported();
          trap(TRAP_UNSUPPORTED);
          break;
        }
        auto side = [&](uint64_t t, bool taken) -> BasicBlock* {
          if (auto* n = go(t)) return n;
          IRBuilderBase::InsertPointGuard g(b);
          auto* out = BasicBlock::Create(c, "", fn);
          b.SetInsertPoint(out);
          if (taken) leaveTo(t); else trap(TRAP_UNREACHABLE);
          return out;
        };
        Value* v = counter ? b.CreateIsNull(readReg(i.d.mnemonic == M(JRCXZ) ? ZYDIS_REGISTER_RCX : ZYDIS_REGISTER_ECX)) : condition(cc);
        auto *yes = side(*i.target(), true), *no = side(i.next(), false);
        b.CreateCondBr(v, yes, no);
        break;
      }
      try {
        instruction(i);
      } catch (LiftError&) {
        if (!opt.holes) throw;
        trap(TRAP_UNSUPPORTED);
        break;
      }
      a = i.next();
    }
  }
  connect();
  if (own && own->addressTaken && !direct) {
    // The way in for callers that do not know the contract. Most of its work is the
    // same for all functions with the same registers, see emitEntryRoutine.
    auto* entryFn = cast<llvm::Function>(m.getOrInsertFunction(functionName(f.entry), FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false)).getCallee());
    entryFn->setVisibility(GlobalValue::HiddenVisibility);
    entryFn->setUWTableKind(UWTableKind::Sync);
    b.SetInsertPoint(BasicBlock::Create(c, "", entryFn));
    b.SetCurrentDebugLocation({});
    auto routine = external(entryRoutineName(*own).c_str(), {b.getPtrTy(), b.getPtrTy()});
    cast<llvm::Function>(routine.getCallee())->setVisibility(GlobalValue::HiddenVisibility);
    b.CreateCall(routine, {entryFn->getArg(0), fn})->setTailCall();
    b.CreateRetVoid();
  }
  return fn;
}

}  // namespace

std::string entryRoutineName(const Contract& k) {
  char s[40];
  snprintf(s, sizeof s, "monarch_enter_%x_%x", k.in, k.out & ~gprBit(G_RSP));
  return s;
}

void emitEntryRoutine(Module& m, const Contract& k) {
  auto& c = m.getContext();
  IRBuilder<> b(c);
  Type *i64 = b.getInt64Ty(), *vec = FixedVectorType::get(i64, 2);
  auto* fn = llvm::Function::Create(FunctionType::get(b.getVoidTy(), {b.getPtrTy(), b.getPtrTy()}, false), GlobalValue::ExternalLinkage, entryRoutineName(k), m);
  fn->setVisibility(GlobalValue::HiddenVisibility);
  fn->setUWTableKind(UWTableKind::Sync);
  b.SetInsertPoint(BasicBlock::Create(c, "", fn));
  Value* s = fn->getArg(0);
  auto at = [&](size_t off) { return b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), s, off); };
  auto g = [&](int r) { return at(offsetof(GuestState, gpr) + 8 * r); };
  auto x = [&](int r) { return at(offsetof(GuestState, xmm) + 16 * r); };
  SmallVector<Value*, 16> args{s};
  for (int r : kOrder) if (k.in & gprBit(r)) args.push_back(b.CreateLoad(i64, g(r)));
  for (int r = 0; r < 16; r++) if (k.in & xmmBit(r)) args.push_back(b.CreateAlignedLoad(vec, x(r), Align(16)));
  Value* sp = b.CreateLoad(i64, g(G_RSP));
  auto* ci = b.CreateCall(bodyType(c, k), fn->getArg(1), args);
  ci->addParamAttr(0, Attribute::SwiftSelf);
  unsigned n = 0, total = popcount(k.out & ~gprBit(G_RSP));
  auto next = [&]() -> Value* { return total == 1 ? (Value*)ci : b.CreateExtractValue(ci, n++); };
  for (int r : kReturnOrder) if (r != G_RSP && k.out & gprBit(r)) b.CreateStore(next(), g(r));
  for (int r = 0; r < 16; r++) if (k.out & xmmBit(r)) b.CreateAlignedStore(next(), x(r), Align(16));
  b.CreateStore(b.CreateAlignedLoad(i64, b.CreateIntToPtr(sp, b.getPtrTy()), Align(1)), at(offsetof(GuestState, rip)));
  b.CreateStore(b.CreateAdd(sp, b.getInt64(8)), g(G_RSP));
  b.CreateRetVoid();
}

void Probe::lift(const Function& f) const {
  LLVMContext c;
  Module m("probe", c);
  LiftStats ignored;
  liftFunction(m, img, f, {}, opt, ignored);
}

void Probe::check(const Function& f) {
  if (!f.error.empty()) throw LiftError(f.error, f.errorAt);
  for (auto& [a, i] : f.insns) {
    if (i.d.mnemonic == M(STD)) return lift(f);  // changes what other instructions do
    std::array<uint32_t, 64> form{uint32_t(i.d.mnemonic), uint32_t(i.d.attributes), uint32_t(i.d.attributes >> 32), i.d.operand_width, i.d.address_width, uint32_t(i.d.meta.branch_type)};
    size_t n = 6;
    bool vector = false;
    auto kind = [&](ZydisRegister r) {
      const auto type = ZydisRegisterGetClass(r);
      vector |= type == ZYDIS_REGCLASS_XMM;
      return uint32_t(type) | uint32_t(type == ZYDIS_REGCLASS_XMM && xmmOf(r) < 0) << 8;
    };
    for (int k = 0; k < i.d.operand_count && n + 4 <= form.size(); k++) {
      auto& o = i.op[k];
      form[n++] = uint32_t(o.type) | uint32_t(o.visibility) << 8 | uint32_t(o.size) << 16;
      form[n++] = o.element_type;
      if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) form[n++] = kind(o.reg.value);
      if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) form[n++] = kind(o.mem.base) | kind(o.mem.index) << 16, form[n++] = o.mem.segment;
      if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && vector) form[n++] = uint8_t(o.imm.value.u);  // often a part of the operation
    }
    const uint64_t hash = xxh3_64bits(ArrayRef(reinterpret_cast<const uint8_t*>(form.data()), n * sizeof form[0]));
    Part& part = parts[hash % parts.size()];
    std::lock_guard lock(part.busy);
    bool& known = part.forms[hash];
    if (known) continue;
    Function one;
    one.entry = a;
    one.leaders = {a};
    one.insns = {{a, i}};
    lift(one);
    known = true;
  }
}

llvm::Function* liftFunction(Module& m, const ElfImage& img, const Function& f, const Contracts& all, const LiftOptions& o, LiftStats& st) {
  Lifter l(m, img, f, all, o, st);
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
