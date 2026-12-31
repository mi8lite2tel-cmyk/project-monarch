#pragma once
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "elf_image.h"
#include "lift.h"

namespace monarch {

struct BuildOptions {
  LiftOptions lift;
  std::string outputDir;                 // empty: analyse only
  // Leave the x86 file out of the result: the system loader of the program maps
  // it and applies its relocations, see runtime/program.cpp.
  bool program = false;
  // Contracts of the libraries this file needs, in the order the system loader
  // searches them. Every build writes one to <outputDir>/contracts.txt.
  std::vector<std::string> needs;
  std::string triple = "aarch64-linux-android30";
  std::string cpu = "cortex-x1";
  unsigned jobs = 0;
  // Quick code instead of good code, except for the functions at these addresses.
  bool draft = false;
  std::set<uint64_t> hot;
  bool dumpIr = false;
  bool check = true;  // let LLVM verify what the lifter made
  // Objects that an earlier run with the same input left in outputDir are kept.
  bool resume = false;
  std::function<void(double)> progress;  // 0 to 1, called by any thread
};

struct BuildReport {
  size_t functions = 0, lifted = 0, objects = 0;
  size_t drafts = 0;                            // functions with quick code
  size_t proven = 0, dropped = 0, entries = 0;  // see contracts.h
  size_t imports = 0, expected = 0;             // imported functions, and those whose contract is known
  double averageIn = 0, averageOut = 0;
  LiftStats stats;
  struct Failure { size_t functions = 0; uint64_t example = 0; };
  std::map<std::string, Failure> failures;  // by reason
  double seconds = 0;
};

BuildReport build(const ElfImage&, const BuildOptions&);

// Translates some functions of a draft again, now with LLVM, into <outputDir>/<name>-<n>.o.
// outputDir is the one of the draft. The linker takes the new functions instead of the old ones.
void refine(const ElfImage&, const BuildOptions&, const std::vector<uint64_t>& functions, const std::string& name);

// Translates the code at `entry`, which build() did not find, for a file of its own beside the finished one:
// <outputDir>/piece.o. What it calls comes along if the finished file has no entry for it. `analysis` is the
// one of a draft; without it that is not known, and more comes along.
void translatePiece(const ElfImage&, const BuildOptions&, uint64_t entry, const std::string& analysis);

// Adds a profile of misaligned accesses, see docs/architecture.md 6.4. Each line
// holds the image offset of an instruction, or an address and a kind of access: "1234 l4".
void readMisaligned(const std::string& path, LiftOptions&);

// Each line starts with the address of a function, in hexadecimal digits.
void readHot(const std::string& path, std::set<uint64_t>&);

}  // namespace monarch
