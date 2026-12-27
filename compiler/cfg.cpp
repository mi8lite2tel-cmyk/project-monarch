#include "cfg.h"

#include <algorithm>

namespace monarch {

std::optional<uint64_t> Insn::target() const {
  if (op[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !op[0].imm.is_relative) return {};
  return next() + op[0].imm.value.s;
}

const Operand Insn::Operands::kNone;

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
  out.d = {d.mnemonic, d.length, d.operand_count, d.operand_count_visible, d.operand_width, d.address_width, {d.meta.category}, d.attributes};
  out.op = {op, d.operand_count};
  return true;
}

int gprIndex(ZydisRegister r) {
  ZydisRegister w = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
  return w >= ZYDIS_REGISTER_RAX && w <= ZYDIS_REGISTER_R15 ? w - ZYDIS_REGISTER_RAX : -1;
}

// Finds the jump table behind `jmp reg` or `jmp [table + index*8]`.
// Compilers emit a bound check (cmp; ja), the address of the table, a load
// scaled by 4 (offsets relative to the table) or 8 (addresses), and the jump.
// The list only has to be complete for speed: a target that is not on it still
// goes through the runtime lookup.
std::vector<uint64_t> readJumpTable(const ElfImage& img, const Function& f, const Insn& jmp) {
  const Operand::Memory* load = nullptr;
  auto before = f.insns.find(jmp.addr);
  bool relative = false;
  auto it = before;
  if (jmp.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
    load = &jmp.op[0].mem;
  } else {
    for (int n = 0; n < 24 && it != f.insns.begin(); n++) {
      --it;
      auto& o = it->second.op[1];
      bool mov = it->second.d.mnemonic == ZYDIS_MNEMONIC_MOVSXD || it->second.d.mnemonic == ZYDIS_MNEMONIC_MOV;
      if (mov && it->second.d.operand_count_visible >= 2 && o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.index != ZYDIS_REGISTER_NONE && o.mem.scale >= 4) {
        load = &o.mem;
        relative = o.mem.scale == 4;
        break;
      }
    }
  }
  if (!load || load->index == ZYDIS_REGISTER_NONE) return {};
  uint64_t table = 0;
  if (load->base == ZYDIS_REGISTER_NONE) table = load->disp.value;
  for (auto l = it; !table && l != f.insns.begin();) {
    --l;
    auto& i = l->second;
    if (i.d.mnemonic == ZYDIS_MNEMONIC_LEA && i.op[0].reg.value == load->base && i.op[1].mem.base == ZYDIS_REGISTER_RIP)
      table = i.next() + i.op[1].mem.disp.value + load->disp.value;
  }
  if (!table) return {};
  uint64_t count = 0;
  auto c = it;
  for (int n = 0; n < 40 && c != f.insns.begin() && !count; n++) {
    --c;
    auto& i = c->second;
    if (i.d.mnemonic == ZYDIS_MNEMONIC_CMP && i.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
      auto after = std::next(c);
      while (after != f.insns.end() && after->second.d.meta.category != ZYDIS_CATEGORY_COND_BR && after->first < jmp.addr) ++after;
      if (after == f.insns.end()) continue;
      auto m = after->second.d.mnemonic;
      if (m == ZYDIS_MNEMONIC_JNBE) count = i.op[1].imm.value.u + 1;
      if (m == ZYDIS_MNEMONIC_JNB || m == ZYDIS_MNEMONIC_JB) count = i.op[1].imm.value.u;
      if (m == ZYDIS_MNEMONIC_JBE) count = i.op[1].imm.value.u + 1;
    }
  }
  bool bounded = count && count <= 4096;
  std::vector<uint64_t> out;
  const Range* fr = img.unwindRange(jmp.addr);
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
    bool ok = bounded ? img.isCode(t) : fr && fr->contains(t);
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

bool isTailJump(const ElfImage& img, const Function& f, uint64_t t, const std::set<uint64_t>& inlined) {
  if (t == f.entry || inlined.count(t)) return false;
  if (img.functionRange(f.entry).contains(t)) return false;
  const Range* r = img.unwindRange(t);
  return !r || r->start == t;
}

}  // namespace

Function buildCfg(const ElfImage& img, uint64_t entry, const std::set<uint64_t>& inlined) {
  Function f;
  f.entry = entry;
  std::vector<uint64_t> work{entry};
  f.leaders.insert(entry);
  auto branch = [&](uint64_t t) {
    if (isTailJump(img, f, t, inlined)) { f.callees.insert(t); return; }
    f.leaders.insert(t);
    work.push_back(t);
  };
  while (!work.empty()) {
    uint64_t a = work.back();
    work.pop_back();
    const Range* r = img.unwindRange(a);
    uint64_t limit = r ? r->end : img.codeRange(a).end;
    while (!f.insns.count(a)) {
      Insn i;
      if (a >= limit) break;  // falls off after a call that does not return
      if (!decode(img, a, limit, i)) { f.error = "undecodable bytes"; return f; }
      f.insns.emplace(a, i);
      if (f.insns.size() > kMaxInsns) { f.error = "function too large"; return f; }
      auto cat = i.d.meta.category;
      auto mn = i.d.mnemonic;
      if (cat == ZYDIS_CATEGORY_RET || mn == ZYDIS_MNEMONIC_UD2 || mn == ZYDIS_MNEMONIC_HLT || mn == ZYDIS_MNEMONIC_INT3) break;
      if (mn == ZYDIS_MNEMONIC_CALL) if (auto t = i.target()) f.callees.insert(*t);
      if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
        if (auto t = i.target()) branch(*t);
        else {
          auto targets = readJumpTable(img, f, i);
          std::erase_if(targets, [&](uint64_t t) { return isTailJump(img, f, t, inlined); });
          for (auto t : targets) branch(t);
          if (!targets.empty()) f.switches[a] = targets;
        }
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
