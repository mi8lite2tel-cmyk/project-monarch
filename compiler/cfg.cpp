#include "cfg.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace monarch {

std::optional<uint64_t> Insn::target() const {
  if (op[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !op[0].imm.is_relative) return {};
  return next() + op[0].imm.value.s;
}

const Operand Insn::Operands::kNone{};

Insn::Operands::Operands(const ZydisDecodedOperand* from, unsigned count) : list_(count) {
  for (unsigned i = 0; i < count; i++) {
    auto& o = from[i];
    auto& t = list_[i];
    t.type = o.type;
    t.visibility = o.visibility;
    t.element_type = o.element_type;
    t.actions = o.actions;
    t.size = o.size;
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) t.reg.value = o.reg.value;
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) t.mem = {o.mem.base, o.mem.index, o.mem.segment, o.mem.scale, {o.mem.disp.value}};
    if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) { t.imm.is_relative = o.imm.is_relative; t.imm.value.u = o.imm.value.u; }
  }
}

Insn::Operands Insn::Operands::jump(int64_t distance) {
  Operands o;
  o.list_.resize(1);
  o.list_[0].type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
  o.list_[0].visibility = ZYDIS_OPERAND_VISIBILITY_EXPLICIT;
  o.list_[0].imm.is_relative = true;
  o.list_[0].imm.value.s = distance;
  return o;
}

namespace {

constexpr size_t kMaxInsns = 200000;

bool decode(const ElfImage& img, uint64_t a, uint64_t limit, Insn& out) {
  static const ZydisDecoder dec = [] {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    return d;
  }();
  if (a >= limit) return false;
  uint64_t n = std::min<uint64_t>(15, limit - a);
  ZydisDecodedInstruction d;
  ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT];
  if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, img.bytes().data() + (a - img.base()), n, &d, op))) return false;
  out.addr = a;
  out.d = {d.mnemonic, d.length, d.operand_count, d.operand_count_visible, d.operand_width, d.address_width, {d.meta.category, d.meta.branch_type}, d.attributes};
  out.op = {op, d.operand_count};
  return true;
}

int gprIndex(ZydisRegister r) {
  ZydisRegister w = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
  return w >= ZYDIS_REGISTER_RAX && w <= ZYDIS_REGISTER_R15 ? w - ZYDIS_REGISTER_RAX : -1;
}

using Jumps = std::multimap<uint64_t, uint64_t>;  // target -> jump

// Follows the index of a jump table back to the comparison or mask that limits
// it. Returns the number of possible values, or 0 when nothing is found.
uint64_t indexBound(const Function& f, const Jumps& jumpsTo, uint64_t at, ZydisRegister index) {
  auto wide = [](ZydisRegister r) { return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r); };
  auto same = [](const Operand& a, const Operand& b) {
    return a.type == ZYDIS_OPERAND_TYPE_MEMORY && b.type == ZYDIS_OPERAND_TYPE_MEMORY && a.mem.base == b.mem.base && a.mem.index == b.mem.index && a.mem.disp.value == b.mem.disp.value;
  };
  std::set<ZydisRegister> names{wide(index)};  // registers that hold the index here
  std::optional<Operand> slot;                 // memory that holds it
  auto holds = [&](const Operand& o) {
    return o.type == ZYDIS_OPERAND_TYPE_REGISTER ? names.count(wide(o.reg.value)) != 0 : slot && same(*slot, o);
  };
  std::map<ZydisRegister, uint64_t> limits;    // other registers that were checked: one may turn out to be a copy
  std::set<uint64_t> seen;
  auto it = f.insns.find(at);
  for (int n = 0; n < 60 && it != f.insns.end(); n++) {
    // One instruction back, over a jump if the code before does not lead here.
    auto before = it == f.insns.begin() ? f.insns.end() : std::prev(it);
    uint64_t to = it->first;
    bool taken = false;
    if (before == f.insns.end() || before->second.next() != to || before->second.d.meta.category == ZYDIS_CATEGORY_UNCOND_BR || before->second.d.meta.category == ZYDIS_CATEGORY_RET) {
      if (!seen.insert(to).second) return 0;
      auto jump = jumpsTo.find(to);
      if (jump == jumpsTo.end()) return 0;
      before = f.insns.find(jump->second);
      taken = true;
    }
    it = before;
    auto& i = it->second;
    auto mn = i.d.mnemonic;
    if (i.d.meta.category == ZYDIS_CATEGORY_COND_BR) {
      // The comparison stands right before the branch, give or take a few moves.
      auto c = it;
      for (int k = 0; k < 6 && c != f.insns.begin() && c->second.d.mnemonic != ZYDIS_MNEMONIC_CMP; k++) --c;
      if (c->second.d.mnemonic != ZYDIS_MNEMONIC_CMP || c->second.op[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) continue;
      uint64_t limit = c->second.op[1].imm.value.u;
      if (mn == (taken ? ZYDIS_MNEMONIC_JBE : ZYDIS_MNEMONIC_JNBE)) limit++;
      else if (mn != (taken ? ZYDIS_MNEMONIC_JB : ZYDIS_MNEMONIC_JNB)) continue;
      if (holds(c->second.op[0])) return limit;
      if (c->second.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER) limits.try_emplace(wide(c->second.op[0].reg.value), limit);
      continue;
    }
    if (i.d.meta.category == ZYDIS_CATEGORY_CALL) {
      for (int r : {0, 1, 2, 6, 7, 8, 9, 10, 11}) {
        names.erase(ZydisRegister(ZYDIS_REGISTER_RAX + r));
        limits.erase(ZydisRegister(ZYDIS_REGISTER_RAX + r));
      }
    } else if (i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && holds(i.op[0]) && (i.op[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
      if (mn == ZYDIS_MNEMONIC_AND && i.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return i.op[1].imm.value.u + 1;
      names.erase(wide(i.op[0].reg.value));
      if (mn == ZYDIS_MNEMONIC_MOV || mn == ZYDIS_MNEMONIC_MOVZX || mn == ZYDIS_MNEMONIC_MOVSX || mn == ZYDIS_MNEMONIC_MOVSXD) {
        if (i.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
          if (auto l = limits.find(wide(i.op[1].reg.value)); l != limits.end()) return l->second;
          names.insert(wide(i.op[1].reg.value));
        } else if (i.op[1].type == ZYDIS_OPERAND_TYPE_MEMORY) slot = i.op[1];
      }
    } else if (mn == ZYDIS_MNEMONIC_MOV && i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && holds(i.op[1])) {
      if (auto l = limits.find(wide(i.op[0].reg.value)); l != limits.end()) return l->second;
      names.insert(wide(i.op[0].reg.value));  // a copy made earlier: it may be the one that is compared
    }
    for (int k = 0; k < i.d.operand_count; k++)
      if (i.op[k].type == ZYDIS_OPERAND_TYPE_REGISTER && (i.op[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) limits.erase(wide(i.op[k].reg.value));
    if (names.empty() && !slot) return 0;
  }
  return 0;
}

bool endsPath(const Insn& i) {
  auto cat = i.d.meta.category;
  auto mn = i.d.mnemonic;
  return cat == ZYDIS_CATEGORY_RET || cat == ZYDIS_CATEGORY_UNCOND_BR || mn == ZYDIS_MNEMONIC_UD2 || mn == ZYDIS_MNEMONIC_HLT || mn == ZYDIS_MNEMONIC_INT3;
}

// Follows a register back from an instruction, along every way that leads there,
// to the `lea` that put an address of the image into it. The nearest one counts:
// ways that only seem to exist, as after a call that does not return, are longer.
uint64_t addressIn(const Function& f, const Jumps& jumpsTo, uint64_t at, ZydisRegister reg) {
  struct Place {
    int reg;                       // -1: in memory
    ZydisRegister base = ZYDIS_REGISTER_NONE;
    int64_t disp = 0;
    auto operator<=>(const Place&) const = default;
  };
  auto placeOf = [](const Operand& o) -> std::optional<Place> {
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && gprIndex(o.reg.value) >= 0) return Place{gprIndex(o.reg.value)};
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && (o.mem.base == ZYDIS_REGISTER_RSP || o.mem.base == ZYDIS_REGISTER_RBP) && o.mem.index == ZYDIS_REGISTER_NONE) return Place{-1, o.mem.base, o.mem.disp.value};
    return {};
  };
  std::deque<std::pair<uint64_t, Place>> todo{{at, {gprIndex(reg)}}};
  std::set<std::pair<uint64_t, Place>> seen;
  while (!todo.empty()) {
    auto [a, place] = todo.front();
    todo.pop_front();
    if (!seen.insert({a, place}).second) continue;
    auto before = [&](const Insn& i) {
      Place p = place;
      bool volatileReg = p.reg >= 0 && p.reg != 3 && p.reg != 4 && p.reg != 5 && p.reg < 12;
      if (i.d.mnemonic == ZYDIS_MNEMONIC_CALL && volatileReg) return uint64_t(0);
      if (i.d.operand_count && placeOf(i.op[0]) == p && (i.op[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
        if (i.d.mnemonic == ZYDIS_MNEMONIC_LEA && i.op[1].mem.base == ZYDIS_REGISTER_RIP) return i.next() + i.op[1].mem.disp.value;
        auto from = i.d.mnemonic == ZYDIS_MNEMONIC_MOV ? placeOf(i.op[1]) : std::nullopt;
        if (!from) return uint64_t(0);
        p = *from;
      }
      todo.push_back({i.addr, p});
      return uint64_t(0);
    };
    auto it = f.insns.find(a);
    if (it != f.insns.begin())
      if (auto& i = std::prev(it)->second; i.next() == a && !endsPath(i))
        if (uint64_t t = before(i)) return t;
    for (auto [j, end] = jumpsTo.equal_range(a); j != end; ++j)
      if (uint64_t t = before(f.insns.at(j->second))) return t;
  }
  return 0;
}

// Without optimisation compilers scale the index of a table with an instruction
// of its own: lea rdx, [rax*4]. Finds that one for a load from [rdx + rax].
struct ScaledIndex { ZydisRegister index; unsigned scale; int64_t disp; uint64_t at; };
std::optional<ScaledIndex> scaledIndex(const Function& f, std::map<uint64_t, Insn>::const_iterator it, ZydisRegister reg) {
  const int wanted = gprIndex(reg);
  for (int n = 0; wanted >= 0 && n < 8 && it != f.insns.begin(); n++) {
    auto& i = (--it)->second;
    if (endsPath(i) || i.d.mnemonic == ZYDIS_MNEMONIC_CALL) return {};
    if (!i.d.operand_count || i.op[0].type != ZYDIS_OPERAND_TYPE_REGISTER || gprIndex(i.op[0].reg.value) != wanted || !(i.op[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
    auto& o = i.op[1];
    if (i.d.mnemonic == ZYDIS_MNEMONIC_LEA && o.mem.base == ZYDIS_REGISTER_NONE && o.mem.index != ZYDIS_REGISTER_NONE && o.mem.scale >= 4)
      return ScaledIndex{o.mem.index, o.mem.scale, o.mem.disp.value, i.addr};
    if (i.d.mnemonic == ZYDIS_MNEMONIC_SHL && o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (o.imm.value.u == 2 || o.imm.value.u == 3))
      return ScaledIndex{reg, 1u << o.imm.value.u, 0, i.addr};
    return {};
  }
  return {};
}

// Functions with a variable number of arguments, made by GCC before 4.4, jump into
// a row of eight instructions of four bytes that save xmm7 to xmm0: to its end minus al * 4.
std::vector<uint64_t> savedVectors(const ElfImage& img, const Function& f, const Jumps& jumpsTo, std::map<uint64_t, Insn>::const_iterator it, const Insn& sub) {
  if (sub.op[1].type != ZYDIS_OPERAND_TYPE_REGISTER) return {};
  auto scaled = scaledIndex(f, it, sub.op[1].reg.value);
  const uint64_t end = addressIn(f, jumpsTo, sub.addr, sub.op[0].reg.value);
  if (!scaled || scaled->scale != 4 || !end || !img.isCode(end)) return {};
  std::vector<uint64_t> out{end};
  Insn i;
  for (uint64_t a = end - 4; out.size() < 9 && a > sub.addr && decode(img, a, end, i) && i.d.length == 4 && i.d.mnemonic == ZYDIS_MNEMONIC_MOVAPS; a -= 4) out.push_back(a);
  return out;
}

// Finds the jump table behind `jmp reg` or `jmp [table + index*8]`.
// Compilers emit a bound check (cmp; ja), the address of the table, a load
// scaled by 4 (offsets relative to the table) or 8 (addresses), and the jump.
// The list has to be complete: a function with a contract trusts it.
// All code that leads to the jump has to be known by now.
std::vector<uint64_t> readJumpTable(const ElfImage& img, const Function& f, const Jumps& jumpsTo, const Insn& jmp) {
  std::optional<Operand::Memory> load;
  bool relative = false;
  auto it = f.insns.find(jmp.addr);
  uint64_t indexAt = jmp.addr;  // the index is in its register before this instruction
  if (jmp.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
    load = jmp.op[0].mem;
  } else {
    // Only a load that ends up in the jump counts: a call of a virtual function
    // may follow a switch by a few instructions.
    std::set<int> from{gprIndex(jmp.op[0].reg.value)};  // registers the target is made of here
    std::optional<Operand::Memory> slot;                // a place on the stack that it is made of
    auto isSlot = [](const Operand& o, const Operand::Memory& m) {
      return o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.base == m.base && o.mem.index == m.index && o.mem.disp.value == m.disp.value;
    };
    for (int n = 0; n < 24 && (!from.empty() || slot) && it != f.insns.begin(); n++) {
      --it;
      auto& i = it->second;
      if (endsPath(i)) break;
      if (i.d.mnemonic == ZYDIS_MNEMONIC_CALL) for (int r : {0, 1, 2, 6, 7, 8, 9, 10, 11}) from.erase(r);
      int to = i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER ? gprIndex(i.op[0].reg.value) : -1;
      if (i.d.mnemonic == ZYDIS_MNEMONIC_MOV && slot && isSlot(i.op[0], *slot)) {
        slot.reset();
        if (i.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER) from.insert(gprIndex(i.op[1].reg.value));
        continue;
      }
      if (!from.count(to) || !(i.op[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
      auto& o = i.op[1];
      if (i.d.mnemonic == ZYDIS_MNEMONIC_LEA && o.mem.base != ZYDIS_REGISTER_NONE && o.mem.index != ZYDIS_REGISTER_NONE && o.mem.scale == 1 && !o.mem.disp.value) {  // an addition
        from.erase(to);
        from.insert(gprIndex(o.mem.base));
        from.insert(gprIndex(o.mem.index));
        continue;
      }
      if (i.d.mnemonic == ZYDIS_MNEMONIC_SUB) return savedVectors(img, f, jumpsTo, it, i);
      bool mov = i.d.mnemonic == ZYDIS_MNEMONIC_MOVSXD || i.d.mnemonic == ZYDIS_MNEMONIC_MOV;
      if (mov && o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.index != ZYDIS_REGISTER_NONE && o.mem.scale >= 4) {
        load = o.mem;
        relative = o.mem.scale == 4;
        indexAt = i.addr;
        break;
      }
      if (mov && o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.index != ZYDIS_REGISTER_NONE && o.mem.scale == 1) {
        for (auto [index, table] : {std::pair{o.mem.base, o.mem.index}, std::pair{o.mem.index, o.mem.base}})
          if (auto scaled = scaledIndex(f, it, index); scaled && !load) {
            load = o.mem;
            load->base = table;
            load->index = scaled->index;
            load->disp.value += scaled->disp;
            relative = scaled->scale == 4;
            indexAt = scaled->at;
          }
        if (load) break;
      }
      if (i.d.mnemonic != ZYDIS_MNEMONIC_ADD) from.erase(to);
      if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) from.insert(gprIndex(o.reg.value));
      else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && (o.mem.base == ZYDIS_REGISTER_RSP || o.mem.base == ZYDIS_REGISTER_RBP) && o.mem.index == ZYDIS_REGISTER_NONE) slot = o.mem;
    }
  }
  if (!load || load->index == ZYDIS_REGISTER_NONE) return {};
  uint64_t table = load->disp.value;
  if (load->base != ZYDIS_REGISTER_NONE) {
    uint64_t base = addressIn(f, jumpsTo, it->first, load->base);
    if (!base) return {};
    table += base;
  }
  if (!table) return {};
  uint64_t count = indexBound(f, jumpsTo, indexAt, load->index);
  bool bounded = count && count <= 4096;
  std::vector<uint64_t> out;
  const Range* unwind = img.unwindRange(jmp.addr);
  const Range own = unwind ? *unwind : Range{f.entry, img.functionRange(jmp.addr).end};  // some compilers leave out the unwind table
  for (uint64_t k = 0; k < (bounded ? count : 1024); k++) {
    uint64_t t = 0;
    // Compilers drop the range check when every value has a case. Such a table
    // ends where the next object starts, and entries of a neighbouring table
    // would look like plausible addresses.
    if (!bounded && k && img.isReferenced(table + (relative ? 4 : 8) * k)) break;
    if (relative) {
      int32_t v;
      if (!img.read(table + 4 * k, v)) break;
      t = table + int64_t(v);
    } else {
      if (!img.read(table + 8 * k, t)) break;
      for (auto& r : img.relocations) if (r.offset == table + 8 * k) t = r.addend;
    }
    bool ok = bounded ? img.isCode(t) : own.contains(t);
    if (!ok) break;
    if (std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
  }
  return out;
}

// Decides which memory operands are slots of this function's own stack frame.
// rsp and rbp are tracked as "entry rsp + constant". If the address of the
// frame is ever copied anywhere else, no slot is treated as private.
void analyseStack(Function& f) {
  constexpr int64_t kUnknown = INT64_MIN;
  struct S { int64_t sp, bp; bool operator==(const S&) const = default; };
  std::map<uint64_t, S> in;
  std::vector<uint64_t> work{f.entry};
  in[f.entry] = {0, kUnknown};
  std::set<uint64_t> slots;
  bool escapes = false;
  auto offsetOf = [&](ZydisRegister r, const S& s) {
    if (r == ZYDIS_REGISTER_RSP) return s.sp;
    if (r == ZYDIS_REGISTER_RBP) return s.bp;
    return kUnknown;
  };
  auto join = [&](uint64_t a, S s) {
    if (!f.leaders.count(a)) return;
    auto [it, fresh] = in.try_emplace(a, s);
    S m = it->second;
    if (!fresh) {
      if (m.sp != s.sp) m.sp = kUnknown;
      if (m.bp != s.bp) m.bp = kUnknown;
      if (m == it->second) return;
      it->second = m;
    }
    work.push_back(a);
  };
  while (!work.empty()) {
    uint64_t a = work.back();
    work.pop_back();
    S s = in[a];
    for (auto it = f.insns.find(a); it != f.insns.end(); ++it) {
      auto& i = it->second;
      if (i.addr != a && f.leaders.count(i.addr)) { join(i.addr, s); break; }
      auto mn = i.d.mnemonic;
      bool frameBp = s.bp != kUnknown;
      auto isFrameReg = [&](const Operand& o) {
        if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
        auto w = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, o.reg.value);
        return w == ZYDIS_REGISTER_RSP || (w == ZYDIS_REGISTER_RBP && frameBp);
      };
      // Loss of tracking is as bad as a leak: the address may be anywhere.
      if (s.sp == kUnknown) escapes = true;
      for (int k = 0; k < i.d.operand_count_visible; k++) {
        auto& o = i.op[k];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && mn != ZYDIS_MNEMONIC_NOP) {
          int64_t b = offsetOf(o.mem.base, s);
          if (o.mem.index == ZYDIS_REGISTER_RBP && frameBp) escapes = true;
          if (mn == ZYDIS_MNEMONIC_LEA) {
            if (b != kUnknown && !(k == 1 && isFrameReg(i.op[0]))) escapes = true;
          } else if (b != kUnknown && o.mem.index == ZYDIS_REGISTER_NONE && o.mem.segment != ZYDIS_REGISTER_FS && b + o.mem.disp.value < 0) {
            slots.insert(i.addr);
          }
        }
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) && isFrameReg(o)) {
          bool stackMath = k == 0 && (mn == ZYDIS_MNEMONIC_ADD || mn == ZYDIS_MNEMONIC_SUB || mn == ZYDIS_MNEMONIC_AND);
          bool frameCopy = mn == ZYDIS_MNEMONIC_MOV && (isFrameReg(i.op[0]) || (i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && i.op[0].reg.value == ZYDIS_REGISTER_RBP));
          if (!stackMath && !frameCopy) escapes = true;
        }
      }
      auto imm = [&] { return i.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? i.op[1].imm.value.s : kUnknown; };
      auto add = [&](int64_t v, int64_t d) { return v == kUnknown || d == kUnknown ? kUnknown : v + d; };
      if (mn == ZYDIS_MNEMONIC_PUSH) s.sp = add(s.sp, -int64_t(i.op[0].size == 16 ? 2 : 8));
      else if (mn == ZYDIS_MNEMONIC_PUSHFQ) s.sp = add(s.sp, -8);
      else if (mn == ZYDIS_MNEMONIC_POPFQ) s.sp = add(s.sp, 8);
      else if (mn == ZYDIS_MNEMONIC_POP) {
        s.sp = add(s.sp, i.op[0].size == 16 ? 2 : 8);
        if (gprIndex(i.op[0].reg.value) == 5) s.bp = kUnknown;
        if (gprIndex(i.op[0].reg.value) == 4) s.sp = kUnknown;
      } else if (mn == ZYDIS_MNEMONIC_LEAVE) { s.sp = add(s.bp, 8); s.bp = kUnknown; }
      else {
        for (int k = 0; k < i.d.operand_count; k++) {
          auto& o = i.op[k];
          if (o.type != ZYDIS_OPERAND_TYPE_REGISTER || !(o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
          int g = gprIndex(o.reg.value);
          if (g != 4 && g != 5) continue;
          if (mn == ZYDIS_MNEMONIC_CALL) continue;  // the callee pops the return address
          int64_t cur = g == 4 ? s.sp : s.bp, v = kUnknown;
          if (o.size == 64) {
            if (mn == ZYDIS_MNEMONIC_ADD) v = add(cur, imm());
            else if (mn == ZYDIS_MNEMONIC_SUB) v = imm() == kUnknown ? kUnknown : add(cur, -imm());
            else if (mn == ZYDIS_MNEMONIC_MOV && i.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER) v = offsetOf(i.op[1].reg.value, s);
            else if (mn == ZYDIS_MNEMONIC_LEA && i.op[1].mem.index == ZYDIS_REGISTER_NONE) v = add(offsetOf(i.op[1].mem.base, s), i.op[1].mem.disp.value);
          }
          (g == 4 ? s.sp : s.bp) = v;
        }
      }
      if (auto pad = f.pads.find(i.addr); pad != f.pads.end() && pad->second) join(pad->second, s);
      auto cat = i.d.meta.category;
      if (cat == ZYDIS_CATEGORY_RET) break;
      if (cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_COND_BR) {
        if (auto t = i.target()) join(*t, s);
        if (auto sw = f.switches.find(i.addr); sw != f.switches.end()) for (auto t : sw->second) join(t, s);
        if (cat == ZYDIS_CATEGORY_COND_BR) join(i.next(), s);
        break;
      }
      if (mn == ZYDIS_MNEMONIC_UD2 || mn == ZYDIS_MNEMONIC_HLT || mn == ZYDIS_MNEMONIC_INT3) break;
      if (std::next(it) == f.insns.end() || std::next(it)->first != i.next()) break;
    }
  }
  f.frameEscapes = escapes;
  if (!escapes) f.privateStack = std::move(slots);
}

// Calls whose exceptions this function handles, from its exception table.
class PadFinder {
 public:
  explicit PadFinder(const ElfImage& img) : img(img) {}
  // Empty: exceptions pass through. 0: the table does not allow any here, the program ends.
  std::optional<uint64_t> operator()(const Insn& call) {
    uint64_t at = call.next() - 1;
    const Range* r = img.unwindRange(at);
    const Handlers* h = r ? img.handlers(r->start) : nullptr;
    if (!h) return {};
    auto [it, fresh] = tables.try_emplace(r->start);
    if (fresh) it->second = img.callSites(*r, *h);
    for (auto& s : it->second) if (s.calls.contains(at)) return s.pad ? std::optional(s.pad) : std::nullopt;
    return 0;
  }

 private:
  const ElfImage& img;
  std::map<uint64_t, std::vector<CallSite>> tables;
};

// The number of a system call is nearly always a constant loaded just before.
std::optional<uint32_t> systemCallNumber(const Function& f, uint64_t at) {
  auto it = f.insns.find(at);
  for (int n = 0; n < 12 && it != f.insns.begin(); n++) {
    --it;
    auto& i = it->second;
    if (i.op[0].type != ZYDIS_OPERAND_TYPE_REGISTER || gprIndex(i.op[0].reg.value) != 0 || !(i.op[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
    if (i.d.mnemonic == ZYDIS_MNEMONIC_MOV && i.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return uint32_t(i.op[1].imm.value.u);
    return {};
  }
  return {};
}

bool isTailJump(const ElfImage& img, const Function& f, uint64_t t, const std::set<uint64_t>& inlined) {
  if (t == f.entry || inlined.count(t)) return false;
  if (img.functionRange(f.entry).contains(t)) return false;
  const Range* r = img.unwindRange(t);
  return !r || r->start == t;
}

uint64_t skipPadding(const ElfImage& img, uint64_t a, uint64_t limit) {
  for (Insn i; decode(img, a, limit, i) && i.d.mnemonic == ZYDIS_MNEMONIC_NOP;) a = i.next();
  return a;
}

// Whether instructions follow one another from `a` until they leave or meet code
// that is known already. Data, and places inside an instruction, seldom pass.
bool readsAsCode(const ElfImage& img, const Function& f, uint64_t a, uint64_t limit) {
  auto next = f.insns.lower_bound(a);
  if (next != f.insns.begin() && std::prev(next)->second.next() > a) return false;
  uint64_t end = next == f.insns.end() ? limit : std::min(limit, next->first);
  Insn i;
  while (a < end) {
    if (!decode(img, a, limit, i)) return false;
    a = i.next();
    if (endsPath(i)) return a <= end;
  }
  return a == end;
}

// Code of this function that nothing reaches, although it does not follow a
// call. Only a jump to a computed address can lead there.
std::vector<uint64_t> unreachedCode(const ElfImage& img, const Function& f, uint64_t at) {
  Range r = img.functionRange(at);
  std::vector<uint64_t> out;
  for (auto it = f.insns.lower_bound(r.start); it != f.insns.end() && it->first < r.end; ++it) {
    auto next = std::next(it);
    uint64_t end = next == f.insns.end() ? r.end : std::min(r.end, next->first);
    if (!endsPath(it->second)) continue;
    uint64_t start = skipPadding(img, it->second.next(), end);
    if (start < end && readsAsCode(img, f, start, r.end)) out.push_back(start);
  }
  return out;
}

}  // namespace

void Function::pack() {
  if (runs.empty() && special.empty()) {
    packedSize = insns.size();
    for (auto& [a, i] : insns) {
      if (!i.d.length || i.startsThread) special.push_back(i);
      if (!i.d.length) continue;  // a jump that stands for running on into the next function
      if (runs.empty() || runs.back().end != a) runs.push_back({a, a});
      runs.back().end = i.next();
    }
  }
  insns.clear();
}

void Function::unpack(const ElfImage& img) {
  if (!insns.empty()) return;
  Insn i;
  for (auto& r : runs)
    for (uint64_t a = r.start; a < r.end; a = i.next()) {
      if (!decode(img, a, r.end, i)) throw std::logic_error("packed code does not decode");
      insns.emplace_hint(insns.end(), a, i);
    }
  for (auto& s : special) insns[s.addr] = s;
}

Function buildCfg(const ElfImage& img, uint64_t entry, const std::set<uint64_t>& inlined) {
  Function f;
  f.entry = entry;
  std::vector<uint64_t> work{entry};
  f.leaders.insert(entry);
  PadFinder findPad(img);
  auto branch = [&](uint64_t t) {
    if (isTailJump(img, f, t, inlined)) { f.callees.insert(t); return; }
    f.leaders.insert(t);
    work.push_back(t);
  };
  std::vector<uint64_t> indirect;  // jumps through a register or memory, not looked at yet
  std::vector<uint64_t> unknown;   // those without a table
  for (;;) {
    if (work.empty() && !indirect.empty()) {
      Jumps jumpsTo;
      for (auto& [a, i] : f.insns) if (auto t = i.target(); t && i.d.mnemonic != ZYDIS_MNEMONIC_CALL) jumpsTo.emplace(*t, a);
      for (auto& [a, targets] : f.switches) for (uint64_t t : targets) jumpsTo.emplace(t, a);
      for (uint64_t a : std::exchange(indirect, {})) {
        auto& i = f.insns.at(a);
        auto targets = readJumpTable(img, f, jumpsTo, i);
        if (targets.empty() && i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER) unknown.push_back(a);
        std::erase_if(targets, [&](uint64_t t) { return isTailJump(img, f, t, inlined); });
        for (auto t : targets) branch(t);
        if (!targets.empty()) f.switches[a] = targets;
      }
      continue;
    }
    if (work.empty()) {
      // `goto *label` in C. Exception handlers and the places after setjmp are
      // marked for indirect jumps too, but are not reached from here.
      std::set<uint64_t> others;
      for (auto& [call, pad] : f.pads) others.insert(pad);
      for (uint64_t jump : unknown) {
        // Any number in the data may look like an address in here.
        const Range range = img.functionRange(jump);
        auto targets = img.labels(range);
        std::erase_if(targets, [&](uint64_t t) {
          auto before = f.insns.lower_bound(t);
          return others.count(t) || !readsAsCode(img, f, t, range.end) || (before != f.insns.begin() && std::prev(before)->second.next() == t && std::prev(before)->second.d.mnemonic == ZYDIS_MNEMONIC_CALL);
        });
        for (uint64_t t : unreachedCode(img, f, jump)) targets.push_back(t);
        for (uint64_t t : targets) {
          auto& known = f.switches[jump];
          if (std::find(known.begin(), known.end(), t) != known.end()) continue;
          known.push_back(t);
          f.leaders.insert(t);
          f.openJumps.insert(jump);
          work.push_back(t);
        }
      }
      if (work.empty()) break;
    }
    uint64_t a = work.back();
    work.pop_back();
    const Range* r = img.unwindRange(a);
    uint64_t limit = r ? r->end : img.codeRange(a).end;
    bool afterCall = false;
    while (!f.insns.count(a)) {
      Insn i;
      if (a >= limit) {
        // Hand-written code runs on into the next function. After a call the
        // end means that the call does not return.
        uint64_t to = skipPadding(img, a, img.codeRange(a).end);
        if (afterCall || !img.isCode(to)) break;
        if (to == a) { limit = img.functionRange(a).end; continue; }  // only the unwind entry ends here, as in clone
        i.addr = a;
        i.d.mnemonic = ZYDIS_MNEMONIC_JMP;
        i.d.operand_count = i.d.operand_count_visible = 1;
        i.d.meta.category = ZYDIS_CATEGORY_UNCOND_BR;
        i.op = Insn::Operands::jump(int64_t(to - a));
        f.insns.emplace(a, i);
        f.leaders.insert(a);
        branch(to);
        break;
      }
      if (!decode(img, a, limit, i)) { f.error = "undecodable bytes"; f.errorAt = a; return f; }
      f.insns.emplace(a, i);
      if (f.insns.size() > kMaxInsns) { f.error = "function too large"; return f; }
      auto cat = i.d.meta.category;
      auto mn = i.d.mnemonic;
      if (endsPath(i) && cat != ZYDIS_CATEGORY_UNCOND_BR) break;
      afterCall = mn == ZYDIS_MNEMONIC_CALL;
      if (afterCall) {
        if (auto t = i.target()) f.callees.insert(*t);
        if (auto pad = findPad(i); pad && (!*pad || img.isCode(*pad))) {
          f.pads[a] = *pad;
          if (*pad) { f.leaders.insert(*pad); work.push_back(*pad); }
        }
      }
      if (mn == ZYDIS_MNEMONIC_SYSCALL) {
        auto nr = systemCallNumber(f, a);
        if (nr == 56u || nr == 435u) {  // clone, clone3
          f.insns.at(a).startsThread = true;
          f.threadStarts.insert(i.next());
        }
      }
      if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
        if (auto t = i.target()) branch(*t);
        else indirect.push_back(a);
        break;
      }
      if (cat == ZYDIS_CATEGORY_COND_BR) {
        if (auto t = i.target()) branch(*t);
        f.leaders.insert(i.next());
      }
      a = i.next();
    }
  }
  analyseStack(f);
  return f;
}

}  // namespace monarch
