define i32 @mono(ptr %p){ %v=load atomic i32,ptr %p monotonic,align 4
 ret i32 %v }
define i32 @acq(ptr %p){ %v=load atomic i32,ptr %p acquire,align 4
 ret i32 %v }
define i32 @sb(ptr %p,ptr %q){ store atomic i32 1,ptr %p release,align 4
 %v=load atomic i32,ptr %q acquire,align 4
 ret i32 %v }
