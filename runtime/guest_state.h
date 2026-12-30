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
  FLAG_AC = 1 << 18,
  FLAG_ID = 1 << 21,
};

typedef struct GuestState {
  uint64_t gpr[16];
  uint64_t rip, fs_base, gs_base;
  uint64_t dispatch_cache;  // recent targets of indirect calls, owned by the runtime
  uint64_t unused;
  uint32_t flags;
  uint8_t in_fallback, reserved[3];
  uint32_t mxcsr, tid;  // mxcsr is stored XOR its reset value, so zero is valid
  uint64_t shadow_top;
  uint8_t xmm[16][16] __attribute__((aligned(16)));
  uint8_t ymm_hi[16][16];
  uint8_t st[8][16];                               // x87 registers, st(i) is st[(x87_top + i) % 8]
  uint16_t x87_control, x87_status, x87_top;       // control is stored XOR its reset value, so zero is valid
  uint16_t system_flags;                           // AC and ID from the upper half of EFLAGS: programs change them to recognise the processor
} __attribute__((aligned(64))) GuestState;

#ifdef __cplusplus
static_assert(sizeof(GuestState) == 896);
static_assert(offsetof(GuestState, xmm) == 192);
#endif

typedef void (*GuestFunction)(GuestState*);

// `entry` is the distance from this field to the ARM function.
typedef struct { uint32_t offset; int32_t entry; } MonarchFunction;
typedef struct { uint64_t offset, addend; } MonarchRelocation;       // image[offset] = image + addend
typedef struct { uint64_t offset; const char* name; uint64_t addend; } MonarchImport;

// A function other files may call with its own contract: `in` and `out` are the
// registers it takes and returns (compiler/contracts.h) and fix its ARM signature.
typedef struct { uint32_t offset; int32_t body; uint32_t in, out; } MonarchOffer;
// What the runtime approved for one slot of imported functions.
typedef struct { uint64_t target; const void* body; } MonarchBinding;

// What monarchc emits for one x86 file. The compiler builds it field by field in
// emit.cpp, so both must change together.
enum { MONARCH_ABI = 3 };
typedef struct {
  uint32_t abi, needs_file;          // needs_file: `image` is empty and the x86 file has to be mapped there
  uint64_t file_hash;                // see file_hash.h
  uint8_t* image;                    // place for the x86 image, next to the ARM code
  uint64_t image_size, image_base;   // image_base: where a non-PIE program must be mapped, 0 for all others
  const MonarchFunction* functions;  // sorted by offset
  uint64_t function_count;
  const MonarchRelocation* relocations;
  uint64_t relocation_count;
  const MonarchImport* imports;
  uint64_t import_count;
  const MonarchOffer* offers;        // sorted by offset
  uint64_t offer_count;
  const uint32_t* counted;           // offsets of functions, sorted. Those with the quick code of a draft count
  uint64_t* counts;                  // the instructions they execute: see addCounters() in compiler/draft.cpp
  uint64_t counted_count;
  uint64_t base;                     // set by the runtime: x86 address of the image
} MonarchModule;

// A call whose exceptions the x86 code handles. All but `module` are image offsets.
typedef struct {
  int32_t module;                    // distance from here to the MonarchModule
  uint32_t return_address, function, table, personality;  // top bit of personality: address of a slot that holds it
} MonarchCallSite;

// Runtime entry points called by recompiled code.
void monarch_dispatch(GuestState*, uint64_t target);
// monarch_dispatch for a slot that expects the contract `in | out << 32`.
void monarch_import(GuestState*, uint64_t target, const MonarchBinding** slot, uint64_t contract);
void monarch_fallback(GuestState*, uint64_t target);  // code monarchc could not lift
void monarch_return_mismatch(GuestState*, uint64_t expected) __attribute__((noreturn));
void monarch_trap(GuestState*, uint64_t rip, uint32_t kind) __attribute__((noreturn));
void monarch_rep_movs(uint64_t dst, uint64_t src, uint64_t count, int32_t step);
void monarch_rep_stos(uint64_t dst, uint64_t value, uint64_t count, int32_t step);
// Number of iterations until the loop of repe/repne cmps or scas stops.
uint64_t monarch_rep_cmps(uint64_t dst, uint64_t src, uint64_t count, uint32_t width, uint32_t untilEqual);
uint64_t monarch_rep_scas(uint64_t dst, uint64_t value, uint64_t count, uint32_t width, uint32_t untilEqual);
void monarch_set_mxcsr(GuestState*, uint32_t);
void monarch_cpuid(GuestState*);
uint64_t monarch_time(void);  // rdtsc: nanoseconds, like a 1 GHz counter
uint64_t monarch_syscall(GuestState*, uint64_t number, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t monarch_clone(GuestState*, uint64_t resume);  // clone and clone3: arguments are in GuestState
void monarch_setjmp_save(GuestState*, uint64_t env, uint32_t save_mask, uint64_t* place);
uint32_t monarch_setjmp_enter(uint64_t* place);  // returns twice, the second time with 1
// A place: 0-19 ARM registers, 21 signal depth, 22 GuestState, 24-29 what the callers of the function keep in GuestState.
enum { MONARCH_PLACE_DEPTH = 21, MONARCH_PLACE_STATE = 22, MONARCH_PLACE_CALLERS = 24, MONARCH_PLACE_WORDS = 30 };
void monarch_unwind_on(void* exception) __attribute__((noreturn));  // at the end of a landing pad that only puts registers back

// x87, see x87.cpp. Stack positions are relative to the current top.
enum { X87_CONTROL_RESET = 0x37f, MXCSR_RESET = 0x1f80 };
enum { X87_F32, X87_F64, X87_F80, X87_I16, X87_I32, X87_I64, X87_TRUNCATE = 8 };  // operands in memory
enum { X87_ADD, X87_SUB, X87_SUBR, X87_MUL, X87_DIV, X87_DIVR };
enum { X87_PUSH, X87_COPY, X87_COPY_POP, X87_MOVE, X87_EXCHANGE, X87_POP, X87_ONE, X87_ZERO, X87_NEGATE, X87_ABS, X87_SQRT, X87_ROUND, X87_REMAINDER, X87_RESET, X87_EXAMINE, X87_TEST,
       X87_REMAINDER_NEAREST, X87_PI, X87_LOG2_10, X87_LOG2_E, X87_LOG10_2, X87_LN_2, X87_SCALE, X87_EXTRACT, X87_Y_LOG2_X, X87_Y_LOG2_X1,
       X87_ARCTANGENT, X87_EXP2_M1, X87_SINE, X87_COSINE, X87_SINE_COSINE, X87_TANGENT };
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
void monarch_init(MonarchModule*, const MonarchNative* natives, size_t count);  // for a module that contains its x86 image
uint64_t monarch_call(GuestState*, uint64_t target, int argc, const uint64_t* argv);
// Number of misaligned ordered accesses that had to be repaired so far.
uint64_t monarch_unaligned_count(void);
// Writes where those accesses were for tools/misaligned_profile.py.
void monarch_write_misaligned(const char* path);
#ifdef __cplusplus
}
#endif
