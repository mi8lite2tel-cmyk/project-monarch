// The library behind libraries.c. The program is recompiled against VERSION 1,
// which ignores some arguments, and then runs with VERSION 2, which needs them.
#include "library.h"

#if VERSION == 1
long combine(long a, long b, long c) { (void)b, (void)c; return a * 3; }
double mix(double a, long b, double c) { (void)b, (void)c; return a; }
#else
long combine(long a, long b, long c) { return a * 3 + b * c; }
double mix(double a, long b, double c) { return a * (double)b + c; }
#endif

// The program has its own version of this one, and the library must use that.
long replaced(long a, long b) { (void)b; return a; }
long callReplaced(long a, long b) { return replaced(a, b) + 1; }

void *returnAddress(void) { return __builtin_return_address(0); }
void *jumpToReturnAddress(void) { return returnAddress(); }
