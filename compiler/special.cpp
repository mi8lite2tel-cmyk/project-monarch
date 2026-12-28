#include "special.h"

namespace monarch {
namespace {

#define M(x) ZYDIS_MNEMONIC_##x

// Exported routines of libgcc_s. They walk the x86 stack, where contracts have
// removed the saved registers, so the runtime walks the ARM stack instead.
constexpr const char* kUnwinder[] = {
    "_Unwind_RaiseException", "_Unwind_Resume", "_Unwind_Resume_or_Rethrow", "_Unwind_ForcedUnwind", "_Unwind_DeleteException", "_Unwind_Backtrace",
    "_Unwind_GetIP", "_Unwind_GetIPInfo", "_Unwind_SetIP", "_Unwind_GetGR", "_Unwind_SetGR", "_Unwind_GetCFA",
    "_Unwind_GetLanguageSpecificData", "_Unwind_GetRegionStart", "_Unwind_GetDataRelBase", "_Unwind_GetTextRelBase", "_Unwind_FindEnclosingFunction",
};

// setjmp and longjmp are assembly routines without a name in stripped files.
// Both move the callee-saved registers between the buffer and the processor.
// setjmp also stores the stack pointer of its caller; longjmp loads the stack
// pointer and jumps to an address from the buffer.
enum class Role { None, Setjmp, Longjmp };

Role roleOf(Function& f, const ElfImage& img) {
  if (f.size() > 400) return Role::None;
  Unpacked code(f, img);
  uint32_t stored = 0, loaded = 0;
  bool callerStack = false, setsStack = false, jumps = false;
  auto index = [](const Operand& o) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.size == 64 ? int(o.reg.value) - ZYDIS_REGISTER_RAX : -1; };
  for (auto& [a, i] : f.insns) {
    if (i.d.meta.category == ZYDIS_CATEGORY_UNCOND_BR && !i.target() && i.op[0].mem.base != ZYDIS_REGISTER_RIP) jumps = true;
    if (i.d.mnemonic == M(LEA) && i.op[1].mem.base == ZYDIS_REGISTER_RSP && i.op[1].mem.disp.value == 8 && i.op[1].mem.index == ZYDIS_REGISTER_NONE) callerStack = true;
    if (i.d.mnemonic != M(MOV)) continue;
    if (i.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && i.op[0].reg.value == ZYDIS_REGISTER_RSP) setsStack = true;
    if (int r = index(i.op[1]); r >= 0 && r < 16 && i.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY && i.op[0].mem.base == ZYDIS_REGISTER_RDI) stored |= 1u << r;
    if (int r = index(i.op[0]); r >= 0 && r < 16 && i.op[1].type == ZYDIS_OPERAND_TYPE_MEMORY && i.op[1].mem.base == ZYDIS_REGISTER_RDI) loaded |= 1u << r;
  }
  constexpr uint32_t kSaved = 1u << 3 | 0xf000;  // rbx, r12-r15
  if ((loaded & kSaved) == kSaved && setsStack && jumps) return Role::Longjmp;
  if ((stored & kSaved) == kSaved && callerStack && !setsStack) return Role::Setjmp;
  return Role::None;
}

std::optional<SaveMask> setjmpByName(const std::string& versioned) {
  std::string n = versioned.substr(0, versioned.find('@'));
  if (n == "_setjmp") return SaveMask::No;
  if (n == "setjmp") return SaveMask::Yes;
  if (n == "__sigsetjmp" || n == "sigsetjmp") return SaveMask::Argument;
  return {};
}

}  // namespace

Specials findSpecials(const ElfImage& img, std::map<uint64_t, Function>& all) {
  Specials s;
  for (const char* n : kUnwinder)
    if (auto it = img.symbols.find(n); it != img.symbols.end()) s.replaced[it->second] = std::string("monarch_lib") + n;
  for (auto& [a, f] : all) {
    auto role = roleOf(f, img);
    if (role == Role::Longjmp) s.replaced[a] = "monarch_lib_longjmp";
    if (role == Role::Setjmp) { s.setjmp[a] = SaveMask::Argument; s.replaced[a] = "monarch_lib_setjmp"; }
  }
  for (auto& i : img.imports) if (auto m = setjmpByName(i.name)) s.setjmp[i.offset] = *m;
  // `setjmp` and `_setjmp` load the mask argument and jump on; import stubs
  // only jump on.
  for (auto& [a, f] : all) {
    if (f.size() > 4 || s.setjmp.count(a)) continue;
    Unpacked code(f, img);
    std::optional<SaveMask> mask;
    for (auto& [at, i] : f.insns) {
      if (i.d.mnemonic == M(XOR) && i.op[0].reg.value == ZYDIS_REGISTER_ESI && i.op[1].reg.value == ZYDIS_REGISTER_ESI) mask = SaveMask::No;
      if (i.d.mnemonic == M(MOV) && i.op[0].reg.value == ZYDIS_REGISTER_ESI && i.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) mask = i.op[1].imm.value.u ? SaveMask::Yes : SaveMask::No;
      if (i.d.meta.category != ZYDIS_CATEGORY_UNCOND_BR) continue;
      if (auto to = s.setjmpCall(i)) s.setjmp[a] = mask && *to == SaveMask::Argument ? *mask : *to;
    }
  }
  return s;
}

}  // namespace monarch
