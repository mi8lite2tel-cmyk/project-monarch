declare preserve_nonecc i64 @callee(ptr,i64,i64,i64,i64,i64,i64,i64,ptr, i64,i64,i64,i64,i64,i64,i64,i64,i64, <4 x float>)
define preserve_nonecc i64 @f(ptr %st,i64 %rsp,i64 %rbp,i64 %rbx,i64 %r12,i64 %r13,i64 %r14,i64 %r15,ptr %tab, i64 %rdi,i64 %rsi,i64 %rdx,i64 %rcx,i64 %r8,i64 %r9,i64 %rax,i64 %r10,i64 %r11,<4 x float> %xmm0){
 %sp2=sub i64 %rsp,8
 %p=inttoptr i64 %sp2 to ptr
 store i64 4198400,ptr %p,align 8
 %d=add i64 %rdi,%rax
 %r=musttail call preserve_nonecc i64 @callee(ptr %st,i64 %sp2,i64 %rbp,i64 %rbx,i64 %r12,i64 %r13,i64 %r14,i64 %r15,ptr %tab,i64 %d,i64 %rsi,i64 %rdx,i64 %rcx,i64 %r8,i64 %r9,i64 %rax,i64 %r10,i64 %r11,<4 x float> %xmm0)
 ret i64 %r }
declare i64 @native(i64,i64)
define preserve_nonecc i64 @g(ptr %st,i64 %rsp,i64 %rbp,i64 %rbx,i64 %r12,i64 %r13,i64 %r14,i64 %r15,ptr %tab, i64 %rdi,i64 %rsi,i64 %rdx,i64 %rcx,i64 %r8,i64 %r9,i64 %rax){
 %r=call i64 @native(i64 %rdi,i64 %rsi)
 %q=add i64 %r,%rbx
 ret i64 %q }
