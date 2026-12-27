#pragma once
#include <Zydis/Zydis.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "elf_image.h"

namespace monarch {

enum class MemClass : uint8_t { Heap, Stack, Const };

struct Insn {
  uint64_t addr = 0;
  ZydisDecodedInstruction d;
  ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT];
  uint64_t next() const { return addr + d.length; }
  // Target of a direct branch or call.
  std::optional<uint64_t> target() const;
  std::string text() const;
};

struct Function {
  uint64_t entry = 0;
  std::map<uint64_t, Insn> insns;
  std::set<uint64_t> leaders;                           // first instruction of each basic block
  std::map<uint64_t, std::vector<uint64_t>> switches;   // indirect jump -> known targets
  std::set<uint64_t> privateStack;                      // instructions whose memory operand is a private stack slot
  bool frameEscapes = false;
  std::set<uint64_t> callees;                           // direct calls and tail jumps
  std::string error;                                    // set when the code cannot be followed
};

// Follows control flow from `entry`, including compiler-split cold parts.
Function buildCfg(const ElfImage&, uint64_t entry);

bool isTailJump(const ElfImage&, const Function&, uint64_t target);

}  // namespace monarch
