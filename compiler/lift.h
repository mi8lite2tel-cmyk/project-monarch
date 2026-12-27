#pragma once
#include <llvm/IR/Module.h>

#include <set>
#include <stdexcept>
#include <string>

#include "cfg.h"
#include "contracts.h"

namespace monarch {

struct LiftOptions {
  bool tso = true;         // keep x86 memory ordering
  bool junk = false;       // fill registers that should not matter with a pattern instead of leaving them undefined
  bool holes = false;      // an unsupported instruction only stops the path that reaches it
  bool keepFlags = false;  // pass flags across function boundaries (tests only)
  std::set<uint64_t> misaligned;  // image offsets of instructions seen with misaligned addresses
};

struct LiftStats {
  uint64_t instructions = 0;
  uint64_t heap = 0, stack = 0, constant = 0;  // explicit memory accesses by class
  uint64_t misaligned = 0;  // ordered accesses built for any alignment because of the profile
  uint64_t indirectJumps = 0, resolvedJumps = 0, importStubs = 0;

  LiftStats& operator+=(const LiftStats& o) {
    instructions += o.instructions; heap += o.heap; stack += o.stack; constant += o.constant;
    misaligned += o.misaligned; indirectJumps += o.indirectJumps; resolvedJumps += o.resolvedJumps; importStubs += o.importStubs;
    return *this;
  }
};

struct LiftError : std::runtime_error { using runtime_error::runtime_error; };

std::string functionName(uint64_t addr);  // void(GuestState*), for callers that do not know the function
std::string bodyName(uint64_t addr);      // native signature derived from its contract
llvm::GlobalVariable* imageSymbol(llvm::Module&);

// Translates one function. Throws LiftError for instructions that are not supported yet.
llvm::Function* liftFunction(llvm::Module&, const ElfImage&, const Function&, const Contracts&, const LiftOptions&, LiftStats&);

}  // namespace monarch
