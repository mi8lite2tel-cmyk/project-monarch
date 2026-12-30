#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <vector>

#include "cfg.h"
#include "special.h"

namespace monarch {

// Bits 0-15 are the general registers in encoding order, 16-31 are xmm0-xmm15.
using RegSet = uint32_t;
constexpr RegSet gprBit(int i) { return RegSet(1) << i; }
constexpr RegSet xmmBit(int i) { return RegSet(1) << (16 + i); }
constexpr RegSet kGeneralRegs = 0x0000ffffu, kVectorRegs = 0xffff0000u, kAllRegs = kGeneralRegs | kVectorRegs;
// All 32 bits are taken. The flags are not among them: no compiler expects them to survive
// a call or a return, and LiftOptions::keepFlags is there for code that does. The registers
// of AVX-512 will need a wider type, and Flow::Step in contracts.cpp says so when it changes.
static_assert(gprBit(15) < xmmBit(0) && (kGeneralRegs & kVectorRegs) == 0 && kAllRegs == RegSet(~RegSet(0)));

// The System V x86-64 convention. It is only relied on where the callee is not
// known: indirect calls, imports, and code monarchc could not analyse.
constexpr RegSet kReturnRegs = gprBit(0) | gprBit(2) | xmmBit(0) | xmmBit(1);
constexpr RegSet kCalleeSaved = gprBit(3) | gprBit(4) | gprBit(5) | gprBit(12) | gprBit(13) | gprBit(14) | gprBit(15);
constexpr RegSet kArgumentRegs = gprBit(7) | gprBit(6) | gprBit(2) | gprBit(1) | gprBit(8) | gprBit(9) | gprBit(0) | gprBit(10) | (kVectorRegs & 0x00ff0000u);

// What one function really needs from its callers and gives back to them.
struct Contract {
  bool proven = false;          // stack balance and return address verified on every path
  bool usesReturnAddress = false;
  bool addressTaken = false;    // reachable from unknown callers, needs a GuestState entry
  bool called = false;          // has direct callers
  RegSet in = 0;                // registers it receives
  RegSet out = 0;               // registers it returns
  RegSet writes = 0;            // registers whose value may differ after the call
  bool offered = false;         // other files may call it with this contract
  uint64_t importSlot = 0;      // the function is only `jmp [slot]`
  std::set<uint64_t> elided;    // saves and restores of registers it never uses otherwise
  bool onlyEntry() const { return addressTaken && !called && !offered; }  // nobody uses the contract to call it
};

struct RegEffect { RegSet strong = 0, weak = 0, def = 0; };
RegEffect effectOf(const Insn&);

struct ContractOptions {
  unsigned jobs = 1;
  Specials specials;
  bool observeAll = false;  // unknown callers look at every register (instruction tests)
  std::map<uint64_t, bool> usesReturnAddress;  // slots of imported functions, where this is known
  std::map<uint64_t, uint64_t> ownSlots;       // slots that normally hold an exported function of this file
};

struct Contracts {
  std::map<uint64_t, Contract> functions;
  Specials specials;
  bool returnAddressMatters = false;  // some function with unknown callers looks at its return address
  // What the function behind a slot is expected to look like. The runtime
  // checks it before the first call, see monarch_import.
  std::map<uint64_t, Contract> slots;
  // Function -> parts of it that the x86 compiler moved elsewhere, for buildCfg().
  std::map<uint64_t, std::set<uint64_t>> joined;
  const Contract* proven(uint64_t a) const {
    auto it = functions.find(a);
    return it != functions.end() && it->second.proven ? &it->second : nullptr;
  }
};

// Whole-program analysis. May extend functions with code fragments that the
// x86 compiler moved elsewhere. `unsupported` are functions left to the fallback.
Contracts deriveContracts(const ElfImage&, std::map<uint64_t, Function>&, const std::set<uint64_t>& unsupported, const ContractOptions&);

}  // namespace monarch
