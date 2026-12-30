#include "contracts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "parallel.h"

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>

namespace monarch {
namespace {

#define M(x) ZYDIS_MNEMONIC_##x
constexpr int RSP = 4, RBP = 5;

int gprIndex(ZydisRegister r) {
  ZydisRegister w = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
  return w >= ZYDIS_REGISTER_RAX && w <= ZYDIS_REGISTER_R15 ? w - ZYDIS_REGISTER_RAX : -1;
}

RegSet bitOf(ZydisRegister r) {
  if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15) return xmmBit(r - ZYDIS_REGISTER_XMM0);
  int g = gprIndex(r);
  return g < 0 ? 0 : gprBit(g);
}

// What a register or stack slot holds, relative to the moment of the call.
struct Value {
  enum Kind : uint8_t { Unknown, Entry, Stack } kind = Unknown;  // Entry: value register `n` had; Stack: entry rsp + n
  int64_t n = 0;
  bool operator==(const Value&) const = default;
};

// Stack slots that hold the entry value of a register, sorted by their offset. There are
// seldom more than six, and a State is copied for every block.
class Slots {
 public:
  struct Slot {
    int64_t at;
    int reg;
    bool operator==(const Slot&) const = default;
  };
  void set(int64_t at, int reg) {
    auto it = from(at);
    if (it != list.end() && it->at == at) it->reg = reg; else list.insert(it, {at, reg});
  }
  int reg(int64_t at) const {  // -1: none
    for (auto& s : list) if (s.at == at) return s.reg;
    return -1;
  }
  // Every slot has 8 bytes, so these are exactly the ones that share a byte with [at, at + size).
  template <class F> void overlapping(int64_t at, int64_t size, F&& use) const {
    for (auto& s : list) if (s.at + 8 > at && s.at < at + size) use(s.reg);
  }
  void erase(int64_t at, int64_t size) { llvm::erase_if(list, [&](const Slot& s) { return s.at + 8 > at && s.at < at + size; }); }
  void eraseBelow(int64_t at) { list.erase(list.begin(), from(at)); }
  // Keeps what both have. Returns whether that changed anything.
  bool meet(const Slots& o) {
    const size_t before = list.size();
    llvm::erase_if(list, [&](const Slot& s) { return o.reg(s.at) != s.reg; });
    return list.size() != before;
  }

 private:
  llvm::SmallVector<Slot, 6>::iterator from(int64_t at) { return std::find_if(list.begin(), list.end(), [&](const Slot& s) { return s.at >= at; }); }
  llvm::SmallVector<Slot, 6> list;
};

struct State {
  std::array<Value, 16> reg;
  Slots slots;
  bool returnAddress = true;  // slot 0 still holds the return address
  // Keeps what holds on both ways. Things are only ever forgotten here, which is why the
  // loop in forward() ends. Returns whether that changed anything.
  bool meet(const State& o) {
    bool changed = slots.meet(o.slots);
    for (int r = 0; r < 16; r++) if (reg[r].kind != Value::Unknown && reg[r] != o.reg[r]) { reg[r] = {}; changed = true; }
    if (returnAddress && !o.returnAddress) { returnAddress = false; changed = true; }
    return changed;
  }
};

// The only ways in which a result of the analyses between functions changes: it gains
// registers or it loses them, never both. Every register changes once at most, so all of
// them end, and what they end with does not depend on the order of the work.
bool grow(RegSet& all, RegSet more) {
  if (!(more & ~all)) return false;
  all |= more;
  return true;
}
bool shrink(RegSet& all, RegSet keep) {
  if (!(all & ~keep)) return false;
  all &= keep;
  return true;
}

// Numbers below a limit, each at most once. The lowest comes out first.
class WorkList {
 public:
  explicit WorkList(size_t limit) : words((limit + 63) / 64) {}
  bool empty() const { return !count; }
  void insert(uint32_t n) {
    uint64_t &word = words[n / 64], bit = uint64_t(1) << (n % 64);
    if (word & bit) return;
    word |= bit;
    count++;
    low = std::min(low, size_t(n / 64));
  }
  uint32_t pop() {
    while (!words[low]) low++;
    const int bit = std::countr_zero(words[low]);
    words[low] &= words[low] - 1;
    count--;
    return uint32_t(low * 64 + bit);
  }

 private:
  std::vector<uint64_t> words;
  size_t count = 0, low = 0;  // no number lies in a word before `low`
};

// What a function does with registers, as liveness() needs it: far smaller than
// its instructions, and read many times. Each block lists its steps from the
// end to the start.
struct Flow {
  static constexpr uint32_t kNone = ~0u;
  static constexpr uint32_t kOpaque = kNone - 1;  // a function of this file without a contract
  enum class Kind : uint8_t {
    Plain,    // effect of instructions in a row
    Save,     // the same for one instruction that saves register `reg` in the frame
    Restore,  // or loads it back
    Call,     // `used` by the call, `unit` that is called, `block` that handles its exceptions
    Next,     // goes on in `block`
    Leave,    // jumps to `unit`
    Return,
  };
  // The kinds share their fields to stay small. A step is only made complete, and asking
  // it for something that its kind does not have ends the translation. Inside a
  // `switch (kind())` the compiler drops that check.
  class Step {
   public:
    static Step effect(Kind k, const RegEffect& e, int reg = 0) { Step s(k, e.strong, e.weak, e.def, reg); s.need(s.hasEffect()); return s; }
    static Step call(RegSet used, uint32_t unit, uint32_t handler) { return {Kind::Call, used, unit, handler}; }
    static Step next(uint32_t block) { return {Kind::Next, 0, 0, block}; }
    static Step leave(uint32_t unit) { return {Kind::Leave, 0, unit, 0}; }
    static Step returns() { return {Kind::Return, 0, 0, 0}; }

    Kind kind() const { return kind_; }
    RegEffect effect() const { need(hasEffect()); return {used_, second, third}; }
    int reg() const { need(kind_ == Kind::Save || kind_ == Kind::Restore); return reg_; }
    RegSet used() const { need(kind_ == Kind::Call); return used_; }
    uint32_t unit() const { need(kind_ == Kind::Call || kind_ == Kind::Leave); return second; }
    uint32_t block() const { need(kind_ == Kind::Call || kind_ == Kind::Next); return third; }
    // Takes in the instruction before the ones that it stands for.
    void prepend(const RegEffect& e) {
      need(kind_ == Kind::Plain);
      used_ = (used_ & ~e.def) | e.strong;
      second = (second & ~e.def) | e.weak;
      third |= e.def;
    }

   private:
    Step(Kind k, RegSet used, uint32_t second, uint32_t third, int reg = 0) : used_(used), second(second), third(third), kind_(k), reg_(uint8_t(reg)) {}
    bool hasEffect() const { return kind_ == Kind::Plain || kind_ == Kind::Save || kind_ == Kind::Restore; }
    static void need(bool ok) { if (!ok) [[unlikely]] throw std::logic_error("contract analysis reads a field that its step does not have"); }
    RegSet used_;
    uint32_t second;  // registers perhaps used, or the unit
    uint32_t third;   // registers written, or the block
    Kind kind_;
    uint8_t reg_;
  };
  static_assert(sizeof(Step) == 16 && std::is_same_v<RegSet, uint32_t>);
  std::vector<Step> steps;
  std::vector<uint32_t> blocks;  // where the steps of each block end, blocks from the last to the first
  uint32_t entry = 0;
  std::vector<uint32_t> tails;   // units that jumps lead to
  bool tailsToUnknown = false;   // jumps to code without a contract
  bool tailsToReader = false;    // jumps to another file, to a function that looks at its return address
};

// Where a function keeps the registers of its caller, and who reads them there.
struct Frame {
  using Access = std::pair<uint64_t, int>;  // instruction, register
  std::vector<Access> saves, restores;      // sorted
  RegSet saved = 0, slotRead = 0;           // registers saved; registers whose saved copy is also read as data
  bool usesReturnAddress = false;
  void sort() {  // blocks may share instructions
    for (auto* list : {&saves, &restores}) {
      std::sort(list->begin(), list->end());
      list->erase(std::unique(list->begin(), list->end()), list->end());
    }
  }
  static int find(const std::vector<Access>& list, uint64_t at) {  // -1: no such instruction
    auto it = std::lower_bound(list.begin(), list.end(), Access{at, 0});
    return it != list.end() && it->first == at ? it->second : -1;
  }
};

struct Unit {
  Function* f = nullptr;                   // packed, except while a thread looks at it
  uint32_t index = 0;                      // in Analysis::units
  Flow flow;
  Contract c;
  RegSet preserved = kCalleeSaved;         // see run() and findPreserved()
  RegSet inStrong = 0, inWeak = 0;         // grow until stable
  RegSet demand = 0;                       // registers callers look at after the call
  RegSet junk = 0;                         // registers that hold anything after the call, see findJunk()
  RegSet elide = 0;                        // registers whose saves and restores are not needed
  std::vector<uint32_t> callers;           // sorted
  Frame frame;
  bool taken = false;                      // its address is known to code we do not see
  bool returns = true;                     // false: every path ends in a call that does not return
};

class Analysis {
 public:
  Analysis(const ElfImage& img, std::map<uint64_t, Function>& fns, const std::set<uint64_t>& unsupported, const ContractOptions& o)
      : img(img), fns(fns), unsupported(unsupported), opt(o) {}
  Contracts run();

 private:
  // The callee, when its contract may be used. A call that can return twice
  // follows the System V convention: only that is restored the second time.
  const Unit* callee(const Insn& call) const {
    return call.target() && !opt.specials.setjmpCall(call) ? known(*call.target()) : nullptr;
  }
  const Unit* known(uint64_t a) const {
    const Unit* u = find(a);
    return u && u->c.proven ? u : nullptr;
  }
  const Unit* find(uint64_t a) const {
    auto it = std::lower_bound(entries.begin(), entries.end(), a);
    return it != entries.end() && *it == a ? &units[size_t(it - entries.begin())] : nullptr;
  }
  Unit* find(uint64_t a) { return const_cast<Unit*>(std::as_const(*this).find(a)); }
  // Whether a jump to `t` stays in the function. The lifter makes blocks of the leaders only:
  // a jump to any other place leaves for the function there, even if the code is known here too.
  static bool inside(const Function& f, uint64_t t) { return f.leaders.count(t) && f.insns.count(t); }
  void link(const Unit&);  // tells the callees who calls them
  void findAddressTaken();
  bool neverReturns(const Insn& call) const {
    const Unit* g = call.target() ? find(*call.target()) : nullptr;
    return g && !g->returns;
  }
  // Looks at the functions in `work` with several threads, and at those that this adds,
  // until none is left. look(unit) changes nothing that others see. use(unit, found, work)
  // does, for one function after the other. What is found in one batch counts from the next
  // one on, and batches have a fixed size: so the number of threads does not matter.
  template <class Look, class Use> void settle(WorkList work, Look&& look, Use&& use);
  bool canReturn(const Unit& u) const;
  void findNoReturn();
  void findStackUse();
  // These change nothing but what they are given: several threads run them at once.
  bool forward(const Unit& u, RegSet& preserved, Frame* frame, std::set<uint64_t>* toInline) const;
  bool step(State& s, const Insn& i, Frame* frame) const;
  void leave(const Unit& u, const State& s, std::optional<uint64_t> tailTarget, RegSet& preserved, bool& ok, std::set<uint64_t>* toInline) const;
  void summarise(Unit& u) const;
  void findPreserved();
  void findJunk();
  void liveness(Unit& u, std::vector<uint32_t>& changedCallees, bool& selfChanged);
  WorkList everything() const;

  const ElfImage& img;
  std::map<uint64_t, Function>& fns;
  const std::set<uint64_t>& unsupported;
  const ContractOptions& opt;
  std::vector<Unit> units;                         // sorted by address
  std::vector<uint64_t> entries;                   // their addresses
  std::map<uint64_t, std::set<uint64_t>> inlined;  // function -> split-off parts of it
};

WorkList Analysis::everything() const {
  WorkList all(units.size());
  for (auto& u : units) all.insert(u.index);
  return all;
}

template <class Look, class Use> void Analysis::settle(WorkList work, Look&& look, Use&& use) {
  constexpr size_t kBatch = 4096;
  while (!work.empty()) {
    std::vector<Unit*> batch;
    while (!work.empty() && batch.size() < kBatch) batch.push_back(&units[work.pop()]);
    std::vector<decltype(look(*batch[0]))> found(batch.size());
    parallel(batch.size() < 16 ? 1 : opt.jobs, batch.size(), [&](size_t n) {
      Unpacked open(*batch[n]->f, img);
      found[n] = look(*batch[n]);
    });
    for (size_t n = 0; n < batch.size(); n++) use(*batch[n], found[n], work);
  }
}

// ---- who can be called from code we do not see

void Analysis::findAddressTaken() {
  auto mark = [&](uint64_t a) { if (Unit* u = find(a)) u->taken = true; };
  for (auto& r : img.relocations) mark(r.addend);
  for (uint64_t a : img.exported) mark(a);
  settle(everything(), [&](Unit& u) {
    std::vector<uint64_t> found(u.f->threadStarts.begin(), u.f->threadStarts.end());
    for (auto& [at, i] : u.f->insns) {
      if (i.d.meta.category == ZYDIS_CATEGORY_CALL || i.d.meta.category == ZYDIS_CATEGORY_COND_BR) continue;
      for (int k = 0; k < i.d.operand_count_visible; k++) {
        auto& o = i.op[k];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.base == ZYDIS_REGISTER_RIP) found.push_back(i.next() + o.mem.disp.value);
        if (img.fixed() && o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && !o.imm.is_relative) found.push_back(o.imm.value.u);
      }
    }
    return found;
  }, [&](Unit&, const std::vector<uint64_t>& found, auto&) { for (uint64_t a : found) mark(a); });
  if (img.fixed())  // fixed-address program: pointers in data carry no relocation
    for (uint64_t a = img.base(), v; img.read(a, v); a += 8) if (!img.isCode(a)) mark(v);
}

// ---- functions that never return
//
// Compilers put a call of such a function where the stack is not what the code
// after it expects, because that code is never reached from there.

bool Analysis::canReturn(const Unit& u) const {
  if (!u.f->error.empty() || opt.specials.replaced.count(u.f->entry)) return true;
  const Function& f = *u.f;
  std::set<uint64_t> seen;
  std::vector<uint64_t> work{f.entry};
  // Whether a jump to `t` leaves the function for code that can return.
  auto to = [&](uint64_t t) {
    if (inside(f, t)) { work.push_back(t); return false; }
    const Unit* g = find(t);
    return !g || g->returns;
  };
  while (!work.empty()) {
    uint64_t a = work.back();
    work.pop_back();
    for (auto it = f.insns.find(a); it != f.insns.end() && seen.insert(it->first).second; it = f.insns.find(it->second.next())) {
      auto& i = it->second;
      auto cat = i.d.meta.category;
      auto mn = i.d.mnemonic;
      if (cat == ZYDIS_CATEGORY_RET) return true;
      if (cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR) {
        if (auto t = i.target()) { if (to(*t)) return true; }
        else {
          auto sw = f.switches.find(i.addr);
          if (sw == f.switches.end() || f.openJumps.count(i.addr)) return true;
          for (uint64_t t : sw->second) if (to(t)) return true;
        }
        if (cat == ZYDIS_CATEGORY_UNCOND_BR) break;
      }
      if (mn == M(UD2) || mn == M(HLT)) break;
      if (auto pad = f.pads.find(i.addr); pad != f.pads.end() && pad->second) work.push_back(pad->second);
      if (mn == M(CALL) && neverReturns(i)) break;
    }
  }
  return false;
}

void Analysis::findNoReturn() {
  settle(everything(), [&](Unit& u) { return char(!u.returns || canReturn(u)); }, [&](Unit& u, char same, auto& work) {
    if (same) return;
    u.returns = false;
    for (uint32_t c : u.callers) work.insert(c);
  });
}

// ---- forward: which registers come back unchanged

//
// Only accesses whose address is a known distance from the entry rsp count here. Not covered:
//  - an index or a pointer that leads into the frame. If it changes a saved register or the
//    return address, the program overruns its own buffer, see "На чём держится договор" in
//    docs/architecture.md, 5.3.
//  - fs and gs, whose addresses are not on this stack.
//  - copies of saved registers in other registers. They become unknown, and the function
//    counts as one that changes them, which is always safe.

bool Analysis::step(State& s, const Insn& i, Frame* frame) const {
  auto mn = i.d.mnemonic;
  auto stackAddress = [&](const Operand& o) -> std::optional<int64_t> {
    if (o.mem.segment == ZYDIS_REGISTER_FS || o.mem.segment == ZYDIS_REGISTER_GS || o.mem.index != ZYDIS_REGISTER_NONE) return {};
    int g = gprIndex(o.mem.base);
    if (g < 0 || s.reg[g].kind != Value::Stack) return {};
    return s.reg[g].n + o.mem.disp.value;
  };
  auto overwrite = [&](int64_t at, int64_t size) {
    s.slots.erase(at, size);
    if (at < 8 && at + size > 0) s.returnAddress = false;
  };
  auto readAsData = [&](int64_t at, int64_t size) {
    if (!frame) return;
    s.slots.overlapping(at, size, [&](int r) { frame->slotRead |= gprBit(r); });
    if (at < 8 && at + size > 0) frame->usesReturnAddress = true;
  };
  auto save = [&](int64_t at, int r) {
    overwrite(at, 8);
    // Only callee-saved registers. Argument registers are also stored on entry,
    // by variadic functions, and those copies are read through a pointer.
    if ((kCalleeSaved & gprBit(r)) && s.reg[r] == Value{Value::Entry, r}) {
      s.slots.set(at, r);
      if (frame) { frame->saves.push_back({i.addr, r}); frame->saved |= gprBit(r); }
    }
  };
  // Loads a slot into r; true when that puts back the value r had on entry.
  auto restore = [&](int64_t at, int r) {
    if (s.slots.reg(at) == r) {
      s.reg[r] = {Value::Entry, r};
      if (frame) frame->restores.push_back({i.addr, r});
      return;
    }
    readAsData(at, 8);
    s.reg[r] = {};
  };
  auto reg64 = [](const Operand& o) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.size == 64 ? gprIndex(o.reg.value) : -1; };
  Value& sp = s.reg[RSP];

  if (mn == M(CALL)) {
    if (sp.kind == Value::Stack) s.slots.eraseBelow(sp.n);
    const Unit* g = callee(i);
    RegSet keep = g ? g->preserved : opt.observeAll ? 0 : kCalleeSaved;
    for (int r = 0; r < 16; r++) if (r != RSP && !(keep & gprBit(r))) s.reg[r] = {};
    return true;
  }
  if (mn == M(SYSCALL)) {
    for (int r : {0, 1, 11}) s.reg[r] = {};
    return true;
  }
  if (mn == M(PUSH)) {
    if (i.d.operand_width != 64) return false;
    if (i.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) if (auto a = stackAddress(i.op[0])) readAsData(*a, 8);
    if (sp.kind != Value::Stack) return true;  // after realigning the stack
    sp.n -= 8;
    int r = reg64(i.op[0]);
    if (r >= 0 && r != RSP) save(sp.n, r); else overwrite(sp.n, 8);
    return true;
  }
  if (mn == M(PUSHFQ) || mn == M(POPFQ)) {
    if (sp.kind != Value::Stack) return true;
    if (mn == M(PUSHFQ)) overwrite(sp.n -= 8, 8);
    else { readAsData(sp.n, 8); sp.n += 8; }
    return true;
  }
  if (mn == M(POP)) {
    int r = reg64(i.op[0]);
    if (i.op[0].size != 64 || r == RSP) return false;
    if (sp.kind != Value::Stack) { if (r >= 0) s.reg[r] = {}; return true; }
    if (r >= 0) restore(sp.n, r);
    else { readAsData(sp.n, 8); if (auto a = stackAddress(i.op[0])) overwrite(*a, 8); }
    sp.n += 8;
    return true;
  }
  if (mn == M(LEAVE)) {
    if (s.reg[RBP].kind != Value::Stack) return false;
    sp = s.reg[RBP];
    restore(sp.n, RBP);
    sp.n += 8;
    return true;
  }
  if (mn == M(MOV)) {
    int d = reg64(i.op[0]), x = reg64(i.op[1]);
    if (d >= 0 && x >= 0) {
      s.reg[d] = s.reg[x].kind == Value::Stack ? s.reg[x] : Value{};
      return true;
    }
    if (d >= 0 && d != RSP && i.op[1].type == ZYDIS_OPERAND_TYPE_MEMORY)
      if (auto a = stackAddress(i.op[1])) { restore(*a, d); return true; }
    if (x >= 0 && x != RSP && i.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY)
      if (auto a = stackAddress(i.op[0])) { save(*a, x); return true; }
  }
  if (mn != M(LEA) && mn != M(NOP))
    for (int k = 0; k < i.d.operand_count_visible; k++) {
      auto& o = i.op[k];
      if (o.type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
      auto a = stackAddress(o);
      if (!a) continue;
      if (o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) readAsData(*a, o.size / 8);
      if (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) overwrite(*a, o.size / 8);
    }
  for (int k = 0; k < i.d.operand_count; k++) {
    auto& o = i.op[k];
    if (o.type != ZYDIS_OPERAND_TYPE_REGISTER || !(o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
    int g = gprIndex(o.reg.value);
    if (g < 0) continue;
    Value v;
    if (o.size == 64) {
      bool imm = i.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
      if (s.reg[g].kind == Value::Stack && imm && (mn == M(ADD) || mn == M(SUB)))
        v = {Value::Stack, s.reg[g].n + (mn == M(ADD) ? i.op[1].imm.value.s : -i.op[1].imm.value.s)};
      else if (mn == M(LEA)) { if (auto a = stackAddress(i.op[1])) v = {Value::Stack, *a}; }
    }
    s.reg[g] = v;
  }
  return true;
}

void Analysis::leave(const Unit& u, const State& s, std::optional<uint64_t> tail, RegSet& preserved, bool& ok, std::set<uint64_t>* toInline) const {
  if (s.reg[RSP] != Value{Value::Stack, 0}) {
    ok = false;
    if (tail && *tail != u.f->entry && toInline) toInline->insert(*tail);  // a split-off part of the function
    return;
  }
  if (!s.returnAddress) { ok = false; return; }
  for (int r = 0; r < 16; r++) if (r != RSP && s.reg[r] != Value{Value::Entry, r}) preserved &= ~gprBit(r);
}

// Finds the callee-saved registers that a function keeps, and in `frame`, if given, where it
// saves them. Returns false when the stack cannot be followed on some path. `toInline` gets
// the targets of jumps that leave with an open frame.
bool Analysis::forward(const Unit& u, RegSet& preserved, Frame* frame, std::set<uint64_t>* toInline) const {
  const Function& f = *u.f;
  const std::vector<uint64_t> starts(f.leaders.begin(), f.leaders.end());
  std::vector<std::optional<State>> in(starts.size());  // at the start of each block that something leads to
  WorkList work(starts.size());
  preserved = kAllRegs;
  // A failure may be reported from a state that is not final yet: the states only lose
  // knowledge, so what is wrong now stays wrong.
  bool ok = true, final = false;
  auto join = [&](uint64_t a, const State& s) {
    const auto it = std::lower_bound(starts.begin(), starts.end(), a);
    if (it == starts.end() || *it != a) throw std::logic_error("a jump inside a function leads to no block");
    const size_t b = size_t(it - starts.begin());
    if (!in[b]) in[b] = s; else if (!in[b]->meet(s)) return;
    work.insert(uint32_t(b));
  };
  State first;
  for (int r = 0; r < 16; r++) first.reg[r] = {Value::Entry, r};
  first.reg[RSP] = {Value::Stack, 0};
  join(f.entry, first);
  auto block = [&](size_t b) {
    const uint64_t start = starts[b];
    State s = *in[b];
    for (auto it = f.insns.find(start); it != f.insns.end();) {
      const Insn& i = it->second;
      if (i.addr != start && f.leaders.count(i.addr)) { if (!final) join(i.addr, s); return; }
      auto cat = i.d.meta.category;
      auto mn = i.d.mnemonic;
      if (cat == ZYDIS_CATEGORY_RET) {
        if (i.d.operand_count_visible) ok = false;
        leave(u, s, {}, preserved, ok, toInline);
        return;
      }
      if (cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR) {
        auto to = [&](uint64_t t) {
          if (inside(f, t)) { if (!final) join(t, s); return; }
          leave(u, s, t, preserved, ok, toInline);
          const Unit* g = known(t);
          preserved &= g ? g->preserved : opt.observeAll ? 0 : kCalleeSaved;
        };
        if (auto t = i.target()) to(*t);
        else {
          if (auto sw = f.switches.find(i.addr); sw != f.switches.end()) for (uint64_t t : sw->second) to(t);
          // An indirect jump that leaves the function is a tail call. With a
          // recognised switch that path is never taken.
          bool leaves = !f.switches.count(i.addr) || (f.openJumps.count(i.addr) && s.reg[RSP] == Value{Value::Stack, 0});
          if (leaves) { leave(u, s, {}, preserved, ok, toInline); preserved &= opt.observeAll ? 0 : kCalleeSaved; }
        }
        if (cat == ZYDIS_CATEGORY_COND_BR && f.insns.count(i.next()) && !final) join(i.next(), s);
        return;
      }
      if (mn == M(UD2) || mn == M(HLT) || mn == M(INT3)) return;
      if (!step(s, i, final ? frame : nullptr)) { ok = false; return; }
      if (auto pad = f.pads.find(i.addr); pad != f.pads.end() && pad->second && !final) {
        // The unwinder brings the callee-saved registers back, whatever the callee did.
        State e = s;
        for (int r = 0; r < 16; r++) if (r != RSP && !(kCalleeSaved & gprBit(r))) e.reg[r] = {};
        join(pad->second, e);
      }
      if (mn == M(CALL) && neverReturns(i)) return;
      it = f.insns.find(i.next());
    }
  };
  while (!work.empty() && ok) block(work.pop());
  if (!ok) return false;
  // One more pass over the stable result, so nothing from an intermediate state is kept.
  final = true;
  preserved = kAllRegs;
  if (frame) *frame = {};
  for (size_t b = 0; b < starts.size(); b++) if (in[b]) block(b);
  if (frame) frame->sort();
  preserved = (preserved & kCalleeSaved) | gprBit(RSP);
  return ok;
}

// ---- backward: which registers are needed

void Analysis::summarise(Unit& u) const {
  const Function& f = *u.f;
  Flow& flow = u.flow;
  using Kind = Flow::Kind;
  auto unitAt = [&](const Unit* g, std::optional<uint64_t> target) { return g ? g->index : target && find(*target) ? Flow::kOpaque : Flow::kNone; };

  // Not the lowest address: the stub that a function jumps to can lie below it and be part of it.
  if (auto first = f.insns.find(f.entry); first != f.insns.end()) {
    if (first->second.d.mnemonic == M(ENDBR64) && f.insns.size() == 2) ++first;
    if (first->second.d.mnemonic == M(JMP)) u.c.importSlot = first->second.slot();
  }
  for (auto& [at, i] : f.insns) {
    auto cat = i.d.meta.category;
    if (cat != ZYDIS_CATEGORY_UNCOND_BR && cat != ZYDIS_CATEGORY_COND_BR) continue;
    auto t = i.target();
    if (t && inside(f, *t)) continue;
    uint64_t slot = t ? 0 : i.slot();
    if (auto own = opt.ownSlots.find(slot); slot && own != opt.ownSlots.end()) t = own->second;
    if (auto import = opt.usesReturnAddress.find(slot); slot && import != opt.usesReturnAddress.end()) flow.tailsToReader |= import->second;
    else if (const Unit* g = t ? known(*t) : nullptr) flow.tails.push_back(g->index);
    else if (!f.switches.count(at) || f.openJumps.count(at)) flow.tailsToUnknown = true;
  }
  if (!f.error.empty()) return;

  std::vector<uint64_t> starts;  // of the blocks, from the last to the first
  for (auto l = f.leaders.rbegin(); l != f.leaders.rend(); ++l) if (f.insns.count(*l)) starts.push_back(*l);
  auto block = [&](uint64_t a) {
    auto b = std::lower_bound(starts.begin(), starts.end(), a, std::greater<>());
    return b == starts.end() || *b != a ? Flow::kNone : uint32_t(b - starts.begin());
  };
  const RegSet elided = u.c.proven ? u.frame.saved & ~u.frame.slotRead : 0;
  auto add = [&](const Flow::Step& s) { flow.steps.push_back(s); };
  auto next = [&](uint64_t a) { if (uint32_t b = block(a); b != Flow::kNone) add(Flow::Step::next(b)); };
  auto stops = [&](const Insn& i) { auto mn = i.d.mnemonic; return mn == M(UD2) || mn == M(HLT) || mn == M(INT3) || (mn == M(CALL) && neverReturns(i)); };
  std::vector<const Insn*> body;
  for (uint64_t start : starts) {
    body.clear();
    for (auto it = f.insns.find(start); it != f.insns.end(); it = f.insns.find(it->second.next())) {
      body.push_back(&it->second);
      auto cat = it->second.d.meta.category;
      if (cat == ZYDIS_CATEGORY_RET || cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR || stops(it->second)) break;
      if (f.leaders.count(it->second.next())) break;
    }
    const Insn& last = *body.back();
    auto cat = last.d.meta.category;
    size_t n = body.size() - 1;
    if (cat == ZYDIS_CATEGORY_RET) add(Flow::Step::returns());
    else if (cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR) {
      auto to = [&](uint64_t t) { if (inside(f, t)) next(t); else add(Flow::Step::leave(unitAt(known(t), t))); };
      if (auto t = last.target()) to(*t);
      else {
        if (auto sw = f.switches.find(last.addr); sw != f.switches.end()) for (uint64_t t : sw->second) to(t);
        if (!f.switches.count(last.addr) || f.openJumps.count(last.addr)) add(Flow::Step::leave(Flow::kNone));
        add(Flow::Step::effect(Kind::Plain, {.strong = effectOf(last).strong}));
      }
      if (cat == ZYDIS_CATEGORY_COND_BR) next(last.next());
    } else {
      if (!stops(last)) next(last.next());
      n++;
    }
    bool joined = false;  // the last step is one of plain instructions and takes more
    while (n-- > 0) {
      const Insn& i = *body[n];
      auto e = effectOf(i);
      if (i.d.mnemonic == M(CALL)) {
        auto pad = f.pads.find(i.addr);
        add(Flow::Step::call(e.strong | gprBit(RSP), unitAt(callee(i), i.target()), pad != f.pads.end() && pad->second ? block(pad->second) : Flow::kNone));
        joined = false;
        continue;
      }
      auto dropped = [&](int r) { return r >= 0 && (elided & gprBit(r)); };
      const int saved = Frame::find(u.frame.saves, i.addr), restored = Frame::find(u.frame.restores, i.addr);
      if (dropped(saved)) add(Flow::Step::effect(Kind::Save, e, saved));
      else if (dropped(restored)) add(Flow::Step::effect(Kind::Restore, e, restored));
      else if (joined) { flow.steps.back().prepend(e); continue; }
      else add(Flow::Step::effect(Kind::Plain, e));
      joined = flow.steps.back().kind() == Kind::Plain;
    }
    flow.blocks.push_back(uint32_t(flow.steps.size()));
  }
  flow.entry = block(f.entry);
  flow.steps.shrink_to_fit();
}

// The other registers that a function happens to leave alone, and the vector registers.
// Here every claim rests only on claims already established.
void Analysis::findPreserved() {
  const RegSet unknown = opt.observeAll ? 0 : kCalleeSaved;
  auto kept = [&](uint32_t unit) { return unit >= Flow::kOpaque ? unknown : units[unit].preserved; };
  WorkList work(units.size());
  for (auto& u : units) if (u.c.proven) work.insert(u.index);
  // What stays as it is between here and any return, if there is one.
  struct Kept {
    RegSet all = kAllRegs;
    bool returns = false;
    // Returns whether that changed anything.
    bool join(const Kept& k) {
      if (!k.returns) return false;
      const bool first = !std::exchange(returns, true);
      return shrink(all, k.all) || first;
    }
  };
  std::vector<Kept> at;
  while (!work.empty()) {
    Unit& u = units[work.pop()];
    const Flow& flow = u.flow;
    at.assign(flow.blocks.size(), {});
    for (bool again = true; again;) {
      again = false;
      const Flow::Step* s = flow.steps.data();
      for (size_t b = 0; b < flow.blocks.size(); b++) {
        Kept now;
        auto change = [&](RegSet r) { if (now.returns) now.all &= ~r; };
        for (auto* end = flow.steps.data() + flow.blocks[b]; s != end; s++) {
          switch (s->kind()) {
            case Flow::Kind::Return: now.join({kAllRegs, true}); break;
            case Flow::Kind::Next: now.join(at[s->block()]); break;
            case Flow::Kind::Leave: now.join({kept(s->unit()), true}); break;
            case Flow::Kind::Call:
              change(~kept(s->unit()));
              // The unwinder brings only the callee-saved registers back.
              if (s->block() != Flow::kNone) now.join({at[s->block()].all & kCalleeSaved, at[s->block()].returns});
              break;
            case Flow::Kind::Plain: case Flow::Kind::Save: case Flow::Kind::Restore: change(s->effect().def); break;
          }
        }
        again |= at[b].join(now);
      }
    }
    if (!grow(u.preserved, at[flow.entry].all & ~kCalleeSaved)) continue;
    for (uint32_t c : u.callers) work.insert(c);
  }
}

// Functions written in assembly return values in any register, compilers do that only in
// those of the convention. Which kind of function it is shows in what it calls: where a
// call to unknown code may have been the last to touch a register, its caller cannot
// make sense of it. Such a register is no result, even if some caller seems to read it.
// That happens with variables that are set and used only under the same condition.
void Analysis::findJunk() {
  if (opt.observeAll) return;
  constexpr RegSet kConvention = kReturnRegs | kCalleeSaved;
  WorkList work = everything();
  while (!work.empty()) {
    Unit& u = units[work.pop()];
    const Flow& flow = u.flow;
    // Registers that no instruction writes between here and some return.
    std::vector<RegSet> at(flow.blocks.size());
    RegSet junk = u.junk;
    auto call = [&](uint32_t unit, RegSet left) {
      if (unit == Flow::kOpaque) return left & kCalleeSaved;
      if (unit == Flow::kNone) { junk |= left & ~kConvention; return left & kCalleeSaved; }
      junk |= left & units[unit].junk;
      return left & units[unit].preserved;
    };
    for (bool again = true; again;) {
      again = false;
      const Flow::Step* s = flow.steps.data();
      for (size_t b = 0; b < flow.blocks.size(); b++) {
        RegSet left = 0;
        for (auto* end = flow.steps.data() + flow.blocks[b]; s != end; s++) {
          switch (s->kind()) {
            case Flow::Kind::Return: left = kAllRegs; break;
            case Flow::Kind::Next: left |= at[s->block()]; break;
            case Flow::Kind::Leave: left |= call(s->unit(), kAllRegs); break;
            case Flow::Kind::Call:
              left = call(s->unit(), left);
              if (s->block() != Flow::kNone) junk |= at[s->block()] & ~kConvention;  // the unwinder came by
              break;
            case Flow::Kind::Plain: case Flow::Kind::Save: case Flow::Kind::Restore: left &= ~s->effect().def; break;
          }
        }
        again |= grow(at[b], left);
      }
    }
    if (!grow(u.junk, junk)) continue;
    for (uint32_t c : u.callers) work.insert(c);
  }
}

void Analysis::liveness(Unit& u, std::vector<uint32_t>& changed, bool& selfChanged) {
  const Flow& flow = u.flow;
  struct Live { RegSet strong = 0, weak = 0; };
  RegSet out = u.demand & ~(u.preserved | u.junk);
  RegSet elide = u.c.proven ? u.frame.saved & ~u.frame.slotRead : 0;
  std::vector<Live> at(flow.blocks.size());

  auto merge = [](Live& a, const Live& b) {  // returns whether that changed anything
    const bool strong = grow(a.strong, b.strong), weak = grow(a.weak, b.weak);
    return strong || weak;
  };
  auto callTo = [&](uint32_t unit, Live after, bool tail) {
    if (unit >= Flow::kOpaque && opt.observeAll) return Live{kAllRegs, 0};
    if (unit >= Flow::kOpaque) {
      after.strong = (after.strong & kCalleeSaved) | gprBit(RSP);
      after.weak = (after.weak & kCalleeSaved) | kArgumentRegs;
      return after;
    }
    RegSet want = tail ? out : after.strong | (after.weak & kReturnRegs);
    Unit& to = units[unit];
    if (grow(to.demand, want)) changed.push_back(unit);
    // Unknown callers leave anything in the registers that are neither arguments nor
    // saved by callees. A function that also works for them does not need these.
    RegSet given = to.c.addressTaken && !opt.observeAll ? kArgumentRegs | kCalleeSaved : kAllRegs;
    // An argument that nobody set is not an argument: variadic functions store
    // all of them. So these uses do not oblige an earlier callee to return them.
    after.strong = (after.strong & to.preserved) | (to.inStrong & given & ~kArgumentRegs);
    after.weak = (after.weak & to.preserved) | (to.inWeak & given) | (to.inStrong & kArgumentRegs);
    return after;
  };
  auto pass = [&](RegSet& spoiled) {
    for (bool again = true; again;) {
      again = false;
      const Flow::Step* s = flow.steps.data();
      for (size_t b = 0; b < flow.blocks.size(); b++) {
        Live live;
        for (auto* end = flow.steps.data() + flow.blocks[b]; s != end; s++) {
          RegEffect e;
          switch (s->kind()) {
            case Flow::Kind::Return: live.strong = out; continue;
            case Flow::Kind::Next: merge(live, at[s->block()]); continue;
            case Flow::Kind::Leave: merge(live, callTo(s->unit(), Live{out, 0}, true)); continue;
            case Flow::Kind::Call:
              live = callTo(s->unit(), live, false);
              if (s->block() != Flow::kNone) merge(live, {at[s->block()].strong & kCalleeSaved, at[s->block()].weak & kCalleeSaved});
              live.strong |= s->used();
              continue;
            case Flow::Kind::Restore:
              e = s->effect();
              if (elide & (live.strong | live.weak) & gprBit(s->reg())) spoiled |= gprBit(s->reg());
              break;
            case Flow::Kind::Save:
              e = s->effect();
              if (elide & gprBit(s->reg())) { e.strong &= ~gprBit(s->reg()); e.weak &= ~gprBit(s->reg()); }
              break;
            case Flow::Kind::Plain: e = s->effect(); break;
          }
          live.strong = (live.strong & ~e.def) | e.strong;
          live.weak = (live.weak & ~e.def) | e.weak;
        }
        again |= merge(at[b], live);
      }
    }
  };
  // A saved register can only be dropped from the frame if its restored value
  // is not used inside this function either.
  for (;;) {
    RegSet spoiled = 0;
    pass(spoiled);
    if (!spoiled) break;
    shrink(elide, ~spoiled);
    at.assign(at.size(), {});
  }
  Live entry{u.inStrong, u.inWeak};
  // Every save must have been dropped or kept as a whole; a save through rbp or
  // rsp arithmetic still needs the frame itself.
  selfChanged = merge(entry, at[flow.entry]);
  u.inStrong = entry.strong;
  u.inWeak = entry.weak;
  u.elide = elide;
  u.c.out = out;
}

// Starts from the System V rule that calls keep the callee-saved registers and withdraws
// it wherever a function breaks it. This is sound for recursion too: a return can only
// rely on calls that finished before it.
void Analysis::findStackUse() {
  struct Found {
    bool ok = false;
    RegSet preserved = 0;
    std::set<uint64_t> parts;   // all that belong to the function, if there are new ones
    std::optional<Function> f;  // the function with them
  };
  // Each round of a function finds new parts, takes promises back, or is its last until a
  // callee changes: a contract is only ever given up, promised registers only become fewer,
  // and parts only get more, in kMaxRounds rounds at most since each adds one or more.
  constexpr size_t kMaxRounds = 64;
  WorkList proven(units.size());
  for (auto& u : units) if (u.c.proven) proven.insert(u.index);
  settle(proven, [&](Unit& u) {
    Found found;
    if (!u.c.proven) return found;
    std::set<uint64_t> toInline;
    found.ok = forward(u, found.preserved, nullptr, &toInline);
    if (found.ok || toInline.empty()) return found;
    if (auto old = inlined.find(u.f->entry); old != inlined.end()) found.parts = old->second;
    const size_t n = found.parts.size();
    if (n >= kMaxRounds) return found;
    found.parts.insert(toInline.begin(), toInline.end());
    if (found.parts.size() == n) return found;
    found.f = buildCfg(img, u.f->entry, found.parts);
    found.f->pack();
    return found;
  }, [&](Unit& u, Found& found, auto& work) {
    if (!u.c.proven) return;
    const uint64_t a = u.f->entry;
    if (found.f) {
      inlined[a] = std::move(found.parts);
      *u.f = std::move(*found.f);
      link(u);
      if (u.f->error.empty()) { work.insert(u.index); return; }
    }
    if (!found.ok) u.c.proven = false;
    if (shrink(u.preserved, found.preserved) || !found.ok) for (uint32_t c : u.callers) work.insert(c);
  });
}

void Analysis::link(const Unit& u) {
  for (uint64_t t : u.f->callees) {
    Unit* to = find(t);
    if (!to) continue;
    to->c.called = true;
    auto& callers = to->callers;
    auto at = callers.empty() || callers.back() < u.index ? callers.end() : std::lower_bound(callers.begin(), callers.end(), u.index);
    if (at == callers.end() || *at != u.index) callers.insert(at, u.index);
  }
}

Contracts Analysis::run() {
  if (fns.size() >= Flow::kOpaque) throw std::runtime_error("too many functions");
  units.resize(fns.size());
  entries.reserve(fns.size());
  for (auto& [a, f] : fns) {
    auto& u = units[entries.size()];
    u.f = &f;
    u.c.proven = !unsupported.count(a) && f.error.empty() && !opt.specials.replaced.count(a);
    u.index = uint32_t(entries.size());
    entries.push_back(a);
  }
  for (auto& u : units) link(u);
  findAddressTaken();
  findNoReturn();

  findStackUse();
  // Now every function can be looked at by itself.
  std::atomic<bool> stable{true};
  parallel(opt.jobs, units.size(), [&](size_t n) {
    Unit& u = units[n];
    Unpacked open(*u.f, img);
    RegSet same;
    if (u.c.proven && (!forward(u, same, &u.frame, nullptr) || u.preserved & ~same)) stable = false;
    u.c.usesReturnAddress = u.frame.usesReturnAddress;
    summarise(u);
  });
  if (!stable) throw std::logic_error("contract analysis is not stable");
  findPreserved();

  // Split-off parts look like broken functions of their own. Once they belong to
  // the functions that jump to them, nobody else needs them.
  std::vector<char> alive(units.size());
  std::vector<uint32_t> work;
  auto visit = [&](const Unit& u) { if (!std::exchange(alive[u.index], 1)) work.push_back(u.index); };
  for (auto& u : units) if (u.c.proven || u.taken) visit(u);
  while (!work.empty()) {
    const Unit& u = units[work.back()];
    work.pop_back();
    for (uint64_t t : u.f->callees) if (const Unit* to = find(t)) visit(*to);
  }
  for (auto& u : units) { u.callers.clear(); u.c.called = false; }
  for (auto& u : units) if (alive[u.index]) link(u);

  findJunk();

  RegSet outside = opt.observeAll ? kAllRegs : kReturnRegs | kCalleeSaved;
  for (auto& u : units) if (u.taken) { u.c.addressTaken = true; u.demand = outside; }
  // A function without a contract still shows what it reads after its calls,
  // unless not even its code could be followed.
  for (auto& u : units) {
    if (!alive[u.index] || u.c.proven) continue;
    u.preserved = 0;
    u.demand = outside;
    if (!u.f->error.empty()) for (uint64_t t : u.f->callees) if (Unit* to = find(t); to && to->c.proven) to->demand = kAllRegs;
  }
  std::deque<uint32_t> queue;
  std::vector<char> queued(units.size());
  auto push = [&](uint32_t n) { if (alive[n] && units[n].f->error.empty() && !std::exchange(queued[n], 1)) queue.push_back(n); };
  for (size_t n = units.size(); n-- > 0;) push(uint32_t(n));
  std::vector<uint32_t> callees;
  while (!queue.empty()) {
    const uint32_t n = queue.front();
    queue.pop_front();
    queued[n] = 0;
    callees.clear();
    bool self = false;
    liveness(units[n], callees, self);
    if (self) for (uint32_t c : units[n].callers) push(c);
    for (uint32_t c : callees) push(c);
  }
  Contracts out;
  out.specials = opt.specials;
  out.joined = std::move(inlined);
  for (auto& u : units) if (u.c.addressTaken && u.c.usesReturnAddress) out.returnAddressMatters = true;
  // A return address is only written for functions that look at it, directly or
  // through a tail jump.
  for (bool again = true; again;) {
    again = false;
    for (auto& u : units) {
      if (!u.c.proven || u.c.usesReturnAddress) continue;
      bool uses = u.flow.tailsToReader || (u.flow.tailsToUnknown && out.returnAddressMatters);
      for (uint32_t t : u.flow.tails) uses |= units[t].c.usesReturnAddress;
      if (!uses) continue;
      u.c.usesReturnAddress = again = true;
      if (u.c.addressTaken) out.returnAddressMatters = true;
    }
  }
  for (auto& u : units) {
    u.c.in = u.inStrong | u.inWeak;
    u.c.writes = kAllRegs & ~u.preserved;
    for (auto* list : {&u.frame.saves, &u.frame.restores}) for (auto& [at, r] : *list) if (u.elide & gprBit(r)) u.c.elided.insert(at);
    out.functions.emplace_hint(out.functions.end(), u.f->entry, std::move(u.c));
  }
  return out;
}

}  // namespace

RegEffect effectOf(const Insn& i) {
  RegEffect e;
  auto mn = i.d.mnemonic;
  auto cat = i.d.meta.category;
  bool same = i.d.operand_count_visible >= 2 && i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && i.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER && i.op[0].reg.value == i.op[1].reg.value;
  bool constant = same && (mn == M(XOR) || mn == M(PXOR) || mn == M(XORPS) || mn == M(XORPD) || mn == M(PCMPEQB) || mn == M(PCMPEQW) || mn == M(PCMPEQD) || mn == M(SBB));
  bool keeps = cat == ZYDIS_CATEGORY_CMOV || mn == M(BSF) || mn == M(BSR) || mn == M(CMPXCHG);
  bool upper = false;  // writes only part of the vector register
  if (mn == M(SYSCALL)) {
    e.strong = i.startsThread ? kGeneralRegs : gprBit(0) | gprBit(RSP);
    e.weak = gprBit(7) | gprBit(6) | gprBit(2) | gprBit(10) | gprBit(8) | gprBit(9);
    e.def = gprBit(0) | gprBit(1) | gprBit(11);
    return e;
  }
  if (mn == M(RDSSPD) || mn == M(RDSSPQ)) return e;
  if (mn == M(FXSAVE) || mn == M(FXSAVE64)) e.strong |= kVectorRegs;
  if (mn == M(FXRSTOR) || mn == M(FXRSTOR64)) e.def |= kVectorRegs;
  switch (mn) {
    case M(CVTSI2SS): case M(CVTSI2SD): case M(CVTSS2SD): case M(CVTSD2SS): case M(SQRTSS): case M(SQRTSD): case M(MOVLPS): case M(MOVLPD):
    case M(MOVHPS): case M(MOVHPD): case M(MOVHLPS): case M(MOVLHPS): case M(PINSRW):
    case M(ROUNDSS): case M(ROUNDSD): case M(RCPSS): case M(RSQRTSS): upper = true; break;
    case M(MOVSS): case M(MOVSD): upper = cat != ZYDIS_CATEGORY_STRINGOP && i.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER; break;
    default: break;
  }
  for (int k = 0; k < i.d.operand_count; k++) {
    auto& o = i.op[k];
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
      if (mn != M(NOP)) e.strong |= bitOf(o.mem.base) | (o.mem.index == ZYDIS_REGISTER_NONE ? 0 : bitOf(o.mem.index));
      continue;
    }
    if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) continue;
    RegSet r = bitOf(o.reg.value);
    if (!r) continue;
    // Compilers also push arbitrary registers just to align the stack, and leave
    // anything in the part of a vector register that they do not write.
    if ((o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) && !constant) ((mn == M(PUSH) || upper) && k == 0 ? e.weak : e.strong) |= r;
    if (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) {
      e.def |= r;
      if (keeps) e.strong |= r;
      else if (o.size < 32 || (upper && k == 0)) e.weak |= r;
    }
  }
  return e;
}

Contracts deriveContracts(const ElfImage& img, std::map<uint64_t, Function>& fns, const std::set<uint64_t>& unsupported, const ContractOptions& o) {
  return Analysis(img, fns, unsupported, o).run();
}

}  // namespace monarch
