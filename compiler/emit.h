#pragma once
#include <string>
#include <vector>

#include "elf_image.h"
#include "lift.h"

namespace monarch {

struct BuildOptions {
  LiftOptions lift;
  std::string outputDir;                 // empty: analyse only
  std::string triple = "aarch64-linux-android30";
  std::string cpu = "cortex-x1";
  unsigned jobs = 0;
  bool dumpIr = false;
};

struct BuildReport {
  size_t functions = 0, lifted = 0, objects = 0;
  size_t proven = 0, dropped = 0, entries = 0;  // see contracts.h
  double averageIn = 0, averageOut = 0;
  LiftStats stats;
  std::map<std::string, size_t> failures;  // reason -> number of functions
  double seconds = 0;
};

BuildReport build(const ElfImage&, const BuildOptions&);

}  // namespace monarch
