// Jumps to places that monarchc cannot know: in the middle of other functions, at addresses that are calculated.
#include <cstdio>
#include <stdexcept>
#include <thread>

extern "C" {
long first(long), second(long), third(long, long), fourth(long);
__attribute__((noinline, visibility("hidden"))) long helper(long n) {
  if (n == 13) throw std::runtime_error("thirteen");
  return n * n;
}
}

__asm__(R"(
  .intel_syntax noprefix
  .data
  .align 8
steps: .quad 100, 200, 300
  .text
  # With registers on the stack, which the other half takes off.
  .globl first
  .type first, @function
first: .cfi_startproc
  push rbx
  .cfi_adjust_cfa_offset 8
  mov rbx, rdi
  mov r11d, 5
  movd xmm9, edi
  lea rax, [rip + a]
  add rax, 7
  jmp rax
  .cfi_endproc
  .size first, .-first
  .align 16
  .type a, @function
a: .cfi_startproc
  xor eax, eax
  ret
  .byte 0x90, 0x90, 0x90, 0x90
  .cfi_adjust_cfa_offset 8
  .cfi_offset rbx, -16
  movd eax, xmm9
  lea rax, [rax + rbx * 2]
  add rax, r11
  pop rbx
  .cfi_adjust_cfa_offset -8
  ret
  .cfi_endproc
  .size a, .-a

  # With an empty stack, so that the jump looks like a call at the end. Registers without a place in the
  # convention go along. There is a loop that begins before the place of arrival, data, and a call.
  .align 16
  .globl second
  .type second, @function
second: .cfi_startproc
  lea r11, [rdi + 1]
  movd xmm9, edi
  lea rax, [rip + b]
  add rax, 19
  jmp rax
  .cfi_endproc
  .size second, .-second
  .align 16
  .type b, @function
b: .cfi_startproc
  xor eax, eax
  ret
  .byte 0x90
  .cfi_adjust_cfa_offset 24
  .cfi_offset rbx, -16
again:
  add rbx, [rcx + rdx * 8]
  inc rdx
  cmp rdx, 3
  jmp test
  .byte 0x90, 0x90
  .org b + 19
  .cfi_adjust_cfa_offset -24
  .cfi_restore rbx
  push rbx
  .cfi_adjust_cfa_offset 8
  .cfi_offset rbx, -16
  sub rsp, 16
  .cfi_adjust_cfa_offset 16
  movd ebx, xmm9
  add rbx, r11
  lea rcx, [rip + steps]
  xor edx, edx
  cmp edx, 3
test:
  jb again
  call helper
  add rax, rbx
  add rsp, 16
  .cfi_adjust_cfa_offset -16
  pop rbx
  .cfi_adjust_cfa_offset -8
  ret
  .cfi_endproc
  .size b, .-b

  # A switch of which one place is found, but the jump goes to another. r12 is saved and not used before that.
  .align 16
  .globl third
  .type third, @function
third: .cfi_startproc
  push r12
  .cfi_adjust_cfa_offset 8
  .cfi_offset r12, -16
  push rbx
  .cfi_adjust_cfa_offset 8
  .cfi_offset rbx, -24
  sub rsp, 24
  .cfi_adjust_cfa_offset 24
  mov rbx, rdi
  mov [rsp + 8], rsi
  lea r11, [rsi + rsi]
  movd xmm9, esi
  lea rax, [rip + c]
  add rax, 7
  jmp rax
  xor eax, eax
  add rsp, 24
  .cfi_adjust_cfa_offset -24
  pop rbx
  .cfi_adjust_cfa_offset -8
  pop r12
  .cfi_adjust_cfa_offset -8
  ret
  .cfi_endproc
  .size third, .-third
  .align 16
  .type c, @function
c: .cfi_startproc
  xor eax, eax
  ret
  .byte 0x90, 0x90, 0x90, 0x90
  .cfi_adjust_cfa_offset 40
  .cfi_offset r12, -16
  .cfi_offset rbx, -24
  mov r12, [rsp + 8]
  lea rax, [rbx + r12 * 4]
  add rax, r11
  movd ecx, xmm9
  add rax, rcx
  add rsp, 24
  .cfi_adjust_cfa_offset -24
  pop rbx
  .cfi_adjust_cfa_offset -8
  pop r12
  .cfi_adjust_cfa_offset -8
  ret
  .cfi_endproc
  .size c, .-c

  # Has values in all registers that a function has to keep.
  .align 16
  .globl fourth
  .type fourth, @function
fourth: .cfi_startproc
  push rbx
  .cfi_adjust_cfa_offset 8
  .cfi_offset rbx, -16
  push rbp
  .cfi_adjust_cfa_offset 8
  .cfi_offset rbp, -24
  push r12
  .cfi_adjust_cfa_offset 8
  .cfi_offset r12, -32
  push r13
  .cfi_adjust_cfa_offset 8
  .cfi_offset r13, -40
  push r14
  .cfi_adjust_cfa_offset 8
  .cfi_offset r14, -48
  lea rbx, [rdi + 1]
  lea rbp, [rdi + 20]
  lea r12, [rdi + 300]
  lea r13, [rdi + 4000]
  lea r14, [rdi + 50000]
  mov rsi, r13
  call third
  add rbx, rax
  mov rdi, r12
  mov rsi, rbp
  lea rax, [rip + third]
  call rax
  add rax, rbx
  add rax, rbp
  add rax, r12
  add rax, r13
  add rax, r14
  pop r14
  .cfi_adjust_cfa_offset -8
  pop r13
  .cfi_adjust_cfa_offset -8
  pop r12
  .cfi_adjust_cfa_offset -8
  pop rbp
  .cfi_adjust_cfa_offset -8
  pop rbx
  .cfi_adjust_cfa_offset -8
  ret
  .cfi_endproc
  .size fourth, .-fourth
  .att_syntax
)");

int main() {
  long sums[4] = {};
  std::thread all[4];  // all of them need the same piece at the same time
  for (int i = 0; i < 4; i++) all[i] = std::thread([&sums, i] { for (int k = 0; k < 1000; k++) sums[i] += first(k + i); });
  for (auto& t : all) t.join();
  for (long s : sums) printf("%ld\n", s);
  for (long n = 11; n < 15; n++) try {
    printf("%ld\n", second(n));
  } catch (std::exception& e) {
    puts(e.what());
  }
  long (*volatile unknown)(long) = fourth;
  for (long n = 0; n < 3; n++) printf("%ld %ld\n", fourth(n), unknown(n * 7));
}
