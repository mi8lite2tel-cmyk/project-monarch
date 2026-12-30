#pragma once
#include "kernel.h"

namespace host {

// Answers the trapped calls of this process from now on.
void catchCalls();
// Has every call that the host must see sent to that handler, for this process and all that it
// starts. Zero or an error of the kernel.
long installFilter();

// execve() for a file name of the program: the host starts again and loads that file.
// Comes back only with an error.
long execute(const char* path, char* const* arguments, char* const* environment);

}  // namespace host
