#pragma once
#include <functional>
#include <string>
#include <vector>

#include "emit.h"

namespace monarch {

// Translates a program and every library it needs, without tools of a PC: this
// is what the phone runs. tools/recompile.py does the same with the linker of
// the PC, and also for what a developer needs.
struct InstallOptions {
  BuildOptions build;
  std::string root;      // where the files of an x86-64 Linux system are, "" for the real root
  std::string modules;   // gets one <hash>.so for each file; finished ones are not made again
  std::string builtins;  // library with the 128-bit division of the ARM compiler: libgcc.a or compiler-rt
  // The file at work and how much of everything is done, 0 to 1. Any thread may call it.
  std::function<void(const std::string& file, double done)> progress;
};

struct InstallReport {
  size_t files = 0, built = 0;
  uint64_t instructions = 0;  // x86, in the files that were built now
  double seconds = 0;
};

// The files that the system loader of the program maps, itself included, each
// after those it needs.
std::vector<std::string> filesOf(const std::vector<std::string>& programs, const std::string& root);

InstallReport install(const std::vector<std::string>& programs, const InstallOptions&);

}  // namespace monarch
