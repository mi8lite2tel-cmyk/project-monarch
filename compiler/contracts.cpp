#include "contracts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

#include "parallel.h"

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

struct State {
  std::array<Value, 16> reg;
  std::map<int64_t, int> slot;  // stack offset -> register whose entry value is stored there
  bool returnAddress = true;    // slot 0 still holds the return address
  bool operator==(const State&) const = default;
};

// What a function does with registers, as liveness() needs it: far smaller than
// its instructions, and read many times. Each block lists its steps from the
// end to the start.
struct Flow {
  static constexpr uint32_t kNone = ~0u;
  static constexpr uint32_t kOpaque = kNone - 1;  // a function of this file without a contract
  enum class Kind : uint8_t {
    Plain,    // registers used, perhaps used, and written by instructions in a row
    Save,     // the same for one instruction that saves register `reg` in the frame
    Restore,  // or loads it back
    Call,     // `used` by the call, `unit` that is called, `block` that handles its exceptions
    Next,     // goes on in `block`
    Leave,    // jumps to `unit`
    Return,
  };
  struct Step {
    RegSet used = 0;
    union { RegSet weak = 0; uint32_t unit; };
    union { RegSet def = 0; uint32_t block; };
    Kind kind = Kind::Plain;
    uint8_t reg = 0;
  };
  std::vector<Step> steps;
  std::vector<uint32_t> blocks;  // where the steps of each block end, blocks from the last to the first
  uint32_t entry = 0;
  std::vector<uint32_t> tails;   // units that jumps lead to
  bool tailsToUnknown = false;   // jumps to code without a contract
  bool tailsToReader = false;    // jumps to another file, to a function that looks at its return address
};

struct Unit {
  Function* f = nullptr;                   // packed, except while a thread looks at it
  uint32_t index = 0;                      // in Analysis::byIndex
  Flow flow;
  Contract c;
  RegSet preserved = kCalleeSaved;         // see run() and findPreserved()
  RegSet inStrong = 0, inWeak = 0;         // grow until stable
  RegSet demand = 0;                       // registers callers look at after the call
  RegSet junk = 0;                         // registers that hold anything after the call, see findJunk()
  std::set<uint64_t> callers;
  std::map<uint64_t, int> saves, restores; // instruction -> register
  RegSet saved = 0, slotRead = 0;          // registers saved; registers whose saved copy is also read as data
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
    auto it = units.find(a);
    return it != units.end() && it->second.c.proven ? &it->second : nullptr;
  }
  void link(uint64_t function);  // tells the callees who calls them
  void findAddressTaken();
  bool neverReturns(const Insn& call) const {
    auto it = call.target() ? units.find(*call.target()) : units.end();
    return it != units.end() && !it->second.returns;
  }
  // Looks at the functions in `work` with several threads, and at those that this adds,
  // until none is left. look(unit) changes nothing that others see. use(unit, found, work)
  // does, for one function after the other. What is found in one batch counts from the next
  // one on, and batches have a fixed size: so the number of threads does not matter.
  template <class Look, class Use> void settle(std::set<uint64_t> work, Look&& look, Use&& use);
  bool canReturn(const Unit& u) const;
  void findNoReturn();
  void findStackUse();
  bool forward(Unit& u, bool record, RegSet& preserved, std::set<uint64_t>* toInline) const;
  bool step(Unit& u, State& s, const Insn& i, bool record) const;
  void leave(const Unit& u, const State& s, std::optional<uint64_t> tailTarget, RegSet& preserved, bool& ok, std::set<uint64_t>* toInline) const;
  void summarise(Unit& u) const;
  void findPreserved();
  void findJunk();
  void liveness(Unit& u, std::set<uint64_t>& changedCallees, bool& selfChanged);

  const ElfImage& img;
  std::map<uint64_t, Function>& fns;
  const std::set<uint64_t>& unsupported;
  const ContractOptions& opt;
  std::map<uint64_t, Unit> units;
  std::vector<Unit*> byIndex;
  std::set<uint64_t> taken;
  std::map<uint64_t, std::set<uint64_t>> inlined;  // function -> split-off parts of it
};

template <class Look, class Use> void Analysis::settle(std::set<uint64_t> work, Look&& look, Use&& use) {
  constexpr size_t kBatch = 4096;
  while (!work.empty()) {
    auto end = work.begin();
    std::vector<Unit*> batch;
    for (; end != work.end() && batch.size() < kBatch; ++end) batch.push_back(&units.at(*end));
    work.erase(work.begin(), end);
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
  auto mark = [&](uint64_t a) { if (units.count(a)) taken.insert(a); };
  for (auto& r : img.relocations) mark(r.addend);
  for (uint64_t a : img.exported) mark(a);
  std::set<uint64_t> all;
  for (auto& [a, u] : units) all.insert(a);
  settle(all, [&](Unit& u) {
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
    if (f.insns.count(t)) { work.push_back(t); return false; }
    auto g = units.find(t);
    return g == units.end() || g->second.returns;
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
  std::set<uint64_t> all;
  for (auto& [a, u] : units) all.insert(a);
  settle(all, [&](Unit& u) { return char(!u.returns || canReturn(u)); }, [&](Unit& u, char same, auto& work) {
    if (same) return;
    u.returns = false;
    work.insert(u.callers.begin(), u.callers.end());
  });
}

// ---- forward: which registers come back unchanged

bool Analysis::step(Unit& u, State& s, const Insn& i, bool record) const {
  auto mn = i.d.mnemonic;
  auto stackAddress = [&](const Operand& o) -> std::optional<int64_t> {
    if (o.mem.segment == ZYDIS_REGISTER_FS || o.mem.segment == ZYDIS_REGISTER_GS || o.mem.index != ZYDIS_REGISTER_NONE) return {};
    int g = gprIndex(o.mem.base);
    if (g < 0 || s.reg[g].kind != Value::Stack) return {};
    return s.reg[g].n + o.mem.disp.value;
  };
  auto overwrite = [&](int64_t at, int64_t size) {
    for (auto it = s.slot.lower_bound(at - 7); it != s.slot.end() && it->first < at + size;) it = s.slot.erase(it);
    if (at < 8 && at + size > 0) s.returnAddress = false;
  };
  auto readAsData = [&](int64_t at, int64_t size) {
    if (!record) return;
    for (auto it = s.slot.lower_bound(at - 7); it != s.slot.end() && it->first < at + size; ++it) u.slotRead |= gprBit(it->second);
    if (at < 8 && at + size > 0) u.c.usesReturnAddress = true;
  };
  auto save = [&](int64_t at, int r) {
    overwrite(at, 8);
    // Only callee-saved registers. Argument registers are also stored on entry,
    // by variadic functions, and those copies are read through a pointer.
    if ((kCalleeSaved & gprBit(r)) && s.reg[r] == Value{Value::Entry, r}) {
      s.slot[at] = r;
      if (record) { u.saves[i.addr] = r; u.saved |= gprBit(r); }
    }
  };
  // Loads a slot into r; true when that puts back the value r had on entry.
  auto restore = [&](int64_t at, int r) {
    auto it = s.slot.find(at);
    if (it != s.slot.end() && it->second == r) {
      s.reg[r] = {Value::Entry, r};
      if (record) u.restores[i.addr] = r;
      return;
    }
    readAsData(at, 8);
    s.reg[r] = {};
  };
  auto reg64 = [](const Operand& o) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.size == 64 ? gprIndex(o.reg.value) : -1; };
  Value& sp = s.reg[RSP];

  if (mn == M(CALL)) {
    if (sp.kind == Value::Stack) s.slot.erase(s.slot.begin(), s.slot.lower_bound(sp.n));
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

// Finds the callee-saved registers that a function keeps, and, to `record`, where it saves
// them. Returns false when the stack cannot be followed on some path.
bool Analysis::forward(Unit& u, bool record, RegSet& preserved, std::set<uint64_t>* toInline) const {
  const Function& f = *u.f;
  std::map<uint64_t, State> in;
  State first;
  for (int r = 0; r < 16; r++) first.reg[r] = {Value::Entry, r};
  first.reg[RSP] = {Value::Stack, 0};
  in[f.entry] = first;
  std::set<uint64_t> work{f.entry};
  preserved = ~0u;
  bool ok = true, final = false;
  auto join = [&](uint64_t a, const State& s) {
    auto [it, fresh] = in.try_emplace(a, s);
    if (fresh) { work.insert(a); return; }
    State m = it->second;
    for (int r = 0; r < 16; r++) if (m.reg[r] != s.reg[r]) m.reg[r] = {};
    std::erase_if(m.slot, [&](auto& e) { auto o = s.slot.find(e.first); return o == s.slot.end() || o->second != e.second; });
    m.returnAddress &= s.returnAddress;
    if (m == it->second) return;
    it->second = std::move(m);
    work.insert(a);
  };
  auto block = [&](uint64_t start) {
    State s = in[start];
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
          if (f.insns.count(t)) { if (!final) join(t, s); return; }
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
      if (!step(u, s, i, final && record)) { ok = false; return; }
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
  while (!work.empty() && ok) {
    uint64_t a = *work.begin();
    work.erase(work.begin());
    block(a);
  }
  if (!ok) return false;
  // One more pass over the stable result, so nothing from an intermediate state is kept.
  final = true;
  preserved = ~0u;
  if (record) { u.saves.clear(); u.restores.clear(); u.saved = u.slotRead = 0; }
  for (auto& [a, s] : in) block(a);
  preserved = (preserved & kCalleeSaved) | gprBit(RSP);
  return ok;
}

// ---- backward: which registers are needed

void Analysis::summarise(Unit& u) const {
  const Function& f = *u.f;
  Flow& flow = u.flow;
  using Kind = Flow::Kind;
  auto unitAt = [&](const Unit* g, std::optional<uint64_t> target) { return g ? g->index : target && units.count(*target) ? Flow::kOpaque : Flow::kNone; };

  if (auto first = f.insns.begin(); first != f.insns.end()) {
    if (first->second.d.mnemonic == M(ENDBR64) && f.insns.size() == 2) ++first;
    if (first->second.d.mnemonic == M(JMP)) u.c.importSlot = first->second.slot();
  }
  for (auto& [at, i] : f.insns) {
    auto cat = i.d.meta.category;
    if (cat != ZYDIS_CATEGORY_UNCOND_BR && cat != ZYDIS_CATEGORY_COND_BR) continue;
    auto t = i.target();
    if (t && f.insns.count(*t)) continue;
    uint64_t slot = t ? 0 : i.slot();
    if (auto own = opt.ownSlots.find(slot); slot && own != opt.ownSlots.end()) t = own->second;
    if (auto import = opt.usesReturnAddress.find(slot); slot && import != opt.usesReturnAddress.end()) flow.tailsToReader |= import->second;
    else if (const Unit* g = t ? known(*t) : nullptr) flow.tails.push_back(g->index);
    else if (!f.switches.count(at) || f.openJumps.count(at)) flow.tailsToUnknown = true;
  }
  if (!f.error.empty()) return;

  std::map<uint64_t, uint32_t> blockAt;
  for (auto l = f.leaders.rbegin(); l != f.leaders.rend(); ++l) if (f.insns.count(*l)) blockAt.emplace(*l, uint32_t(blockAt.size()));
  auto block = [&](uint64_t a) { auto b = blockAt.find(a); return b == blockAt.end() ? Flow::kNone : b->second; };
  const RegSet elided = u.c.proven ? u.saved & ~u.slotRead : 0;
  auto add = [&](Kind kind) -> Flow::Step& { flow.steps.emplace_back().kind = kind; return flow.steps.back(); };
  auto next = [&](uint64_t a) { if (uint32_t b = block(a); b != Flow::kNone) add(Kind::Next).block = b; };
  auto stops = [&](const Insn& i) { auto mn = i.d.mnemonic; return mn == M(UD2) || mn == M(HLT) || mn == M(INT3) || (mn == M(CALL) && neverReturns(i)); };
  std::vector<const Insn*> body;
  for (auto l = f.leaders.rbegin(); l != f.leaders.rend(); ++l) {
    body.clear();
    for (auto it = f.insns.find(*l); it != f.insns.end(); it = f.insns.find(it->second.next())) {
      body.push_back(&it->second);
      auto cat = it->second.d.meta.category;
      if (cat == ZYDIS_CATEGORY_RET || cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR || stops(it->second)) break;
      if (f.leaders.count(it->second.next())) break;
    }
    if (body.empty()) continue;
    const Insn& last = *body.back();
    auto cat = last.d.meta.category;
    size_t n = body.size() - 1;
    if (cat == ZYDIS_CATEGORY_RET) add(Kind::Return);
    else if (cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR) {
      auto to = [&](uint64_t t) { if (f.insns.count(t)) next(t); else add(Kind::Leave).unit = unitAt(known(t), t); };
      if (auto t = last.target()) to(*t);
      else {
        if (auto sw = f.switches.find(last.addr); sw != f.switches.end()) for (uint64_t t : sw->second) to(t);
        if (!f.switches.count(last.addr) || f.openJumps.count(last.addr)) add(Kind::Leave).unit = Flow::kNone;
        add(Kind::Plain).used = effectOf(last).strong;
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
        auto& s = add(Kind::Call);
        s.used = e.strong | gprBit(RSP);
        s.unit = unitAt(callee(i), i.target());
        s.block = pad != f.pads.end() && pad->second ? block(pad->second) : Flow::kNone;
        joined = false;
        continue;
      }
      auto save = u.saves.find(i.addr), restore = u.restores.find(i.addr);
      int saved = save != u.saves.end() && (elided & gprBit(save->second)) ? save->second : -1;
      int restored = restore != u.restores.end() && (elided & gprBit(restore->second)) ? restore->second : -1;
      if (saved < 0 && restored < 0 && joined) {
        auto& s = flow.steps.back();
        s.used = (s.used & ~e.def) | e.strong;
        s.weak = (s.weak & ~e.def) | e.weak;
        s.def |= e.def;
        continue;
      }
      auto& s = add(saved >= 0 ? Kind::Save : restored >= 0 ? Kind::Restore : Kind::Plain);
      s.used = e.strong;
      s.weak = e.weak;
      s.def = e.def;
      s.reg = uint8_t(std::max({saved, restored, 0}));
      joined = s.kind == Kind::Plain;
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
  auto kept = [&](uint32_t unit) { return unit >= Flow::kOpaque ? unknown : byIndex[unit]->preserved; };
  std::set<uint32_t> work;
  for (Unit* u : byIndex) if (u->c.proven) work.insert(u->index);
  // What stays as it is between here and any return, if there is one.
  struct Kept {
    RegSet all = ~0u;
    bool returns = false;
    bool operator==(const Kept&) const = default;
    void join(const Kept& k) { if (k.returns) { all &= k.all; returns = true; } }
  };
  std::vector<Kept> at;
  while (!work.empty()) {
    Unit& u = *byIndex[*work.begin()];
    work.erase(work.begin());
    const Flow& flow = u.flow;
    at.assign(flow.blocks.size(), {});
    for (bool again = true; again;) {
      again = false;
      const Flow::Step* s = flow.steps.data();
      for (size_t b = 0; b < flow.blocks.size(); b++) {
        Kept now;
        auto change = [&](RegSet r) { if (now.returns) now.all &= ~r; };
        for (auto* end = flow.steps.data() + flow.blocks[b]; s != end; s++) {
          switch (s->kind) {
            case Flow::Kind::Return: now.join({~0u, true}); break;
            case Flow::Kind::Next: now.join(at[s->block]); break;
            case Flow::Kind::Leave: now.join({kept(s->unit), true}); break;
            case Flow::Kind::Call:
              change(~kept(s->unit));
              // The unwinder brings only the callee-saved registers back.
              if (s->block != Flow::kNone) now.join({at[s->block].all & kCalleeSaved, at[s->block].returns});
              break;
            default: change(s->def);
          }
        }
        if (!(now == at[b])) { at[b] = now; again = true; }
      }
    }
    const RegSet now = u.preserved | (at[flow.entry].all & ~kCalleeSaved);
    if (now == u.preserved) continue;
    u.preserved = now;
    for (uint64_t c : u.callers) work.insert(units.at(c).index);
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
  std::set<uint32_t> work;
  for (Unit* u : byIndex) work.insert(u->index);
  while (!work.empty()) {
    Unit& u = *byIndex[*work.begin()];
    work.erase(work.begin());
    const Flow& flow = u.flow;
    // Registers that no instruction writes between here and some return.
    std::vector<RegSet> at(flow.blocks.size());
    RegSet junk = u.junk;
    auto call = [&](uint32_t unit, RegSet left) {
      if (unit == Flow::kOpaque) return left & kCalleeSaved;
      if (unit == Flow::kNone) { junk |= left & ~kConvention; return left & kCalleeSaved; }
      junk |= left & byIndex[unit]->junk;
      return left & byIndex[unit]->preserved;
    };
    for (bool again = true; again;) {
      again = false;
      const Flow::Step* s = flow.steps.data();
      for (size_t b = 0; b < flow.blocks.size(); b++) {
        RegSet left = 0;
        for (auto* end = flow.steps.data() + flow.blocks[b]; s != end; s++) {
          switch (s->kind) {
            case Flow::Kind::Return: left = ~0u; break;
            case Flow::Kind::Next: left |= at[s->block]; break;
            case Flow::Kind::Leave: left |= call(s->unit, ~0u); break;
            case Flow::Kind::Call:
              left = call(s->unit, left);
              if (s->block != Flow::kNone) junk |= at[s->block] & ~kConvention;  // the unwinder came by
              break;
            default: left &= ~s->def;
          }
        }
        if (left & ~at[b]) { at[b] |= left; again = true; }
      }
    }
    if (junk == u.junk) continue;
    u.junk = junk;
    for (uint64_t c : u.callers) work.insert(units.at(c).index);
  }
}

void Analysis::liveness(Unit& u, std::set<uint64_t>& changed, bool& selfChanged) {
  const Flow& flow = u.flow;
  struct Live { RegSet strong = 0, weak = 0; bool operator==(const Live&) const = default; };
  RegSet out = u.demand & ~(u.preserved | u.junk);
  RegSet elide = u.c.proven ? u.saved & ~u.slotRead : 0;
  std::vector<Live> at(flow.blocks.size());

  auto merge = [](Live& a, const Live& b) { a.strong |= b.strong; a.weak |= b.weak; };
  auto callTo = [&](uint32_t unit, Live after, bool tail) {
    if (unit >= Flow::kOpaque && opt.observeAll) return Live{~0u, 0};
    if (unit >= Flow::kOpaque) {
      after.strong = (after.strong & kCalleeSaved) | gprBit(RSP);
      after.weak = (after.weak & kCalleeSaved) | kArgumentRegs;
      return after;
    }
    RegSet want = tail ? out : after.strong | (after.weak & kReturnRegs);
    Unit& to = *byIndex[unit];
    if (want & ~to.demand) { to.demand |= want; changed.insert(to.f->entry); }
    // Unknown callers leave anything in the registers that are neither arguments nor
    // saved by callees. A function that also works for them does not need these.
    RegSet given = to.c.addressTaken && !opt.observeAll ? kArgumentRegs | kCalleeSaved : ~0u;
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
          RegSet used = s->used, weak = s->weak;
          switch (s->kind) {
            case Flow::Kind::Return: live.strong = out; continue;
            case Flow::Kind::Next: merge(live, at[s->block]); continue;
            case Flow::Kind::Leave: merge(live, callTo(s->unit, Live{out, 0}, true)); continue;
            case Flow::Kind::Call:
              live = callTo(s->unit, live, false);
              if (s->block != Flow::kNone) merge(live, {at[s->block].strong & kCalleeSaved, at[s->block].weak & kCalleeSaved});
              live.strong |= used;
              continue;
            case Flow::Kind::Restore: if (elide & (live.strong | live.weak) & gprBit(s->reg)) spoiled |= gprBit(s->reg); break;
            case Flow::Kind::Save: if (elide & gprBit(s->reg)) { used &= ~gprBit(s->reg); weak &= ~gprBit(s->reg); } break;
            case Flow::Kind::Plain: break;
          }
          live.strong = (live.strong & ~s->def) | used;
          live.weak = (live.weak & ~s->def) | weak;
        }
        merge(live, at[b]);
        if (!(live == at[b])) { at[b] = live; again = true; }
      }
    }
  };
  // A saved register can only be dropped from the frame if its restored value
  // is not used inside this function either.
  for (;;) {
    RegSet spoiled = 0;
    pass(spoiled);
    if (!spoiled) break;
    elide &= ~spoiled;
    at.assign(at.size(), {});
  }
  // Every save must have been dropped or kept as a whole; a save through rbp or
  // rsp arithmetic still needs the frame itself.
  Live e = at[flow.entry];
  if ((e.strong & ~u.inStrong) || (e.weak & ~u.inWeak)) {
    u.inStrong |= e.strong;
    u.inWeak |= e.weak;
    selfChanged = true;
  }
  u.c.elided.clear();
  for (auto& [a, r] : u.saves) if (elide & gprBit(r)) u.c.elided.insert(a);
  for (auto& [a, r] : u.restores) if (elide & gprBit(r)) u.c.elided.insert(a);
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
  std::set<uint64_t> proven;
  for (auto& [a, u] : units) if (u.c.proven) proven.insert(a);
  settle(proven, [&](Unit& u) {
    Found found;
    if (!u.c.proven) return found;
    std::set<uint64_t> toInline;
    found.ok = forward(u, false, found.preserved, &toInline);
    if (found.ok || toInline.empty()) return found;
    if (auto old = inlined.find(u.f->entry); old != inlined.end()) found.parts = old->second;
    const size_t n = found.parts.size();
    if (n >= 64) return found;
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
      link(a);
      if (u.f->error.empty()) { work.insert(a); return; }
    }
    if (!found.ok) u.c.proven = false;
    const RegSet next = u.preserved & found.preserved;
    if (!found.ok || next != u.preserved) work.insert(u.callers.begin(), u.callers.end());
    u.preserved = next;
  });
}

void Analysis::link(uint64_t a) {
  for (uint64_t t : fns[a].callees) if (auto to = units.find(t); to != units.end()) { to->second.callers.insert(a); to->second.c.called = true; }
}

Contracts Analysis::run() {
  for (auto& [a, f] : fns) {
    auto& u = units[a];
    u.f = &f;
    u.c.proven = !unsupported.count(a) && f.error.empty() && !opt.specials.replaced.count(a);
    u.index = uint32_t(byIndex.size());
    byIndex.push_back(&u);
  }
  for (auto& [a, f] : fns) link(a);
  findAddressTaken();
  findNoReturn();

  findStackUse();
  // Now every function can be looked at by itself.
  std::atomic<bool> stable{true};
  parallel(opt.jobs, byIndex.size(), [&](size_t n) {
    Unit& u = *byIndex[n];
    Unpacked open(*u.f, img);
    RegSet same;
    if (u.c.proven && (!forward(u, true, same, nullptr) || u.preserved & ~same)) stable = false;
    summarise(u);
  });
  if (!stable) throw std::logic_error("contract analysis is not stable");
  findPreserved();

  std::set<uint64_t> work;
  // Split-off parts look like broken functions of their own. Once they belong to
  // the functions that jump to them, nobody else needs them.
  std::set<uint64_t> alive;
  auto visit = [&](uint64_t a) { if (units.count(a) && alive.insert(a).second) work.insert(a); };
  for (auto& [a, u] : units) if (u.c.proven || taken.count(a)) visit(a);
  while (!work.empty()) {
    uint64_t a = *work.begin();
    work.erase(work.begin());
    for (uint64_t t : units[a].f->callees) visit(t);
  }
  for (auto& [a, u] : units) { u.callers.clear(); u.c.called = false; }
  for (uint64_t a : alive) link(a);

  findJunk();

  RegSet outside = opt.observeAll ? ~0u : kReturnRegs | kCalleeSaved;
  for (auto& [a, u] : units) if (taken.count(a)) { u.c.addressTaken = true; u.demand = outside; }
  // A function without a contract still shows what it reads after its calls,
  // unless not even its code could be followed.
  for (uint64_t a : alive) {
    auto& u = units[a];
    if (u.c.proven) continue;
    u.preserved = 0;
    u.demand = outside;
    if (!u.f->error.empty()) for (uint64_t t : u.f->callees) if (known(t)) units[t].demand = ~0u;
  }
  std::deque<uint64_t> queue;
  std::set<uint64_t> queued;
  auto push = [&](uint64_t a) { if (alive.count(a) && units[a].f->error.empty() && queued.insert(a).second) queue.push_back(a); };
  for (auto it = units.rbegin(); it != units.rend(); ++it) push(it->first);
  while (!queue.empty()) {
    uint64_t a = queue.front();
    queue.pop_front();
    queued.erase(a);
    std::set<uint64_t> callees;
    bool self = false;
    liveness(units[a], callees, self);
    if (self) for (uint64_t c : units[a].callers) push(c);
    for (uint64_t c : callees) push(c);
  }
  Contracts out;
  out.specials = opt.specials;
  out.joined = std::move(inlined);
  for (auto& [a, u] : units) if (u.c.addressTaken && u.c.usesReturnAddress) out.returnAddressMatters = true;
  // A return address is only written for functions that look at it, directly or
  // through a tail jump.
  for (bool again = true; again;) {
    again = false;
    for (auto& [a, u] : units) {
      if (!u.c.proven || u.c.usesReturnAddress) continue;
      bool uses = u.flow.tailsToReader || (u.flow.tailsToUnknown && out.returnAddressMatters);
      for (uint32_t t : u.flow.tails) uses |= byIndex[t]->c.usesReturnAddress;
      if (!uses) continue;
      u.c.usesReturnAddress = again = true;
      if (u.c.addressTaken) out.returnAddressMatters = true;
    }
  }
  for (auto& [a, u] : units) {
    u.c.in = u.inStrong | u.inWeak;
    u.c.writes = ~u.preserved;
    out.functions[a] = std::move(u.c);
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
    e.strong = i.startsThread ? 0xffff : gprBit(0) | gprBit(RSP);
    e.weak = gprBit(7) | gprBit(6) | gprBit(2) | gprBit(10) | gprBit(8) | gprBit(9);
    e.def = gprBit(0) | gprBit(1) | gprBit(11);
    return e;
  }
  if (mn == M(RDSSPD) || mn == M(RDSSPQ)) return e;
  if (mn == M(FXSAVE) || mn == M(FXSAVE64)) e.strong |= 0xffff0000u;
  if (mn == M(FXRSTOR) || mn == M(FXRSTOR64)) e.def |= 0xffff0000u;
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
