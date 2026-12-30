// Exercises the hand-written loops of an unmodified x86-64 libgmp.so.10. Some of them are
// entered from the function before by a jump into the middle, which compilers do not do.
// The native build loads the library with dlopen, the ARM64 build calls the recompiled code.
#include "../common/guest_library.h"

#ifndef __x86_64__
const MonarchNative natives[] = {NATIVE(malloc), NATIVE(free), NATIVE(memcpy), NATIVE(memset)};
const size_t nativeCount = sizeof natives / sizeof natives[0];
#endif

int main(int argc, char** argv) {
  if (!setup(argc, argv)) { fputs("setup failed\n", stderr); return 1; }
  U64 seed = 88172645463325252ull;
  auto rnd = [&] { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
  std::vector<U64> a(40), b(40), out(80);
  // Not here: the other functions whose names end in "nc", which jump into the next function with a carry
  // in the flags. Contracts do not pass flags on.
  // The last argument is the carry that comes in, where the function takes one.
  struct { const char* name; bool number, carry; } functions[] = {
    {"__gmpn_mul_1", true, false}, {"__gmpn_mul_1c", true, true}, {"__gmpn_addmul_1", true, false}, {"__gmpn_submul_1", true, false},
    {"__gmpn_add_n", false, false}, {"__gmpn_sub_n", false, false},
  };
  // Every length enters the unrolled loops at another place.
  for (auto& f : functions)
    for (U64 n = 1; n <= 24; n++) {
      for (auto* v : {&a, &b, &out}) for (auto& x : *v) x = rnd();
      std::vector<U64> args{(U64)out.data(), (U64)a.data()};
      if (f.number) { args.push_back(n); args.push_back(rnd()); } else { args.push_back((U64)b.data()); args.push_back(n); }
      if (f.carry) args.push_back(rnd() & 1);
      U64 r = callGuest(f.name, args), h = r;
      for (U64 x : out) h = (h ^ x) * 1099511628211ull;
      printf("%-18s %2llu words: returns %016llx, memory %016llx\n", f.name, (unsigned long long)n, (unsigned long long)r, (unsigned long long)h);
    }
  finish(argc, argv);
}
