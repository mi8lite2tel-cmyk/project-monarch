// Takes its memory like Java on the phone, then looks whether a program without -pie still finds its place.
#include <sys/mman.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "../../runtime/low.h"

using namespace monarch_runtime;

int main(int argc, char** argv) {
  const bool game = argc > 1 && !strcmp(argv[1], "free");
  if (argc != (game ? 8 : 7) || (game && strcmp(argv[7], "two words"))) return puts("wrap.sh has changed the arguments"), 1;
  void* const wanted = reinterpret_cast<void*>(0x2000000);
  const size_t size = 512 << 20;
  void* const heap = mmap(wanted, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (heap == MAP_FAILED || (heap == wanted) == game) return printf("Java's objects are at %p\n", heap), 1;
  if (!game) return getenv(kLowIsKept) != nullptr;
  if (!getenv(kLowIsKept) || getenv("LD_PRELOAD")) return puts("the variables are wrong"), 1;
  const size_t place = kHighest - kLowest;
  void* const lowest = reinterpret_cast<void*>(kLowest);
  if (munmap(lowest, place) || mmap(lowest, place, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != lowest) return puts("the place is not free"), 1;
}
