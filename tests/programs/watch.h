// A function that monarchc cannot follow (it adds a number from a register to
// rsp), so it is compiled without a contract and takes its registers from
// GuestState after every call. watch(f, x, n) puts n + 1 to n + 6 into rbx, rbp
// and r12-r15, calls f(x) and returns how many of them came back changed.
// Exceptions pass through it.
#pragma once
#ifdef __cplusplus
extern "C"
#endif
int watch(void (*f)(void*), void* x, long n);

__asm__(R"(
  .text
  .globl watch
  .type watch, @function
watch:
  .cfi_startproc
  push %rbx
  .cfi_def_cfa_offset 16
  .cfi_offset %rbx, -16
  push %rbp
  .cfi_def_cfa_offset 24
  .cfi_offset %rbp, -24
  push %r12
  .cfi_def_cfa_offset 32
  .cfi_offset %r12, -32
  push %r13
  .cfi_def_cfa_offset 40
  .cfi_offset %r13, -40
  push %r14
  .cfi_def_cfa_offset 48
  .cfi_offset %r14, -48
  push %r15
  .cfi_def_cfa_offset 56
  .cfi_offset %r15, -56
  mov $-8, %rax
  add %rax, %rsp
  .cfi_def_cfa_offset 64
  mov %rdx, (%rsp)
  lea 1(%rdx), %rbx
  lea 2(%rdx), %rbp
  lea 3(%rdx), %r12
  lea 4(%rdx), %r13
  lea 5(%rdx), %r14
  lea 6(%rdx), %r15
  mov %rdi, %rax
  mov %rsi, %rdi
  call *%rax
  mov (%rsp), %rdx
  xor %eax, %eax
  xor %ecx, %ecx
  sub %rdx, %rbx
  cmp $1, %rbx
  setne %cl
  add %ecx, %eax
  sub %rdx, %rbp
  cmp $2, %rbp
  setne %cl
  add %ecx, %eax
  sub %rdx, %r12
  cmp $3, %r12
  setne %cl
  add %ecx, %eax
  sub %rdx, %r13
  cmp $4, %r13
  setne %cl
  add %ecx, %eax
  sub %rdx, %r14
  cmp $5, %r14
  setne %cl
  add %ecx, %eax
  sub %rdx, %r15
  cmp $6, %r15
  setne %cl
  add %ecx, %eax
  mov $8, %rcx
  add %rcx, %rsp
  .cfi_def_cfa_offset 56
  pop %r15
  .cfi_def_cfa_offset 48
  pop %r14
  .cfi_def_cfa_offset 40
  pop %r13
  .cfi_def_cfa_offset 32
  pop %r12
  .cfi_def_cfa_offset 24
  pop %rbp
  .cfi_def_cfa_offset 16
  pop %rbx
  .cfi_def_cfa_offset 8
  ret
  .cfi_endproc
  .size watch, .-watch
)");

// Leaves other values in the registers that a function has to put back.
__attribute__((noipa)) static long mix(long v) { return v * 31 + 7; }
__attribute__((always_inline)) static inline long use_registers(long a) {
  long b = a + 1, c = b * 3, d = c + a, e = d ^ b;
  for (int i = 0; i < 5; i++) { a = mix(a + e); b = mix(b + a); c = mix(c ^ b); d = mix(d + c); e = mix(e - d); }
  return a + b + c + d + e;
}
