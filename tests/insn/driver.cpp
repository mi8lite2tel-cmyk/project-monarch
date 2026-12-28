// Runs every case on deterministic random input and prints one checksum per case.
// Built twice: natively on x86-64, and for ARM64 with the recompiled cases.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/mman.h>

#include "../../runtime/guest_state.h"
extern "C" MonarchModule monarch_module;

#define T(name, flags, kind, text) extern "C" void name();
#ifdef __x86_64__
#include "cases.inc"
#endif
#undef T

struct Case { const char* name; void (*fn)(); uint32_t flags; char kind; const char* text; };
static const Case cases[] = {
#ifdef __x86_64__
#define T(name, flags, kind, text) {#name, name, flags, kind, text},
#else
#define T(name, flags, kind, text) {#name, nullptr, flags, kind, text},
#endif
#include "cases.inc"
};

static uint64_t seed;
static uint64_t rnd() {
  seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
  return seed * 0x2545f4914f6cdd1dull;
}
static uint64_t interesting() {
  static const uint64_t v[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x7fffffffffffffff, 0x8000000000000000, ~0ull, ~1ull};
  uint64_t r = rnd();
  switch (r % 4) { case 0: return v[(r >> 8) % 16]; case 1: return int64_t(int8_t(r >> 8)); default: return rnd(); }
}
template <class F> static F number() {
  static const double v[] = {0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 2.5, -2.5, 2147483647.0, 2147483648.0, -2147483648.0, -2147483649.0, -2147483648.5, 3e9, 9.3e18, -9223372036854775808.0, 1e30, 1e-30, INFINITY, -INFINITY, NAN};
  uint64_t r = rnd();
  if (r % 3 == 0) return F(v[(r >> 8) % 21]);
  return F(std::ldexp(double(int32_t(r >> 32)), int((r >> 8) % 48) - 40));
}

// Guest memory sits at the same address in both programs, so pointers compare equal.
struct Memory { alignas(4096) uint8_t buffer[4096]; uint8_t stack[4096]; uint8_t tls[4096]; };
constexpr size_t kBufferSize = 256;
extern "C" { GuestState G; uint64_t hostSp; void* target; }

#ifdef __x86_64__
// Loads the whole register state, calls the case, stores the state back.
asm(R"(
.intel_syntax noprefix
.globl enter
enter:
  push rbx; push rbp; push r12; push r13; push r14; push r15
  mov [rip+hostSp], rsp
)"
#define X(OP) OP(0) OP(1) OP(2) OP(3) OP(4) OP(5) OP(6) OP(7) OP(8) OP(9) OP(10) OP(11) OP(12) OP(13) OP(14) OP(15)
#define LD(n) "movaps xmm" #n ", [rip+G+192+16*" #n "]\n"
#define SV(n) "movaps [rip+G+192+16*" #n "], xmm" #n "\n"
X(LD) R"(
  mov eax, [rip+flagsIn]
  push rax
  popfq
  mov rax, [rip+G+0]; mov rcx, [rip+G+8]; mov rdx, [rip+G+16]; mov rbx, [rip+G+24]
  mov rbp, [rip+G+40]; mov rsi, [rip+G+48]; mov rdi, [rip+G+56]
  mov r8, [rip+G+64]; mov r9, [rip+G+72]; mov r10, [rip+G+80]; mov r11, [rip+G+88]
  mov r12, [rip+G+96]; mov r13, [rip+G+104]; mov r14, [rip+G+112]; mov r15, [rip+G+120]
  mov rsp, [rip+G+32]
  call [rip+target]
  mov [rip+G+32], rsp
  mov rsp, [rip+hostSp]
  mov [rip+G+0], rax; mov [rip+G+8], rcx; mov [rip+G+16], rdx; mov [rip+G+24], rbx
  mov [rip+G+40], rbp; mov [rip+G+48], rsi; mov [rip+G+56], rdi
  mov [rip+G+64], r8; mov [rip+G+72], r9; mov [rip+G+80], r10; mov [rip+G+88], r11
  mov [rip+G+96], r12; mov [rip+G+104], r13; mov [rip+G+112], r14; mov [rip+G+120], r15
  pushfq
  pop rax
  mov [rip+flagsIn], eax
)" X(SV) R"(
  cld
  pop r15; pop r14; pop r13; pop r12; pop rbp; pop rbx
  ret
.att_syntax
)");
extern "C" { uint32_t flagsIn; void enter(); }
static void run(const Case& c) {
  target = (void*)c.fn;
  flagsIn = G.flags | 0x202;
  enter();
  G.flags = flagsIn;
}
#else
static uint64_t offsets[sizeof(cases) / sizeof(cases[0])];
static void run(const Case& c) {
  uint64_t back = 0x1234;
  G.gpr[G_RSP] -= 8;
  memcpy((void*)G.gpr[G_RSP], &back, 8);
  monarch_dispatch(&G, monarch_module.base + offsets[&c - cases]);
}
#endif

static uint64_t hash;
static void mix(uint64_t v) { hash = (hash ^ v) * 0x100000001b3ull; hash ^= hash >> 29; }

int main(int argc, char** argv) {
  int rounds = argc > 1 ? atoi(argv[1]) : 2000;
  int only = argc > 2 ? atoi(argv[2]) : -1;  // print every round of one case
#ifndef __x86_64__
  monarch_init(&monarch_module, nullptr, 0);
  FILE* f = fopen(argc > 3 ? argv[3] : "offsets.txt", "r");
  if (!f) { perror("offsets"); return 1; }
  char name[64]; unsigned long long off;
  while (fscanf(f, "%llx %63s", &off, name) == 2) if (name[0] == 't') { int i = atoi(name + 1); if (i < int(sizeof(cases) / sizeof(cases[0]))) offsets[i] = off; }
  fclose(f);
#endif
  void* at = mmap((void*)0x7100000000, sizeof(Memory), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (at != (void*)0x7100000000) { perror("mmap"); return 1; }
  auto& mem = *(Memory*)at;
  int index = 0;
  for (auto& c : cases) {
    int id = index++;
    if (only >= 0 && id != only) continue;
    seed = 0x9e3779b97f4a7c15ull ^ (uint64_t(id) * 0x1000193);
    hash = 0xcbf29ce484222325ull;
    for (int r = 0; r < rounds; r++) {
      auto cache = G.dispatch_cache;
      memset(&G, 0, sizeof G);
      G.dispatch_cache = cache;  // belongs to the runtime
      for (auto& g : G.gpr) g = interesting();
      G.flags = uint32_t(rnd()) & (FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF | FLAG_OF);
      auto fill = [&](void* p, size_t n) {
        for (size_t i = 0; i < n; i += 8) {
          uint64_t v = interesting();
          if (c.kind == 'f') { float x[2] = {number<float>(), number<float>()}; memcpy(&v, x, 8); }
          if (c.kind == 'd') { double x = number<double>(); memcpy(&v, &x, 8); }
          memcpy((char*)p + i, &v, 8);
        }
        // x: 80-bit numbers of similar size, y: of any size and encoding. One per 16 bytes.
        if (c.kind == 'x' || c.kind == 'y') for (size_t i = 0; i < n; i += 16) {
          uint64_t r = rnd(), m = interesting();
          uint16_t e = c.kind == 'x' ? 16383 + int(r % 140) - 70 : r % 8 == 0 ? 0 : r % 8 == 1 ? 0x7fff : r % 8 == 2 ? 1 + (r >> 8) % 70 : r % 8 == 3 ? 0x7ffe - (r >> 8) % 70 : r >> 40;
          if ((r >> 32) % 16 && (e & 0x7fff)) m |= uint64_t(1) << 63;
          e = (e & 0x7fff) | uint16_t((r >> 20 & 1) << 15);
          memcpy((char*)p + i, &m, 8); memcpy((char*)p + i + 8, &e, 2);
        }
      };
      fill(G.xmm, sizeof G.xmm);
      fill(mem.buffer, kBufferSize);
      memset(mem.stack, 0xcc, sizeof mem.stack);
      G.gpr[15] = (uint64_t)mem.buffer;
      G.gpr[G_RSP] = (uint64_t)mem.stack + 2048;
      G.fs_base = (uint64_t)mem.tls;
      uint64_t before = hash;
      run(c);
      if (strstr(c.text, "[rip+")) G.gpr[G_RDX] = 0;  // holds a code address
      auto canonical = [&](uint8_t* p, size_t n) {
        if (c.kind == 'f') for (size_t i = 0; i < n; i += 4) { float x; memcpy(&x, p + i, 4); if (x != x) { x = NAN; uint32_t q = 0x7fc00000; memcpy(p + i, &q, 4); } }
        if (c.kind == 'd') for (size_t i = 0; i < n; i += 8) { double x; memcpy(&x, p + i, 8); if (x != x) { uint64_t q = 0x7ff8000000000000; memcpy(p + i, &q, 8); } }
      };
      canonical(&G.xmm[0][0], sizeof G.xmm);
      for (auto g : G.gpr) mix(g);
      uint64_t w[32];
      memcpy(w, G.xmm, 256); for (auto v : w) mix(v);
      memcpy(w, mem.buffer, kBufferSize); for (auto v : w) mix(v);
      mix(G.flags & c.flags);
      if (only >= 0 && before != hash) {
        printf("%d flags %x", r, G.flags & c.flags);
        for (auto g : G.gpr) printf(" %llx", (unsigned long long)g);
        for (int i = 0; i < 4; i++) { uint64_t q[2]; memcpy(q, G.xmm[i], 16); printf(" x%d=%016llx%016llx", i, (unsigned long long)q[1], (unsigned long long)q[0]); }
        printf(" memory");
        memcpy(w, mem.buffer, kBufferSize);
        for (int i = 0; i < 16; i++) printf(" %016llx", (unsigned long long)w[i]);
        printf("\n");
      }
    }
    if (only < 0) printf("%4d %016llx  %s\n", id, (unsigned long long)hash, c.text);
  }
}
