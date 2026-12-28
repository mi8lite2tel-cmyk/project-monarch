// Calls functions of an x86-64 library by name: the original through dlopen in
// a native build, the recompiled code in an ARM64 build.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using U64 = uint64_t;

#ifdef __x86_64__
#include <dlfcn.h>
static void* lib;
static bool setup(int, char** argv) { lib = dlopen(argv[1], RTLD_NOW); return lib; }
static U64 callGuest(const char* name, std::vector<U64> a) {
  auto fn = (U64(*)(U64, U64, U64, U64, U64, U64, U64, U64))dlsym(lib, name);
  a.resize(8);
  return fn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}
static void finish(int, char**) {}
#else
#include "../../runtime/guest_state.h"
static GuestState G;
static std::map<std::string, uint64_t> exports;

// Bridges a native libc function with integer and pointer arguments.
template <class R, class... A, size_t... I>
static R invoke(R (*f)(A...), GuestState* s, std::index_sequence<I...>) {
  static const int r[] = {G_RDI, G_RSI, G_RDX, G_RCX, 8, 9};
  return f((A)(s->gpr[r[I]])...);
}
template <class R, class... A>
static void bridge(R (*f)(A...), GuestState* s) {
  if constexpr (std::is_void_v<R>) invoke(f, s, std::index_sequence_for<A...>());
  else s->gpr[G_RAX] = (uint64_t)invoke(f, s, std::index_sequence_for<A...>());
}
#define NATIVE_AS(name, fn) {#name, [](GuestState* s) { bridge(&fn, s); }}
#define NATIVE(name) NATIVE_AS(name, name)
extern "C" MonarchModule monarch_module;
extern const MonarchNative natives[];
extern const size_t nativeCount;

static bool setup(int argc, char** argv) {
  FILE* f = argc > 1 ? fopen(argv[1], "r") : nullptr;
  if (!f) return false;
  char name[128]; unsigned long long off;
  while (fscanf(f, "%llx %127s", &off, name) == 2) { if (char* at = strchr(name, '@')) *at = 0; exports[name] = off; }
  fclose(f);
  monarch_init(&monarch_module, natives, nativeCount);
  static uint8_t stack[1 << 20], tls[256];
  G.gpr[G_RSP] = (uint64_t)(stack + sizeof stack - 64);
  G.fs_base = (uint64_t)tls;
  return true;
}
static U64 callGuest(const char* name, std::vector<U64> a) {
  return monarch_call(&G, monarch_module.base + exports.at(name), (int)a.size(), a.data());
}
static void finish(int argc, char** argv) {
  fprintf(stderr, "repaired misaligned accesses: %llu\n", (unsigned long long)monarch_unaligned_count());
  if (argc > 2) monarch_write_misaligned(argv[2]);
}
#endif
