@o=external global [40 x i64]
@v=external global [16 x <4 x float>]
define preserve_nonecc void @m(i64 %st,i64 %rsp,i64 %rbp,i64 %rbx,i64 %r12,i64 %r13,i64 %r14,i64 %r15,i64 %tab,i64 %rdi,i64 %rsi,i64 %rdx,i64 %rcx,i64 %r8,i64 %r9,i64 %rax,i64 %r10,i64 %r11,<4 x float> %xmm0,<4 x float> %xmm1,<4 x float> %xmm2,<4 x float> %xmm3,<4 x float> %xmm4,<4 x float> %xmm5,<4 x float> %xmm6,<4 x float> %xmm7){
 store volatile i64 %st, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 0)
 store volatile i64 %rsp, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 1)
 store volatile i64 %rbp, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 2)
 store volatile i64 %rbx, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 3)
 store volatile i64 %r12, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 4)
 store volatile i64 %r13, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 5)
 store volatile i64 %r14, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 6)
 store volatile i64 %r15, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 7)
 store volatile i64 %tab, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 8)
 store volatile i64 %rdi, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 9)
 store volatile i64 %rsi, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 10)
 store volatile i64 %rdx, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 11)
 store volatile i64 %rcx, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 12)
 store volatile i64 %r8, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 13)
 store volatile i64 %r9, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 14)
 store volatile i64 %rax, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 15)
 store volatile i64 %r10, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 16)
 store volatile i64 %r11, ptr getelementptr([40 x i64],ptr @o,i64 0,i64 17)
 ret void }
