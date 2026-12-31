// Calls between files: a library that changed after the program was recompiled,
// a function that the program replaces, and functions that ask who called them.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "library.h"

long replaced(long a, long b) { return a * 100 + b; }

static int order(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

int main(void) {
  for (long i = 0; i < 8; i++)
    printf("%ld %ld %.3f\n", combine(i, i + 1, i + 2), callReplaced(i, 7 - i), mix(0.5 * (double)i, 3, 0.25));
  // Distances inside this file, so they do not depend on where it is loaded.
  printf("called from main+%ld and main+%ld\n", (long)((char *)returnAddress() - (char *)main), (long)((char *)jumpToReturnAddress() - (char *)main));
  int numbers[50];
  for (int i = 0; i < 50; i++) numbers[i] = i * 37 % 101;
  qsort(numbers, 50, sizeof *numbers, order);
  long sum = 0;
  for (int i = 0; i < 50; i++) sum = sum * 3 % 1000003 + numbers[i];
  char *text = strdup("one allocation");
  printf("%ld %s %zu\n", sum, text, strlen(text));
  free(text);
  printf("a library that is nowhere: %p\n", dlopen("libnowhere.so.5", RTLD_NOW));  // the runtime takes a note, see run.sh
  return 0;
}
