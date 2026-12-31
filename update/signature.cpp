#include "signature.h"

#include <array>
#include <cstdint>

#include "../steam/sha256.h"

namespace monarch_update {
namespace {

constexpr int kWords = 64;                   // of 32 bits
using Number = std::array<uint32_t, kWords>;  // the lowest word is the first

int digit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

bool parse(std::string_view s, Number& n) {
  if (s.size() != kWords * 8) return false;
  n = {};
  for (size_t i = 0; i < s.size(); i++) {
    const int d = digit(s[s.size() - 1 - i]);
    if (d < 0) return false;
    n[i / 8] |= uint32_t(d) << i % 8 * 4;
  }
  return true;
}

bool less(const Number& a, const Number& b) {
  for (int i = kWords; i--;) if (a[size_t(i)] != b[size_t(i)]) return a[size_t(i)] < b[size_t(i)];
  return false;
}

void subtract(Number& a, const Number& b) {
  uint64_t borrow = 0;
  for (size_t i = 0; i < kWords; i++) {
    const uint64_t d = uint64_t(a[i]) - b[i] - borrow;
    a[i] = uint32_t(d);
    borrow = d >> 63;
  }
}

// a * b modulo n, bit by bit from the highest on. Slow, but there are only 17 of them.
Number multiply(const Number& a, const Number& b, const Number& n) {
  Number r{};
  auto add = [&](const Number& v) {  // both are smaller than n
    uint64_t carry = 0;
    for (size_t i = 0; i < kWords; i++) {
      carry += uint64_t(r[i]) + v[i];
      r[i] = uint32_t(carry);
      carry >>= 32;
    }
    if (carry || !less(r, n)) subtract(r, n);
  };
  for (int bit = kWords * 32; bit--;) {
    add(Number(r));
    if (b[size_t(bit / 32)] >> bit % 32 & 1) add(a);
  }
  return r;
}

}  // namespace

bool isSigned(std::string_view text, std::string_view signature, std::string_view key) {
  Number n, s;
  if (!parse(key, n) || !parse(signature, s) || !(n[kWords - 1] >> 31) || !(n[0] & 1) || !less(s, n)) return false;
  Number power = s;
  for (int i = 0; i < 16; i++) power = multiply(power, power, n);
  power = multiply(power, s, n);  // s to the power of 65537

  monarch_steam::Sha256 sum;
  sum.add(text.data(), text.size());
  std::string expected = "3031300d060960864801650304020105000420" + sum.finish();
  expected = "0001" + std::string(kWords * 8 - 6 - expected.size(), 'f') + "00" + expected;
  Number wanted;
  return parse(expected, wanted) && power == wanted;  // all of it, so there is no room for anything else
}

}  // namespace monarch_update
