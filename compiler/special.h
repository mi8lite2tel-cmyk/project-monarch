// Functions that monarchc does not translate instruction by instruction because
// they work on the machine stack itself, which recompiled code does not share.
#pragma once
#include <map>
#include <optional>
#include <string>

#include "cfg.h"

namespace monarch {

// How a setjmp-like function decides whether to save the signal mask.
enum class SaveMask { No, Yes, Argument };

struct Specials {
  // Functions, and import slots that will point at such functions.
  std::map<uint64_t, SaveMask> setjmp;
  // Function -> routine of the runtime that takes its place.
  std::map<uint64_t, std::string> replaced;

  std::optional<SaveMask> setjmpCall(const Insn& call) const {
    auto to = call.target();
    if (!to && call.op[0].type == ZYDIS_OPERAND_TYPE_MEMORY && call.op[0].mem.base == ZYDIS_REGISTER_RIP) to = call.next() + call.op[0].mem.disp.value;
    if (!to) return {};
    auto it = setjmp.find(*to);
    return it == setjmp.end() ? std::nullopt : std::optional(it->second);
  }
};

Specials findSpecials(const ElfImage&, const std::map<uint64_t, Function>&);

}  // namespace monarch
