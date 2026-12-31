#pragma once
#include <functional>
#include <string>
#include <vector>

#include "emit.h"

namespace monarch {

// Translates a program and every library it needs, without tools of a PC: this
// is what the phone runs. tools/recompile.py does the same with the linker of
// the PC, and also for what a developer needs. If the files are drafts and the program
// ran since the last time, the functions it spent its time in are translated again.
struct InstallOptions {
  BuildOptions build;
  std::string root;      // where the files of an x86-64 Linux system are, "" for the real root
  std::string modules;   // gets one <hash>.so for each file; finished ones are not made again
  std::string ready;     // files made earlier, for example system libraries that come with the app; may be ""
  std::string builtins;  // library with the 128-bit division of the ARM compiler: libgcc.a or compiler-rt
  // The file at work and how much of everything is done, 0 to 1. Any thread may call it.
  std::function<void(const std::string& file, double done)> progress;
};

struct InstallReport {
  size_t files = 0, built = 0;
  size_t refined = 0;         // functions of drafts that now have good code
  uint64_t instructions = 0;  // x86, in the files that were built now
  double seconds = 0;
};

// The files that the system loader of the program maps, itself included, each
// after those it needs.
std::vector<std::string> filesOf(const std::vector<std::string>& programs, const std::string& root);

// Translates the code at `address` of one file, which install() did not find, into <hash>.more-<address>.so.
void installPiece(const std::string& file, uint64_t address, const InstallOptions&);

InstallReport install(const std::vector<std::string>& programs, const InstallOptions&);

}  // namespace monarch
