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
  uint32_t mxcsr, tid;  // mxcsr is stored XOR its reset value, so zero is valid
  uint64_t shadow_top;
  uint8_t xmm[16][16] __attribute__((aligned(16)));
  uint8_t ymm_hi[16][16];
  uint8_t st[8][16];                               // x87 registers, st(i) is st[(x87_top + i) % 8]
  uint16_t x87_control, x87_status, x87_top, pad;  // control is stored XOR its reset value, so zero is valid
} __attribute__((aligned(64))) GuestState;

#ifdef __cplusplus
static_assert(sizeof(GuestState) == 896);
static_assert(offsetof(GuestState, xmm) == 192);
#endif

typedef void (*GuestFunction)(GuestState*);

typedef struct { uint64_t offset; GuestFunction fn; } MonarchFunction;
typedef struct { uint64_t offset, addend; } MonarchRelocation;       // image[offset] = image + addend
typedef struct { uint64_t offset; const char* name; uint64_t addend; } MonarchImport;

// Emitted by monarchc into every recompiled module.
extern uint8_t __monarch_image[];
extern const uint64_t __monarch_image_size;
extern const uint64_t __monarch_image_base;  // where a non-PIE program must be mapped, 0 for all others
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
// Number of iterations until the loop of repe/repne cmps or scas stops.
uint64_t monarch_rep_cmps(uint64_t dst, uint64_t src, uint64_t count, uint32_t width, uint32_t untilEqual);
uint64_t monarch_rep_scas(uint64_t dst, uint64_t value, uint64_t count, uint32_t width, uint32_t untilEqual);
void monarch_set_mxcsr(GuestState*, uint32_t);
void monarch_cpuid(GuestState*);
uint64_t monarch_time(void);  // rdtsc: nanoseconds, like a 1 GHz counter

// x87, see x87.cpp. Stack positions are relative to the current top.
enum { X87_CONTROL_RESET = 0x37f, MXCSR_RESET = 0x1f80 };
enum { X87_F32, X87_F64, X87_F80, X87_I16, X87_I32, X87_I64, X87_TRUNCATE = 8 };  // operands in memory
enum { X87_ADD, X87_SUB, X87_SUBR, X87_MUL, X87_DIV, X87_DIVR };
enum { X87_PUSH, X87_COPY, X87_COPY_POP, X87_MOVE, X87_EXCHANGE, X87_POP, X87_ONE, X87_ZERO, X87_NEGATE, X87_ABS, X87_SQRT, X87_ROUND, X87_REMAINDER, X87_RESET, X87_EXAMINE, X87_TEST };
void monarch_x87_load(GuestState*, uint64_t at, uint32_t kind);
void monarch_x87_store(GuestState*, uint64_t at, uint32_t kind, uint32_t pops);
void monarch_x87_arithmetic(GuestState*, uint32_t op, uint32_t to, uint32_t from, uint32_t pops);
void monarch_x87_arithmetic_memory(GuestState*, uint32_t op, uint64_t at, uint32_t kind);
uint32_t monarch_x87_compare(GuestState*, uint32_t with, uint32_t pops, uint32_t toStatus);
void monarch_x87_compare_memory(GuestState*, uint64_t at, uint32_t kind, uint32_t pops);
void monarch_x87_register(GuestState*, uint32_t op, uint32_t i);
uint32_t monarch_x87_status(GuestState*);
uint32_t monarch_x87_control(GuestState*);
void monarch_x87_set_control(GuestState*, uint32_t);

enum { TRAP_DIVIDE = 0, TRAP_UD = 6, TRAP_INT3 = 3, TRAP_UNREACHABLE = 100, TRAP_UNSUPPORTED = 101 };

// Runtime API for the host program.
typedef struct { const char* name; GuestFunction fn; } MonarchNative;
void monarch_init(const MonarchNative* natives, size_t count);
uint64_t monarch_image(void);  // address of the guest image
uint64_t monarch_call(GuestState*, uint64_t target, int argc, const uint64_t* argv);
// Number of misaligned ordered accesses that had to be repaired so far.
uint64_t monarch_unaligned_count(void);
// Writes the code addresses of those accesses for tools/misaligned-profile.sh.
void monarch_write_misaligned(const char* path);
#ifdef __cplusplus
}
#endif
