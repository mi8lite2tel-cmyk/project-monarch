# Switches as different compilers write them. Each case runs on into the next one, so that
# only the table tells where the cases begin. All were found in Brick Rigs.
# unsigned f(unsigned which): adds up 1, 10, 100, 1000 from case `which` on, 7 without a case.
.intel_syntax noprefix
.text

.macro cases name
\name\()0: add eax, 1
\name\()1: add eax, 10
\name\()2: add eax, 100
\name\()3: add eax, 1000
  ret
.endm
.macro distances name
.section .rodata
.balign 4
\name\()_table: .long \name\()0 - \name\()_table, \name\()1 - \name\()_table, \name\()2 - \name\()_table, \name\()3 - \name\()_table
.text
.endm

.macro function name
.globl \name
.type \name, @function
.balign 16
\name:
.endm

# GCC without optimisation: an instruction of its own scales the index (zlib in the game).
distances scaled
function scaled_index
  .cfi_startproc
  cmp edi, 3
  ja 9f
  mov eax, edi
  lea rdx, [rax*4]
  lea rax, scaled_table[rip]
  mov eax, [rdx+rax]
  movsxd rdx, eax
  lea rax, scaled_table[rip]
  add rdx, rax
  xor eax, eax
  jmp rdx
cases scaled
9: mov eax, 7
  ret
  .cfi_endproc

# The same with LEA for the sum (libpng in the game).
distances sum
function sum_with_lea
  .cfi_startproc
  cmp edi, 3
  ja 9f
  mov eax, edi
  lea rdx, [rax*4]
  lea rax, sum_table[rip]
  mov eax, [rdx+rax]
  movsxd rcx, eax
  lea rdx, sum_table[rip]
  lea rdx, [rcx+rdx]
  xor eax, eax
  jmp rdx
cases sum
9: mov eax, 7
  ret
  .cfi_endproc

# The distance waits on the stack (jemalloc in the game).
distances kept
function kept_on_stack
  .cfi_startproc
  cmp edi, 3
  ja 9f
  lea rsi, kept_table[rip]
  mov ecx, edi
  movsxd rsi, dword ptr [rsi+rcx*4]
  mov [rsp-8], rsi
  lea rsi, kept_table[rip]
  add rsi, [rsp-8]
  xor eax, eax
  jmp rsi
cases kept
9: mov eax, 7
  ret
  .cfi_endproc

# No unwind table, and a comparison with a register that is not the index (ISPC's animation code in the game).
.section .data.rel.ro, "aw"
.balign 8
bare_table: .quad bare0, bare1, bare2, bare3
.text
function no_unwind_table
  mov [rsp-8], rdi
  mov ecx, edi
  add ecx, 5
  sub ecx, 5
  cmp ecx, 3
  ja 9f
  mov rdx, [rsp-8]
  lea rcx, bare_table[rip]
  xor eax, eax
  jmp [rcx+rdx*8]
cases bare
9: mov eax, 7
  ret

# How GCC before 4.4 saves the vector registers of a function with a variable number of
# arguments: al says how many there are. Here for the sum of the numbers in xmm0 to xmm7.
# double old_varargs(int count, ...)
function old_varargs
  .cfi_startproc
  sub rsp, 0x98
  .cfi_adjust_cfa_offset 0x98
  movzx eax, al
  mov r8d, eax
  pxor xmm8, xmm8
  xor edx, edx
1: movaps [rsp+rdx], xmm8
  add edx, 16
  cmp edx, 128
  jne 1b
  lea rcx, saved[rip]
  lea r8, [r8*4]
  sub rcx, r8
  lea rax, [rsp+0x7f]
  jmp rcx
  movaps [rax-0x0f], xmm7
  movaps [rax-0x1f], xmm6
  movaps [rax-0x2f], xmm5
  movaps [rax-0x3f], xmm4
  movaps [rax-0x4f], xmm3
  movaps [rax-0x5f], xmm2
  movaps [rax-0x6f], xmm1
  movaps [rax-0x7f], xmm0
saved:
  pxor xmm0, xmm0
  xor edx, edx
2: addsd xmm0, [rsp+rdx]
  add edx, 16
  dec edi
  jnz 2b
  add rsp, 0x98
  .cfi_adjust_cfa_offset -0x98
  ret
  .cfi_endproc

.section .note.GNU-stack, "", @progbits
