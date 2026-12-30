// The file system that the programs see. Everything lies in one folder of the app, the root.
#pragma once
#include "kernel.h"

namespace host {

struct Settings {
  char root[512];        // without a slash at the end, as getcwd() would give it
  size_t rootLength;
  char program[kPath];   // what /proc/self/exe has to say
};
extern Settings g_settings;

// Where the file `path` of a program really is. Gives `path` itself if nothing has to change.
// Null: the name got too long.
const char* realPath(const char* path, Text<kPath>& buffer);
// The other direction, for names that come from the kernel.
const char* programPath(const char* path);

// A file of the programs in memory, made of zeros if nobody has it yet. Null if that goes wrong.
void* mapShared(const char* path, size_t size);

long readLink(int folder, const char* path, char* to, size_t size);

}  // namespace host
