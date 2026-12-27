.text
// guest rsp = x21, state = x20. Class B return protocol: callee pops guest return address into x16, caller verifies it.
.macro GCALL target, gret
 mov  x16, #\gret
 str  x16, [x21,#-8]!
 bl   \target
 mov  x17, #\gret
 cmp  x16, x17
 b.ne ret_mismatch
.endm
callee_ok:  add x0,x0,#1
 ldr x16,[x21],#8
 ret
callee_nopop: add x0,x0,#1        // bug from v0.3: no pop
 mov x16,#0x1234
 ret
callee_tamper: mov x16,#0x5678    // guest replaces its return address
 str x16,[x21]
 ldr x16,[x21],#8
 ret
ret_mismatch: mov x0,#-1
 mov x9,x16
 b out
.macro T name,cal
.globl \name
.type \name,%function
\name: stp x29,x30,[sp,#-48]!
 stp x20,x21,[sp,#16]
 str x22,[sp,#32]
 mov x21,x1
 mov x22,x1
 .rept 3
 GCALL \cal, 0x1234
 .endr
 b out
.endm
T t_ok,callee_ok
T t_nopop,callee_nopop
T t_tamper,callee_tamper
out: sub x1,x21,x22
 str x1,[x2]
 ldr x22,[sp,#32]
 ldp x20,x21,[sp,#16]
 ldp x29,x30,[sp],#48
 ret
