// Exercises an unmodified x86-64 libz.so.1. The native build loads it with
// dlopen, the ARM64 build calls the recompiled code. Both print the same lines
// when every compressed byte and checksum is identical.
#include "../common/guest_library.h"

#ifndef __x86_64__
const MonarchNative natives[] = {NATIVE(malloc), NATIVE(free), NATIVE(memcpy), NATIVE(memset), NATIVE(memmove)};
const size_t nativeCount = sizeof natives / sizeof natives[0];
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
    printf("%-6s crc32 %08llx adler32 %08llx\n", name.c_str(), callGuest("crc32", {0, (U64)data.data(), data.size()}), callGuest("adler32", {1, (U64)data.data(), data.size()}));
    for (int level : {0, 1, 3, 6, 9})
      for (int strategy : {0, 1, 2, 3, 4}) {
        if (strategy && level != 6) continue;
        std::vector<uint8_t> out(callGuest("compressBound", {data.size()}) + 64 + data.size() / 4);
        Stream z{};
        z.in = data.data(); z.availIn = (uint32_t)data.size(); z.out = out.data(); z.availOut = (uint32_t)out.size();
        int r1 = (int)callGuest("deflateInit2_", {(U64)&z, (U64)level, 8, 31, 8, (U64)strategy, (U64)"1.2.11", sizeof z});  // 31: gzip header
        int r2 = (int)callGuest("deflate", {(U64)&z, 4});
        out.resize(z.totalOut);
        int r3 = (int)callGuest("deflateEnd", {(U64)&z});
        // Inflate in small, uneven pieces to walk through the state machine.
        std::vector<uint8_t> back(data.size() + 1);
        Stream y{};
        y.in = out.data();
        int r4 = (int)callGuest("inflateInit2_", {(U64)&y, 47, (U64)"1.2.11", sizeof y}), r5 = 0;
        size_t fed = 0;
        for (int step = 0; r5 == 0 && step < 1000000; step++) {
          uint32_t more = (uint32_t)std::min<size_t>(1 + (step * 37) % 997, out.size() - fed);
          if (!y.availIn) { y.availIn = more; fed += more; }
          y.out = back.data() + y.totalOut; y.availOut = (uint32_t)std::min<size_t>(1 + (step * 91) % 4096, back.size() - y.totalOut);
          r5 = (int)callGuest("inflate", {(U64)&y, 0});
          if (r5 == -5 && fed < out.size()) r5 = 0;
        }
        callGuest("inflateEnd", {(U64)&y});
        back.resize(y.totalOut);
        bool same = back == data;
        bad += !same;
        printf("%-6s level %d strategy %d: %zu bytes, hash %016llx, codes %d %d %d %d %d, round trip %s\n", name.c_str(), level, strategy, out.size(), (unsigned long long)fnv(out), r1, r2, r3, r4, r5, same ? "ok" : "WRONG");
      }
  }
  finish(argc, argv);
  return bad != 0;
}
