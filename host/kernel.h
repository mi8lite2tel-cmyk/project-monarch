// The host has no libc: its own system calls, and the few functions on strings that it needs.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace host {

// The only `svc` of the host. The filter lets calls pass that come from here (filter.cpp).
extern "C" long monarchHostCall(long a, long b, long c, long d, long e, long f, long number);
extern "C" const char monarchHostCallEnd[];

template <typename T>
long word(T value) {
  if constexpr (requires { static_cast<long>(value); })
    return static_cast<long>(value);
  else
    return reinterpret_cast<long>(value);
}
template <typename... T>
long call(long number, T... arguments) {
  long a[6] = {word(arguments)...};
  return monarchHostCall(a[0], a[1], a[2], a[3], a[4], a[5], number);
}
inline bool failed(long result) { return static_cast<unsigned long>(result) > -4096ul; }

inline size_t length(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}
inline bool startsWith(const char* s, const char* start) {
  while (*start)
    if (*s++ != *start++) return false;
  return true;
}
inline bool same(const char* a, const char* b) {
  while (*a && *a == *b) ++a, ++b;
  return *a == *b;
}
inline const char* baseName(const char* path) {
  const char* name = path;
  for (const char* p = path; *p; ++p)
    if (*p == '/' && p[1]) name = p + 1;
  return name;
}

constexpr size_t kPath = 4096;

// Text of a limited size. What does not fit makes it bad.
template <size_t N>
struct Text {
  char data[N];
  size_t size = 0;
  bool good = true;
  Text() { data[0] = 0; }
  Text& add(const char* s, size_t n) {
    if (n >= N - size) return good = false, *this;
    for (size_t i = 0; i < n; ++i) data[size + i] = s[i];
    data[size += n] = 0;
    return *this;
  }
  Text& add(const char* s) { return add(s, length(s)); }
  Text& number(unsigned long value) {
    char digits[20];
    size_t n = 0;
    do digits[sizeof digits - ++n] = static_cast<char>('0' + value % 10); while (value /= 10);
    return add(digits + sizeof digits - n, n);
  }
};

// Says what went wrong before a program could start, and ends.
[[noreturn]] void stop(const char* what, const char* which);

}  // namespace host
