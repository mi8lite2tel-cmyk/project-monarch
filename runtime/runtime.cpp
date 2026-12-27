// Minimal runtime: address lookup, imports and traps. Enough to call functions
// of a recompiled library; system calls, threads and signals are not here yet.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include <sys/mman.h>

#if defined(__aarch64__) && defined(__linux__)
#include <elf.h>
#include <signal.h>
#include <ucontext.h>
#endif

#include "guest_state.h"

namespace {

struct ImportSlot { const char* name; GuestFunction fn; };

std::vector<ImportSlot> g_imports;           // guest code sees &g_imports[i] as the function address
std::atomic<uint64_t> g_unaligned{0};        // accesses repaired by the signal handler
std::vector<int32_t> g_table;                // one cell per 16 bytes of image: function index, or -1
constexpr uint64_t kReturnToHost = 0x4d4f4e4152434800;

uint64_t imageBase() { return __monarch_image_base ? __monarch_image_base : reinterpret_cast<uint64_t>(__monarch_image); }

GuestFunction findUnaligned(uint64_t offset) {
  uint64_t lo = 0, hi = __monarch_function_count;
  while (lo < hi) {
    uint64_t mid = (lo + hi) / 2;
    if (__monarch_functions[mid].offset < offset) lo = mid + 1; else hi = mid;
  }
  return lo < __monarch_function_count && __monarch_functions[lo].offset == offset ? __monarch_functions[lo].fn : nullptr;
}

[[noreturn]] void fail(const char* what, uint64_t a) {
  uint64_t off = a - imageBase();
  if (off < __monarch_image_size) fprintf(stderr, "monarch: %s at image+0x%llx\n", what, (unsigned long long)off);
  else fprintf(stderr, "monarch: %s at 0x%llx\n", what, (unsigned long long)a);
  abort();
}

#if defined(__aarch64__) && defined(__linux__)
constexpr size_t kSites = 8192;
std::atomic<uint64_t> g_sites[kSites];       // distinct ARM instructions that were repaired
extern "C" __attribute__((visibility("hidden"))) const Elf64_Ehdr __ehdr_start;

// LDAPR and STLR fault on addresses that x86 accepts (docs 6.4). The access is
// redone here as a plain one with barriers. It is not a single atomic access,
// which x86 only promises within one cache line.
void onUnaligned(int sig, siginfo_t*, void* context) {
  auto& m = static_cast<ucontext_t*>(context)->uc_mcontext;
  uint32_t op;
  memcpy(&op, reinterpret_cast<void*>(m.pc), 4);
  uint32_t kind = op & 0x3ffffc00, size = 1u << (op >> 30), rn = op >> 5 & 31, rt = op & 31;
  bool isLoad = kind == 0x38bfc000 /* LDAPR */ || kind == 0x08dffc00 /* LDAR */, isStore = kind == 0x089ffc00 /* STLR */;
  uint64_t at = rn == 31 ? m.sp : m.regs[rn];
  if ((!isLoad && !isStore) || at % size == 0) {  // a real fault: let it happen again without us
    signal(sig, SIG_DFL);
    return;
  }
  if (isLoad) {
    uint64_t v = 0;
    memcpy(&v, reinterpret_cast<void*>(at), size);
    __asm__ volatile("dmb ishld" ::: "memory");
    if (rt != 31) m.regs[rt] = v;
  } else {
    uint64_t v = rt == 31 ? 0 : m.regs[rt];
    __asm__ volatile("dmb ish" ::: "memory");
    memcpy(reinterpret_cast<void*>(at), &v, size);
  }
  g_unaligned.fetch_add(1, std::memory_order_relaxed);
  for (size_t i = (m.pc >> 2) * 2654435761u % kSites, n = 0; n < kSites; i = (i + 1) % kSites, n++) {
    uint64_t seen = 0;
    if (g_sites[i].compare_exchange_strong(seen, m.pc, std::memory_order_relaxed) || seen == m.pc) break;
  }
  m.pc += 4;
}

void installUnalignedHandler() {
  struct sigaction sa = {};
  sa.sa_sigaction = onUnaligned;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGBUS, &sa, nullptr);
}
#else
void installUnalignedHandler() {}
#endif

}  // namespace

extern "C" {

uint64_t monarch_unaligned_count(void) { return g_unaligned.load(std::memory_order_relaxed); }

uint64_t monarch_image(void) { return imageBase(); }

void monarch_init(const MonarchNative* natives, size_t count) {
  installUnalignedHandler();
  if (__monarch_image_base) {
    void* want = reinterpret_cast<void*>(__monarch_image_base);
    void* at = mmap(want, __monarch_image_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != want) fail("cannot map the program", __monarch_image_base);
    memcpy(at, __monarch_image, __monarch_image_size);
  }
  g_table.assign(__monarch_image_size / 16 + 1, -1);
  for (uint64_t i = 0; i < __monarch_function_count; i++)
    if (__monarch_functions[i].offset % 16 == 0) g_table[__monarch_functions[i].offset / 16] = int32_t(i);
  auto put = [](uint64_t off, uint64_t v) { memcpy(reinterpret_cast<void*>(imageBase() + off), &v, 8); };
  for (uint64_t i = 0; i < __monarch_relocation_count; i++) put(__monarch_relocations[i].offset, imageBase() + __monarch_relocations[i].addend);
  g_imports.clear();
  g_imports.reserve(__monarch_import_count);
  for (uint64_t i = 0; i < __monarch_import_count; i++) {
    auto& im = __monarch_imports[i];
    GuestFunction fn = nullptr;
    for (size_t n = 0; n < count; n++) if (!strcmp(natives[n].name, im.name)) fn = natives[n].fn;
    g_imports.push_back({im.name, fn});
    put(im.offset, reinterpret_cast<uint64_t>(&g_imports.back()) + im.addend);
  }
}

void monarch_write_misaligned(const char* path) {
#if defined(__aarch64__) && defined(__linux__)
  FILE* f = fopen(path, "w");
  if (!f) return;
  // Written as link-time addresses, the form addr2line expects.
  auto* eh = &__ehdr_start;
  auto* ph = reinterpret_cast<const Elf64_Phdr*>(reinterpret_cast<const char*>(eh) + eh->e_phoff);
  uint64_t bias = reinterpret_cast<uint64_t>(eh);
  for (int i = 0; i < eh->e_phnum; i++) if (ph[i].p_type == PT_LOAD) { bias -= ph[i].p_vaddr; break; }
  for (auto& s : g_sites) if (uint64_t pc = s.load(std::memory_order_relaxed)) fprintf(f, "%llx\n", (unsigned long long)(pc - bias));
  fclose(f);
#else
  (void)path;
#endif
}

void monarch_dispatch(GuestState* s, uint64_t target) {
  uint64_t off = target - imageBase();
  if (off < __monarch_image_size) {
    int32_t i = off % 16 ? -1 : g_table[off / 16];
    GuestFunction fn = i >= 0 ? __monarch_functions[i].fn : findUnaligned(off);
    if (!fn) fail("jump to unknown code", target);
    return fn(s);
  }
  uint64_t slot = target - reinterpret_cast<uint64_t>(g_imports.data());
  if (slot >= g_imports.size() * sizeof(ImportSlot) || slot % sizeof(ImportSlot)) fail("jump outside the image", target);
  auto& im = g_imports[slot / sizeof(ImportSlot)];
  if (!im.fn) { fprintf(stderr, "monarch: import %s has no native version\n", im.name); abort(); }
  im.fn(s);
  // A native function returns like x86 `ret`: it takes the return address off the guest stack.
  memcpy(&s->rip, reinterpret_cast<void*>(s->gpr[G_RSP]), 8);
  s->gpr[G_RSP] += 8;
}

void monarch_fallback(GuestState*, uint64_t target) { fail("code that monarchc could not translate", target); }
void monarch_return_mismatch(GuestState* s, uint64_t) { fail("unexpected return address", s->rip); }
void monarch_trap(GuestState*, uint64_t rip, uint32_t kind) {
  fprintf(stderr, "monarch: trap %u at x86 address 0x%llx\n", kind, (unsigned long long)rip);
  abort();
}

uint64_t monarch_call(GuestState* s, uint64_t target, int argc, const uint64_t* argv) {
  static const int order[6] = {G_RDI, G_RSI, G_RDX, G_RCX, 8, 9};
  uint64_t sp = s->gpr[G_RSP], top = sp & ~uint64_t(15);
  for (int i = argc - 1; i >= 6; i--) ((uint64_t*)(top - 8 * ((argc - 5) & ~1)))[i - 6] = argv[i];
  if (argc > 6) top -= 8 * ((argc - 5) & ~1);
  for (int i = 0; i < argc && i < 6; i++) s->gpr[order[i]] = argv[i];
  s->gpr[G_RSP] = top - 8;
  memcpy(reinterpret_cast<void*>(top - 8), &kReturnToHost, 8);
  monarch_dispatch(s, target);
  if (s->rip != kReturnToHost) fail("unexpected return address", s->rip);
  s->gpr[G_RSP] = sp;
  return s->gpr[G_RAX];
}

// Both helpers are fenced: the surrounding code orders its accesses one by one,
// but these loops use plain ones.
void monarch_rep_movs(uint64_t dst, uint64_t src, uint64_t count, uint32_t width) {
  uint64_t n = count * width;
  auto* d = reinterpret_cast<uint8_t*>(dst);
  auto* s = reinterpret_cast<const uint8_t*>(src);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (dst - src >= n) memmove(d, s, n);                       // no byte is read after it was written
  else for (uint64_t i = 0; i < n; i += width) memmove(d + i, s + i, width);  // overlapping copy repeats the pattern
  std::atomic_thread_fence(std::memory_order_seq_cst);
}

void monarch_rep_stos(uint64_t dst, uint64_t value, uint64_t count, uint32_t width) {
  auto* d = reinterpret_cast<uint8_t*>(dst);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (width == 1) memset(d, int(value), count);
  else for (uint64_t i = 0; i < count; i++) memcpy(d + i * width, &value, width);
  std::atomic_thread_fence(std::memory_order_seq_cst);
}

uint64_t monarch_rep_cmps(uint64_t dst, uint64_t src, uint64_t count, uint32_t width, uint32_t untilEqual) {
  auto *d = reinterpret_cast<const uint8_t*>(dst), *s = reinterpret_cast<const uint8_t*>(src);
  uint64_t i = 0;
  while (i < count) {
    bool equal = !memcmp(d + i * width, s + i * width, width);
    i++;
    if (equal == bool(untilEqual)) break;
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  return i;
}

uint64_t monarch_rep_scas(uint64_t dst, uint64_t value, uint64_t count, uint32_t width, uint32_t untilEqual) {
  auto* d = reinterpret_cast<const uint8_t*>(dst);
  uint64_t i = 0;
  while (i < count) {
    bool equal = !memcmp(d + i * width, &value, width);
    i++;
    if (equal == bool(untilEqual)) break;
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  return i;
}

// Rounding mode and flush-to-zero have direct counterparts in FPCR. ARM has one
// switch where x86 has two: denormals are flushed when either is set.
void monarch_set_mxcsr(GuestState* s, uint32_t v) {
  s->mxcsr = v ^ MXCSR_RESET;
#ifdef __aarch64__
  static const uint64_t rounding[4] = {0, 2, 1, 3};  // nearest, down, up, to zero
  uint64_t fpcr;
  __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
  fpcr &= ~(uint64_t(7) << 22);
  fpcr |= rounding[v >> 13 & 3] << 22 | uint64_t((v & 0x8040) != 0) << 24;
  __asm__ volatile("msr fpcr, %0" ::"r"(fpcr));
#endif
}

uint64_t monarch_time(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
}

// Reports an x86-64 processor with SSE4.1 and no AVX: exactly what monarchc
// translates. Programs with AVX variants then choose their SSE code.
void monarch_cpuid(GuestState* s) {
  uint32_t a = 0, b = 0, c = 0, d = 0;
  switch (uint32_t(s->gpr[G_RAX])) {
    case 0: a = 1; memcpy(&b, "Mona", 4); memcpy(&d, "rchR", 4); memcpy(&c, "ecom", 4); break;
    case 1: a = 0x000006f0; d = 1u << 0 | 1u << 8 | 1u << 15 | 1u << 24 | 1u << 25 | 1u << 26;  // FPU CX8 CMOV FXSR SSE SSE2
            c = 1u << 0 | 1u << 9 | 1u << 19 | 1u << 23; break;  // SSE3 SSSE3 SSE4.1 POPCNT
    case 0x80000000: a = 0x80000001; break;
    case 0x80000001: d = 1u << 29; c = 1; break;  // long mode, LAHF
  }
  s->gpr[G_RAX] = a; s->gpr[G_RBX] = b; s->gpr[G_RCX] = c; s->gpr[G_RDX] = d;
}

}  // extern "C"
