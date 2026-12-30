#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace llvm { class Module; }

namespace monarch {

// A program spends its time in a few of its functions. A draft leaves these to LLVM and
// makes the code of all others with TPDE, which goes over a function just once: ten times
// as fast, for code that needs twice as many instructions. See docs/architecture.md 4.4.

// Moves the functions that LLVM has to translate into a module of their own: those that
// start at an address in `hot`, and those that TPDE has no code for. Null without any.
std::unique_ptr<llvm::Module> takeForLlvm(llvm::Module&, const std::set<uint64_t>& hot);

// Lets the functions count the instructions they execute, for writeCounts() in the runtime.
// `functions` are the addresses of all functions of the file, sorted.
void addCounters(llvm::Module&, const std::vector<uint64_t>& functions);

// Makes an object file. False if TPDE could not do it: LLVM still can, from the same module.
bool draft(llvm::Module&, std::string& object);

}  // namespace monarch
