// A program without the C library: it needs only the system loader and two libraries,
// which lie in different folders. One file, three parts.
#include <stddef.h>
long triple(long);
long twice(long);
#if defined ONE
long triple(long v) { return 3 * v; }
#elif defined TWO
long twice(long v) { return 2 * triple(v); }
#else
static long call(long n, long a, long b, long c) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
  return r;
}
__attribute__((used)) void run(void) {
  char text[24];
  size_t at = sizeof text;
  text[--at] = '\n';
  for (long v = twice(1234567); v; v /= 10) text[--at] = (char)('0' + v % 10);
  call(1, 1, (long)(text + at), (long)(sizeof text - at));
  call(231, 7, 0, 0);
}
__asm__(".globl _start\n_start: xor %ebp, %ebp\nand $-16, %rsp\ncall run\nhlt\n");
#endif
