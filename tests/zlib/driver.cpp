// Exercises an unmodified x86-64 libz.so.1. The native build loads it with
// dlopen, the ARM64 build calls the recompiled code. Both print the same lines
// when every compressed byte and checksum is identical.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using U64 = uint64_t;
uint64_t callZ(const char* name, std::vector<U64> args);

#ifdef __x86_64__
#include <dlfcn.h>
static void* lib;
static bool setup(int, char** argv) { lib = dlopen(argv[1], RTLD_NOW); return lib; }
uint64_t callZ(const char* name, std::vector<U64> a) {
  auto fn = (U64(*)(U64, U64, U64, U64, U64, U64, U64, U64))dlsym(lib, name);
  a.resize(8);
  return fn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}
#else
#include <map>
#include "../../runtime/guest_state.h"
static GuestState G;
static std::map<std::string, uint64_t> exports;
static uint64_t arg(GuestState* s, int i) { static const int r[] = {G_RDI, G_RSI, G_RDX, G_RCX}; return s->gpr[r[i]]; }
#define NATIVE(name, expr) {#name, [](GuestState* s) { s->gpr[G_RAX] = (uint64_t)(expr); }}
static const MonarchNative natives[] = {
    NATIVE(malloc, malloc(arg(s, 0))),
    NATIVE(free, (free((void*)arg(s, 0)), 0)),
    NATIVE(memcpy, memcpy((void*)arg(s, 0), (void*)arg(s, 1), arg(s, 2))),
    NATIVE(memset, memset((void*)arg(s, 0), (int)arg(s, 1), arg(s, 2))),
    NATIVE(memmove, memmove((void*)arg(s, 0), (void*)arg(s, 1), arg(s, 2))),
};
static bool setup(int argc, char** argv) {
  FILE* f = argc > 1 ? fopen(argv[1], "r") : nullptr;
  if (!f) return false;
  char name[128]; unsigned long long off;
  while (fscanf(f, "%llx %127s", &off, name) == 2) { if (char* at = strchr(name, '@')) *at = 0; exports[name] = off; }
  fclose(f);
  monarch_init(natives, sizeof natives / sizeof natives[0]);
  static uint8_t stack[1 << 20], tls[256];
  G.gpr[G_RSP] = (uint64_t)(stack + sizeof stack - 64);
  G.fs_base = (uint64_t)tls;
  return true;
}
uint64_t callZ(const char* name, std::vector<U64> a) {
  return monarch_call(&G, (uint64_t)__monarch_image + exports.at(name), (int)a.size(), a.data());
}
#endif

struct Stream { const uint8_t* in; uint32_t availIn; U64 totalIn; uint8_t* out; uint32_t availOut; U64 totalOut; const char* msg; void* state; void *zalloc, *zfree, *opaque; int dataType; U64 adler, reserved; };
static_assert(sizeof(Stream) == 112);

static U64 fnv(const std::vector<uint8_t>& v) { U64 h = 14695981039346656037ull; for (auto c : v) h = (h ^ c) * 1099511628211ull; return h; }

int main(int argc, char** argv) {
  if (!setup(argc, argv)) { fputs("setup failed\n", stderr); return 1; }
  U64 seed = 88172645463325252ull;
  auto rnd = [&] { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
  std::vector<std::pair<std::string, std::vector<uint8_t>>> inputs;
  inputs.push_back({"empty", {}});
  inputs.push_back({"zeros", std::vector<uint8_t>(100000)});
  std::vector<uint8_t> noise(70000), text;
  for (auto& c : noise) c = uint8_t(rnd());
  static const char* words[] = {"truck ", "road ", "x86 ", "cargo\n", "monarch ", "engine ", "0x7f", " "};
  while (text.size() < 300000) { auto w = words[rnd() % 8]; text.insert(text.end(), w, w + strlen(w)); if (rnd() % 9 == 0) text.push_back(uint8_t(rnd())); }
  std::vector<uint8_t> mixed;
  for (int i = 0; i < 40; i++) { auto& s = i % 2 ? noise : text; size_t n = rnd() % 5000, o = rnd() % (s.size() - n); mixed.insert(mixed.end(), s.begin() + o, s.begin() + o + n); }
  inputs.push_back({"noise", noise}); inputs.push_back({"text", text}); inputs.push_back({"mixed", mixed});

  int bad = 0;
  for (auto& [name, data] : inputs) {
    printf("%-6s crc32 %08llx adler32 %08llx\n", name.c_str(), callZ("crc32", {0, (U64)data.data(), data.size()}), callZ("adler32", {1, (U64)data.data(), data.size()}));
    for (int level : {0, 1, 3, 6, 9})
      for (int strategy : {0, 1, 2, 3, 4}) {
        if (strategy && level != 6) continue;
        std::vector<uint8_t> out(callZ("compressBound", {data.size()}) + 64 + data.size() / 4);
        Stream z{};
        z.in = data.data(); z.availIn = (uint32_t)data.size(); z.out = out.data(); z.availOut = (uint32_t)out.size();
        int r1 = (int)callZ("deflateInit2_", {(U64)&z, (U64)level, 8, 31, 8, (U64)strategy, (U64)"1.2.11", sizeof z});  // 31: gzip header
        int r2 = (int)callZ("deflate", {(U64)&z, 4});
        out.resize(z.totalOut);
        int r3 = (int)callZ("deflateEnd", {(U64)&z});
        // Inflate in small, uneven pieces to walk through the state machine.
        std::vector<uint8_t> back(data.size() + 1);
        Stream y{};
        y.in = out.data();
        int r4 = (int)callZ("inflateInit2_", {(U64)&y, 47, (U64)"1.2.11", sizeof y}), r5 = 0;
        size_t fed = 0;
        for (int step = 0; r5 == 0 && step < 1000000; step++) {
          uint32_t more = (uint32_t)std::min<size_t>(1 + (step * 37) % 997, out.size() - fed);
          if (!y.availIn) { y.availIn = more; fed += more; }
          y.out = back.data() + y.totalOut; y.availOut = (uint32_t)std::min<size_t>(1 + (step * 91) % 4096, back.size() - y.totalOut);
          r5 = (int)callZ("inflate", {(U64)&y, 0});
          if (r5 == -5 && fed < out.size()) r5 = 0;
        }
        callZ("inflateEnd", {(U64)&y});
        back.resize(y.totalOut);
        bool same = back == data;
        bad += !same;
        printf("%-6s level %d strategy %d: %zu bytes, hash %016llx, codes %d %d %d %d %d, round trip %s\n", name.c_str(), level, strategy, out.size(), (unsigned long long)fnv(out), r1, r2, r3, r4, r5, same ? "ok" : "WRONG");
      }
  }
#ifndef __x86_64__
  fprintf(stderr, "repaired misaligned accesses: %llu\n", (unsigned long long)monarch_unaligned_count());
  if (argc > 2) monarch_write_misaligned(argv[2]);
#endif
  return bad != 0;
}
