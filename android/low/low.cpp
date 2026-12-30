// The first library of a game's process. Java takes 512 MB for its objects as soon as it starts, at
// 0x2000000, in the middle of where a program without -pie has to be. With this library loaded
// before it (wrap.sh) the place is taken already, and Java looks for another one.
#include <stdlib.h>
#include <sys/mman.h>

#include "../../runtime/low.h"

__attribute__((constructor)) static void keep() {
  unsetenv("LD_PRELOAD");  // not for the programs that this process starts
  void* const at = reinterpret_cast<void*>(monarch_runtime::kLowest);
  void* const got = mmap(at, monarch_runtime::kHighest - monarch_runtime::kLowest, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (got == at) setenv(monarch_runtime::kLowIsKept, "1", 1);
}
