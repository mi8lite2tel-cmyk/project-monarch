// monarch-run: starts a recompiled x86-64 program on ARM64 Linux.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>

#include "../runtime/internal.h"

int main(int argc, char** argv) try {
  if (argc < 3) {
    fputs("usage: monarch-run <directory with recompiled files> <x86-64 program> [arguments]\n", stderr);
    return 2;
  }
  monarch_runtime::setModuleDirectory(argv[1]);
  monarch_runtime::loadProgram(argv[2], argc - 2, argv + 2, environ);
  monarch_runtime::runProgram();
} catch (std::exception& e) {
  fprintf(stderr, "monarch-run: %s\n", e.what());
  return 1;
}
