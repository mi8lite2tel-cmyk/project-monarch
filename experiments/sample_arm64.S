// Registers: x0=rdi x1=rsi x2=rdx x3=rcx x4=r8 x5=r9 x6=rax x7=r10 x10=r11 ; v0-v7=xmm0-7 (architecture.md, 5.1)
.macro ENTRY n
.globl \n
.type \n,%function
\n:
.endm
.text
ENTRY xf_naive
 cmp x3,#0
 b.le 2f
 ldr q5,[x2]
 dmb ishld
 ldr q4,[x2,#16]
 dmb ishld
 lsl x3,x3,#4
 mov x6,#0
 ldr q3,[x2,#32]
 dmb ishld
 ldr q2,[x2,#48]
 dmb ishld
1: add x16,x1,x6
 ldr s0,[x16,#4]
 dmb ishld
 ldr s1,[x1,x6]
 dmb ishld
 dup v0.4s,v0.s[0]
 dup v1.4s,v1.s[0]
 fmul v0.4s,v0.4s,v4.4s
 fmul v1.4s,v1.4s,v5.4s
 fadd v0.4s,v0.4s,v1.4s
 ldr s1,[x16,#8]
 dmb ishld
 dup v1.4s,v1.s[0]
 fmul v1.4s,v1.4s,v3.4s
 fadd v0.4s,v0.4s,v1.4s
 fadd v0.4s,v0.4s,v2.4s
 dmb ish
 str q0,[x0,x6]
 add x6,x6,#16
 cmp x3,x6
 b.ne 1b
2: ret
ENTRY xf_tso
 cmp x3,#0
 b.le 2f
 ldr q5,[x2]
 dmb ishld
 ldr q4,[x2,#16]
 dmb ishld
 ldr q3,[x2,#32]
 dmb ishld
 ldr q2,[x2,#48]
 dmb ishld
 add x3,x1,x3,lsl #4
1: add x16,x1,#4
 add x17,x1,#8
 ldapr w10,[x16]
 ldapr w11,[x1]
 ldapr w12,[x17]
 fmov s0,w10
 fmov s1,w11
 fmov s6,w12
 fmul v0.4s,v4.4s,v0.s[0]
 fmul v1.4s,v5.4s,v1.s[0]
 fadd v0.4s,v0.4s,v1.4s
 fmul v1.4s,v3.4s,v6.s[0]
 fadd v0.4s,v0.4s,v1.4s
 fadd v0.4s,v0.4s,v2.4s
 dmb ishst
 str q0,[x0],#16
 add x1,x1,#16
 cmp x3,x1
 b.ne 1b
2: ret
ENTRY xf_relaxed
 cmp x3,#0
 b.le 2f
 ldp q5,q4,[x2]
 ldp q3,q2,[x2,#32]
 add x3,x1,x3,lsl #4
1: ldr d0,[x1]
 ldr s6,[x1,#8]
 add x1,x1,#16
 fmul v1.4s,v4.4s,v0.s[1]
 fmul v0.4s,v5.4s,v0.s[0]
 fadd v0.4s,v1.4s,v0.4s
 fmul v1.4s,v3.4s,v6.s[0]
 fadd v0.4s,v0.4s,v1.4s
 fadd v0.4s,v0.4s,v2.4s
 str q0,[x0],#16
 cmp x3,x1
 b.ne 1b
2: ret
ENTRY find_tso
 b 2f
1: add x16,x0,#8
 ldapr w17,[x16]
 cmp w17,w1
 b.eq 3f
 ldapr x0,[x0]
2: cbnz x0,1b
 mov w6,#-1
 ret
3: add x16,x0,#12
 ldapr w6,[x16]
 ret
