// Functions that end with a jump to a library function, and accesses to address 0.
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

static sigjmp_buf back;
static void caught(int s) { siglongjmp(back, s); }

// The linker's stub for printf lies below this function and is not the function itself.
__attribute__((noinline)) void tell(unsigned long v, const char *name, int loud) {
  static unsigned sum;
  sum ^= (unsigned)v;
  if (loud) printf("%s %X\n", name, sum ^ 0xffffffffu);
}

__attribute__((noinline)) void drop(void *p, int *count) {
  if (++*count > 1) free(p);
}

__attribute__((noinline)) int writeToNull(int now) {
  if (now) {
    __asm__ volatile("movl $13, 0" ::: "memory");
    return 6;
  }
  return 5;
}

__attribute__((noinline)) int readNull(int now) {
  int v = 5;
  if (now) __asm__ volatile("xorl %%ecx, %%ecx\n\tmovl (%%rcx), %0" : "=r"(v)::"rcx");
  return v;
}

int main(int argc, char **argv) {
  (void)argv;
  int count = 0;
  for (int i = 0; i < 3; i++) tell((unsigned long)i, "quiet", argc > 1);
  tell(9, "loud", argc);
  void *p = malloc(100);
  drop(p, &count);
  drop(p, &count);
  printf("count %d\n", count);

  signal(SIGSEGV, caught);
  int s = sigsetjmp(back, 1);
  if (s) printf("write: signal %d\n", s);
  else printf("write returned %d\n", writeToNull(argc));
  s = sigsetjmp(back, 1);
  if (s) printf("read: signal %d\n", s);
  else printf("read returned %d\n", readNull(argc));
  return 0;
}
