// Calls the switches in tables.S with every value.
#include <stdio.h>

typedef unsigned Switch(unsigned);
Switch scaled_index, sum_with_lea, kept_on_stack, no_unwind_table;
double old_varargs(int count, ...);

int main(void) {
  static const struct { const char *name; Switch *f; } all[] = {{"scaled index", scaled_index}, {"sum with lea", sum_with_lea}, {"kept on the stack", kept_on_stack}, {"no unwind table", no_unwind_table}};
  for (unsigned i = 0; i < sizeof all / sizeof *all; i++)
    for (unsigned v = 0; v < 6; v++) printf("%s, %u: %u\n", all[i].name, v, all[i].f(v));
  printf("%g\n", old_varargs(1));
  printf("%g\n", old_varargs(1, 1.0));
  printf("%g\n", old_varargs(2, 1.0, 2.0));
  printf("%g\n", old_varargs(3, 1.0, 2.0, 4.0));
  printf("%g\n", old_varargs(5, 1.0, 2.0, 4.0, 8.0, 16.0));
  printf("%g\n", old_varargs(8, 1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 64.0, 128.0));
  return 0;
}
