// The TCP connections of the programs. Android hides /proc/net/tcp from apps, but Steam lets a program
// in only after it has looked there (with lsof) whose connection it is.
#pragma once
#include "kernel.h"

namespace host {

// After connect(), listen() and accept() that went well.
void rememberSocket(long socket);
// An open file with what the kernel would say in /proc/net/tcp or tcp6, as far as the programs of
// this root made it. -ENOENT: `path` is none of the two.
long openConnections(const char* path);

}  // namespace host
