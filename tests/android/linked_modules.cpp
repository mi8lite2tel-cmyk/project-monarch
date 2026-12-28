// Stands in for the system loader, which a static Android program does not have:
// files.inc lists the recompiled files that are linked into it.
#include <dlfcn.h>

#include <cstring>

struct MonarchModule;
#define FILE(hash) extern "C" MonarchModule* monarch_export_##hash;
#include "files.inc"
#undef FILE

extern "C" {

void* dlopen(const char* path, int) {
#define FILE(hash) if (strstr(path, #hash)) return &monarch_export_##hash;
#include "files.inc"
#undef FILE
  return nullptr;
}
void* dlsym(void* library, const char*) { return library; }
char* dlerror() { return nullptr; }
int dladdr(const void*, Dl_info*) { return 0; }

}  // extern "C"
