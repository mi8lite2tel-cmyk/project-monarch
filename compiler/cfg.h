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

// What the compiler needs of a decoded instruction. The names follow Zydis, but
// its own structures take over a kilobyte per instruction, and a large game has
// fifteen million of them in memory at once.
struct Operand {
  struct Memory {
    ZydisRegister base : 16, index : 16, segment : 16;
    unsigned scale : 8;
    struct { int64_t value; } disp;
  };
  struct Immediate {
    bool is_relative;
    union { uint64_t u; int64_t s; } value;
  };
  ZydisOperandType type : 8 = ZYDIS_OPERAND_TYPE_UNUSED;
  ZydisOperandVisibility visibility : 8 = ZYDIS_OPERAND_VISIBILITY_INVALID;
  ZydisElementType element_type : 8 = ZYDIS_ELEMENT_TYPE_INVALID;
  uint8_t actions = 0;
  uint16_t size = 0;
  struct { ZydisRegister value : 16; } reg = {ZYDIS_REGISTER_NONE};
  union {
    Memory mem;
    Immediate imm = {};
  };
};

struct Insn {
  struct Details {
    ZydisMnemonic mnemonic : 16;
    unsigned length : 8, operand_count : 8, operand_count_visible : 8, operand_width : 8, address_width : 8;
    struct { ZydisInstructionCategory category : 16; ZydisBranchType branch_type : 16; } meta;
    uint64_t attributes;
  };
  // Indexing past the last operand gives an unused one.
  class Operands {
   public:
    Operands() = default;
    Operands(const ZydisDecodedOperand* from, unsigned count);
    static Operands jump(int64_t distance);
    const Operand& operator[](unsigned i) const { return i < list_.size() ? list_[i] : kNone; }
   private:
    static const Operand kNone;
    std::vector<Operand> list_;
  };
  uint64_t addr = 0;
  Details d{};
  Operands op;
  bool startsThread = false;  // a clone system call: the new thread continues after it
  uint64_t next() const { return addr + d.length; }
  // Target of a direct branch or call.
  std::optional<uint64_t> target() const;
  // Where an indirect branch or call reads its target, if that address is fixed; else 0.
  uint64_t slot() const {
    return op[0].type == ZYDIS_OPERAND_TYPE_MEMORY && op[0].mem.base == ZYDIS_REGISTER_RIP ? next() + op[0].mem.disp.value : 0;
  }
};

struct Function {
  uint64_t entry = 0;
  std::map<uint64_t, Insn> insns;                       // empty while the function is packed
  std::set<uint64_t> leaders;                           // first instruction of each basic block
  std::map<uint64_t, std::vector<uint64_t>> switches;   // indirect jump -> known targets
  std::set<uint64_t> openJumps;                         // switches whose list is a guess: the jump may also leave the function
  std::set<uint64_t> privateStack;                      // instructions whose memory operand is a private stack slot
  bool frameEscapes = false;
  std::map<uint64_t, uint64_t> pads;                    // call -> code that handles its exceptions, 0: they must not get out
  std::set<uint64_t> callees;                           // direct calls and tail jumps
  std::set<uint64_t> threadStarts;                      // where threads created here begin
  std::string error;                                    // set when the code cannot be followed
  uint64_t errorAt = 0;

  // All instructions of a large game take four gigabytes, more than a phone can
  // spare. pack() keeps only where they lie, and unpack() decodes them again.
  void pack();
  void unpack(const ElfImage&);
  size_t size() const { return insns.empty() ? packedSize : insns.size(); }

 private:
  std::vector<Range> runs;    // instructions that follow one another
  std::vector<Insn> special;  // those that decoding alone does not give back
  size_t packedSize = 0;
};

// Unpacks a function for as long as this object lives.
class Unpacked {
 public:
  Unpacked(Function& f, const ElfImage& img) : f(f), pack(f.insns.empty()) { f.unpack(img); }
  ~Unpacked() { if (pack) f.pack(); }
  Unpacked(const Unpacked&) = delete;
  Unpacked& operator=(const Unpacked&) = delete;

 private:
  Function& f;
  bool pack;
};

// Follows control flow from `entry`, including compiler-split cold parts.
// `inlined` lists jump targets that belong to this function although they have
// an unwind entry of their own.
Function buildCfg(const ElfImage&, uint64_t entry, const std::set<uint64_t>& inlined = {});

}  // namespace monarch
