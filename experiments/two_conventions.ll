declare preserve_nonecc i64 @cp(i64,i64,i64,i64,i64,i64,i64,i64,i64,i64,i64)
define preserve_nonecc i64 @pn(i64 %st,i64 %rsp,i64 %rbp,i64 %rbx,i64 %r12,i64 %r13,i64 %r14,i64 %r15,i64 %tab,i64 %rdi,i64 %rsi){
 %a=add i64 %rdi,1
 %b=add i64 %rsi,2
 %r=call preserve_nonecc i64 @cp(i64 %st,i64 %rsp,i64 %rbp,i64 %a,i64 %b,i64 %r13,i64 %r14,i64 %r15,i64 %tab,i64 %rdi,i64 %rsi)
 %s=call preserve_nonecc i64 @cp(i64 %st,i64 %rsp,i64 %rbp,i64 %a,i64 %b,i64 %r13,i64 %r14,i64 %r15,i64 %tab,i64 %r,i64 %a)
 %t=add i64 %s,%b
 ret i64 %t }
declare i64 @cc(i64,i64,ptr swiftself,i64)
define i64 @std(i64 %rdi,i64 %rsi,ptr swiftself %st,i64 %rsp){
 %a=add i64 %rdi,1
 %b=add i64 %rsi,2
 %r=call i64 @cc(i64 %rdi,i64 %rsi,ptr swiftself %st,i64 %rsp)
 %s=call i64 @cc(i64 %r,i64 %a,ptr swiftself %st,i64 %rsp)
 %t=add i64 %s,%b
 ret i64 %t }
define {i64,i64,<4 x float>,<4 x float>} @ret4(i64 %a,i64 %b,<4 x float> %x,<4 x float> %y){
 %1=insertvalue {i64,i64,<4 x float>,<4 x float>} undef,i64 %b,0
 %2=insertvalue {i64,i64,<4 x float>,<4 x float>} %1,i64 %a,1
 %3=insertvalue {i64,i64,<4 x float>,<4 x float>} %2,<4 x float> %y,2
 %4=insertvalue {i64,i64,<4 x float>,<4 x float>} %3,<4 x float> %x,3
 ret {i64,i64,<4 x float>,<4 x float>} %4 }
