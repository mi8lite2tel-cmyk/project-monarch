.text
.globl call_lookup
.type call_lookup,%function
// C test wrapper: x0=guest target, x1=table, x2=state -> value returned by the function found. N=8 entries in the test
call_lookup:
 stp x29,x30,[sp,#-32]!
 stp x20,x28,[sp,#16]
 mov x16,x0
 mov x28,x1
 mov x20,x2
 ldr  x17, [x20, #152]
 sub  x17, x16, x17
 ror  x17, x17, #4
 mov  w9, #8
 cmp  x17, x9
 b.hs 1f
 ldrsw x17, [x28, x17, lsl #2]
 add  x17, x28, x17
 blr  x17
 b 2f
1: bl slow_stub
2: ldp x20,x28,[sp,#16]
 ldp x29,x30,[sp],#32
 ret
.globl slow_stub
slow_stub: mov x0,#-1
 ret
.globl fa
fa: mov x0,#1
 ret
.globl fb
fb: mov x0,#2
 ret
