// C++ exceptions through every kind of frame.
#include <cstdio>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

#include "watch.h"

struct Noisy {
  std::string name;
  explicit Noisy(std::string n) : name(std::move(n)) { printf("+%s ", name.c_str()); }
  ~Noisy() { printf("-%s ", name.c_str()); }
};
struct Base { virtual ~Base() = default; virtual int id() const { return 1; } };
struct Left : virtual Base { int id() const override { return 2; } };
struct Right : virtual Base { int extra = 77; };
struct Bottom : Left, Right { int id() const override { return 3; } };

__attribute__((noinline)) int deep(int n, int kind) {
  Noisy a("d" + std::to_string(n));
  if (n) return deep(n - 1, kind) + 1;
  switch (kind) {
    case 0: throw 42;
    case 1: throw std::runtime_error("runtime");
    case 2: throw Bottom();
    case 3: throw std::string("text");
    case 4: throw static_cast<const char*>("literal");
    case 5: return std::stoi("not a number");  // thrown inside libstdc++
    case 6: return int(std::vector<int>(3).at(10));
    case 7: std::map<int, int>().at(5); break;
  }
  return 0;
}

// Many live values across a call that throws: they must survive in the handler.
__attribute__((noinline)) double keeps(int a, int b, int c, int d, int e, int f, double x, double y) {
  int p = a * b, q = c * d, r = e * f, s = a + b + c + d, t = e - f, u = p ^ q;
  double z = x * y, w = x + y;
  try {
    p += deep(1, 0);
  } catch (int v) {
    return p + 2 * q + 3 * r + 4 * s + 5 * t + 6 * u + v + z * w;
  }
  return -1;
}

int filterTest(int kind) {
  try {
    try {
      deep(2, kind);
    } catch (const std::logic_error& e) {
      printf("[logic %s] ", e.what());
      throw;
    } catch (int) {
      printf("[int] ");
      throw std::out_of_range("changed");
    }
  } catch (const std::exception& e) {
    printf("[%s] ", typeid(e) == typeid(std::out_of_range) ? "out_of_range" : typeid(e).name());
  } catch (Base& b) {
    printf("[base %d extra %d] ", b.id(), dynamic_cast<Right&>(b).extra);
  } catch (const std::string& s) {
    printf("[string %s] ", s.c_str());
  } catch (...) {
    printf("[other] ");
  }
  puts("");
  return kind;
}

void nested() {
  try {
    try { throw std::runtime_error("inner"); }
    catch (...) { std::throw_with_nested(std::logic_error("outer")); }
  } catch (const std::exception& e) {
    printf("%s <- ", e.what());
    try { std::rethrow_if_nested(e); } catch (const std::exception& i) { puts(i.what()); }
  }
}

struct Thrower { ~Thrower() noexcept(false) { if (!std::uncaught_exceptions()) throw 5; } };

// The exception passes a function without a contract, then the caller of the handler looks at its registers.
void throws(void* p) { if (use_registers(*static_cast<int*>(p))) throw *static_cast<int*>(p); }
void catches(void* p) { try { watch(throws, p, 500); } catch (int v) { *static_cast<int*>(p) = v + 1; } }

int main() {
  for (int k = 0; k < 8; k++) filterTest(k);
  printf("%.3f\n", keeps(3, 5, 7, 11, 13, 17, 1.5, 2.25));
  nested();
  try { Thrower t; } catch (int v) { printf("from destructor %d\n", v); }
  std::function<int(int)> f = [&](int n) -> int { if (n > 3) throw n; return f(n + 1); };
  try { f(0); } catch (int n) { printf("through std::function %d\n", n); }
  int passed = 7, changed = watch(catches, &passed, 100);
  printf("through assembly: %d, %d registers changed\n", passed, changed);
  std::exception_ptr kept;
  try { deep(0, 1); } catch (...) { kept = std::current_exception(); }
  try { std::rethrow_exception(kept); } catch (const std::exception& e) { printf("later: %s\n", e.what()); }
  long sum = 0;
  for (int i = 0; i < 20000; i++) try { if (i % 3) throw i; sum++; } catch (int v) { sum += v; }
  printf("many: %ld\n", sum);
  std::cout << "iostream " << 1.25 << " " << std::hex << 255 << std::endl;
  std::cin.exceptions(std::ios::failbit);
  try { int x; std::cin >> x; } catch (const std::ios_base::failure&) { puts("stream failure"); }
  std::set_terminate([] { puts("terminate"); fflush(stdout); _Exit(3); });
  auto quiet = []() noexcept { deep(0, 0); };
  quiet();
}
