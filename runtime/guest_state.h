// Register state of one x86-64 thread. Shared by recompiled code, the runtime
// and the tests, so the layout is part of the ABI: see docs/architecture.md 5.2.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// General registers use the x86 encoding order.
enum { G_RAX, G_RCX, G_RDX, G_RBX, G_RSP, G_RBP, G_RSI, G_RDI };

// Bits of GuestState::flags. CF keeps the x86 meaning (1 = borrow).
enum {
  FLAG_CF = 1 << 0,
  FLAG_PF = 1 << 2,
  FLAG_AF = 1 << 4,
  FLAG_ZF = 1 << 6,
  FLAG_SF = 1 << 7,
  FLAG_DF = 1 << 10,
  FLAG_OF = 1 << 11,
};

typedef struct GuestState {
  uint64_t gpr[16];
  uint64_t rip, fs_base, gs_base;
  uint64_t text_base, table_base;
  uint32_t flags;
  uint8_t in_fallback, reserved[3];
  uint32_t mxcsr, tid;
  uint64_t shadow_top;
  uint8_t xmm[16][16] __attribute__((aligned(16)));
  uint8_t ymm_hi[16][16];
} __attribute__((aligned(64))) GuestState;

#ifdef __cplusplus
static_assert(sizeof(GuestState) == 704);
static_assert(offsetof(GuestState, xmm) == 192);
#endif

typedef void (*GuestFunction)(GuestState*);

typedef struct { uint64_t offset; GuestFunction fn; } MonarchFunction;
typedef struct { uint64_t offset, addend; } MonarchRelocation;       // image[offset] = image + addend
typedef struct { uint64_t offset; const char* name; uint64_t addend; } MonarchImport;

// Emitted by monarchc into every recompiled module.
extern uint8_t __monarch_image[];
extern const uint64_t __monarch_image_size;
extern const MonarchFunction __monarch_functions[];
extern const uint64_t __monarch_function_count;
extern const MonarchRelocation __monarch_relocations[];
extern const uint64_t __monarch_relocation_count;
extern const MonarchImport __monarch_imports[];
extern const uint64_t __monarch_import_count;

// Runtime entry points called by recompiled code.
void monarch_dispatch(GuestState*, uint64_t target);
void monarch_fallback(GuestState*, uint64_t target);  // code monarchc could not lift
void monarch_return_mismatch(GuestState*, uint64_t expected) __attribute__((noreturn));
void monarch_trap(GuestState*, uint64_t rip, uint32_t kind) __attribute__((noreturn));
void monarch_rep_movs(uint64_t dst, uint64_t src, uint64_t count, uint32_t width);
void monarch_rep_stos(uint64_t dst, uint64_t value, uint64_t count, uint32_t width);
void monarch_cpuid(GuestState*);

enum { TRAP_DIVIDE = 0, TRAP_UD = 6, TRAP_INT3 = 3, TRAP_UNREACHABLE = 100 };

// Runtime API for the host program.
typedef struct { const char* name; GuestFunction fn; } MonarchNative;
void monarch_init(const MonarchNative* natives, size_t count);
uint64_t monarch_call(GuestState*, uint64_t target, int argc, const uint64_t* argv);
// Number of misaligned ordered accesses that had to be repaired so far.
uint64_t monarch_unaligned_count(void);
// Writes the code addresses of those accesses for tools/misaligned-profile.sh.
void monarch_write_misaligned(const char* path);
#ifdef __cplusplus
}
#endif
