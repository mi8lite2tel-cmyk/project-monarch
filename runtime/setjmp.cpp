// setjmp and longjmp for recompiled code. The x86 buffer keeps its usual layout:
// rbx, rbp, r12-r15, the disguised rsp, and in place of the return address a
// pointer to the ARM registers, which live in the frame that called setjmp.
#include <sys/syscall.h>

#include <cstring>

#include "internal.h"

using namespace monarch_runtime;

#ifdef __aarch64__
__asm__(R"(
  .text
  .globl monarch_setjmp_enter
  .type monarch_setjmp_enter, %function
  .p2align 4
monarch_setjmp_enter:
  stp x19, x20, [x0]
  stp x21, x22, [x0, #16]
  stp x23, x24, [x0, #32]
  stp x25, x26, [x0, #48]
  stp x27, x28, [x0, #64]
  stp x29, x30, [x0, #80]
  mov x1, sp
  str x1, [x0, #96]
  stp d8, d9, [x0, #104]
  stp d10, d11, [x0, #120]
  stp d12, d13, [x0, #136]
  stp d14, d15, [x0, #152]
  mov w0, #0
  ret
  .size monarch_setjmp_enter, .-monarch_setjmp_enter

  .globl monarch_setjmp_resume
  .type monarch_setjmp_resume, %function
  .p2align 4
monarch_setjmp_resume:
  ldp x19, x20, [x0]
  ldp x21, x22, [x0, #16]
  ldp x23, x24, [x0, #32]
  ldp x25, x26, [x0, #48]
  ldp x27, x28, [x0, #64]
  ldp x29, x30, [x0, #80]
  ldr x1, [x0, #96]
  mov sp, x1
  ldp d8, d9, [x0, #104]
  ldp d10, d11, [x0, #120]
  ldp d12, d13, [x0, #136]
  ldp d14, d15, [x0, #152]
  mov w0, #1
  ret
  .size monarch_setjmp_resume, .-monarch_setjmp_resume
)");
#endif

namespace {

constexpr int kSaved[6] = {G_RBX, G_RBP, 12, 13, 14, 15};

// glibc compares this value with its cleanup handlers, so it must look right.
uint64_t secret(const GuestState* s) {
  uint64_t v = 0;
  if (s->fs_base) memcpy(&v, reinterpret_cast<void*>(s->fs_base + 0x30), 8);
  return v;
}
uint64_t rotate(uint64_t v, int left) { return v << left | v >> (64 - left); }

}  // namespace

extern "C" {

void monarch_setjmp_save(GuestState* s, uint64_t env, uint32_t saveMask, uint64_t* place) {
  auto* e = reinterpret_cast<uint64_t*>(env);
  for (int i = 0; i < 6; i++) e[i] = s->gpr[kSaved[i]];
  e[6] = rotate(s->gpr[G_RSP] ^ secret(s), 17);
  e[7] = reinterpret_cast<uint64_t>(place);
  uint32_t saved = saveMask && hostCall(SYS_rt_sigprocmask, 0, 0, uint64_t(e + 9), 8) == 0;
  memcpy(e + 8, &saved, 4);
  place[MONARCH_PLACE_DEPTH] = t_thread ? uint64_t(t_thread->signalDepth) : 0;
  place[MONARCH_PLACE_STATE] = reinterpret_cast<uint64_t>(s);
}

void monarch_lib_longjmp(GuestState* s) {
  auto* e = reinterpret_cast<uint64_t*>(s->gpr[G_RDI]);
  uint32_t value = uint32_t(s->gpr[G_RSI]);
  auto* place = reinterpret_cast<uint64_t*>(e[7]);
  auto* to = reinterpret_cast<GuestState*>(place[MONARCH_PLACE_STATE]);  // differs from s inside a signal handler
  for (int i = 0; i < 6; i++) to->gpr[kSaved[i]] = e[i];
  to->gpr[G_RSP] = rotate(e[6], 47) ^ secret(s);
  to->gpr[G_RAX] = value ? value : 1;
  if (t_thread) t_thread->signalDepth = int(place[MONARCH_PLACE_DEPTH]);
  monarch_setjmp_resume(place);
}

// Reached only through a pointer: the caller is not prepared to return twice.
void monarch_lib_setjmp(GuestState* s) { fail("setjmp called through a pointer", s->rip); }

}  // extern "C"
