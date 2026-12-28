// The x87 floating-point unit in software. ARM64 has no 80-bit numbers, and
// compilers only use x87 for `long double`, so this aims at exact results, not
// at speed: every rounding mode and precision setting gives the same bits as an
// x86 processor. Not modelled: exception flags, stack faults, C1 after rounding.
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

#include "guest_state.h"

namespace {

using u64 = uint64_t;
using u128 = unsigned __int128;

enum { C0 = 1 << 8, C1 = 1 << 9, C2 = 1 << 10, C3 = 1 << 14, CONDITIONS = C0 | C1 | C2 | C3 };
enum Rounding { NEAREST, DOWN, UP, ZERO };
constexpr int kMin = -16382, kMax = 16383;

struct Raw { u64 mantissa; uint16_t se; };  // the 80-bit format itself
constexpr Raw kInvalid{0xc000000000000000, 0xffff};

// A finite value is (-1)^sign * mantissa * 2^(exponent - 63), bit 63 set unless zero.
struct Number {
  enum Kind { Finite, Infinite, Nan, Invalid } kind;
  bool sign;
  int exponent;
  u64 mantissa;
  bool zero() const { return kind == Finite && !mantissa; }
  bool nan() const { return kind == Nan || kind == Invalid; }
};

Number unpack(Raw r) {
  Number n{Number::Finite, bool(r.se >> 15), (r.se & 0x7fff) - 16383, r.mantissa};
  bool integer = r.mantissa >> 63;
  if ((r.se & 0x7fff) == 0x7fff) n.kind = !integer ? Number::Invalid : r.mantissa << 1 ? Number::Nan : Number::Infinite;
  else if (r.se & 0x7fff) { if (!integer) n.kind = Number::Invalid; }
  else if (r.mantissa) { int z = __builtin_clzll(r.mantissa); n.exponent = kMin - z; n.mantissa <<= z; }
  return n;
}

u128 shiftRight(u128 v, int by) {  // keeps lost bits visible in bit 0
  if (by <= 0) return v;
  if (by > 127) return v != 0;
  return v >> by | ((v << (128 - by)) != 0);
}

int normalize(u128& v) {
  int z = u64(v >> 64) ? __builtin_clzll(u64(v >> 64)) : 64 + __builtin_clzll(u64(v));
  v <<= z;
  return z;
}

struct Rounded { bool infinite; int exponent; u64 mantissa; };  // mantissa is right-aligned, `precision` bits

// Rounds v * 2^(exponent - 127), where bit 127 of v is set.
Rounded round(bool sign, int exponent, u128 v, int precision, int lowest, int highest, Rounding mode) {
  if (exponent < lowest) { v = shiftRight(v, lowest - exponent); exponent = lowest; }
  int drop = 128 - precision;
  u128 kept = v >> drop, rest = v << precision, half = u128(1) << 127;
  bool up = mode == NEAREST ? rest > half || (rest == half && (kept & 1)) : mode == UP ? rest && !sign : mode == DOWN ? rest && sign : false;
  kept += up;
  if (kept >> precision) { kept >>= 1; exponent++; }
  if (exponent > highest) {
    bool infinite = mode == NEAREST || (mode == UP && !sign) || (mode == DOWN && sign);
    return {infinite, highest, u64((u128(1) << precision) - 1)};
  }
  return {false, exponent, u64(kept)};
}

struct Control { Rounding rounding; int precision; };
constexpr Control kExact{NEAREST, 64};

Raw zero(bool sign) { return {0, uint16_t(sign << 15)}; }
Raw infinity(bool sign) { return {u64(1) << 63, uint16_t(sign << 15 | 0x7fff)}; }

Raw pack(bool sign, int exponent, u128 v, Control c) {
  if (!v) return zero(sign);
  exponent -= normalize(v);
  auto r = round(sign, exponent, v, c.precision, kMin, kMax, c.rounding);
  if (r.infinite) return infinity(sign);
  u64 m = r.mantissa << (64 - c.precision);
  return {m, uint16_t(sign << 15 | (m >> 63 ? r.exponent + 16383 : 0))};
}

Raw quiet(Raw r) { r.mantissa |= u64(1) << 62; return r; }

Raw propagate(Raw a, Raw b) {
  Number x = unpack(a), y = unpack(b);
  if (x.kind == Number::Invalid || y.kind == Number::Invalid) return kInvalid;
  if (!y.nan()) return quiet(a);
  if (!x.nan()) return quiet(b);
  bool qa = a.mantissa >> 62 & 1, qb = b.mantissa >> 62 & 1;
  if (qa != qb) return qa ? a : b;
  if (a.mantissa != b.mantissa) return quiet(a.mantissa > b.mantissa ? a : b);
  return quiet(a.se < b.se ? a : b);
}

Raw add(Raw a, Raw b, bool subtract, Control c) {
  Number x = unpack(a), y = unpack(b);
  if (x.nan() || y.nan()) return propagate(a, b);
  y.sign ^= subtract;
  if (x.kind == Number::Infinite) return y.kind == Number::Infinite && x.sign != y.sign ? kInvalid : infinity(x.sign);
  if (y.kind == Number::Infinite) return infinity(y.sign);
  if (x.zero() && y.zero()) return zero(x.sign == y.sign ? x.sign : c.rounding == DOWN);
  if (x.zero()) return pack(y.sign, y.exponent, u128(y.mantissa) << 64, c);
  if (y.zero()) return pack(x.sign, x.exponent, u128(x.mantissa) << 64, c);
  if (x.exponent < y.exponent) std::swap(x, y);
  u128 p = u128(x.mantissa) << 62, q = shiftRight(u128(y.mantissa) << 62, x.exponent - y.exponent);
  if (x.sign == y.sign) return pack(x.sign, x.exponent + 2, p + q, c);
  if (p == q) return zero(c.rounding == DOWN);
  return p > q ? pack(x.sign, x.exponent + 2, p - q, c) : pack(y.sign, x.exponent + 2, q - p, c);
}

Raw multiply(Raw a, Raw b, Control c) {
  Number x = unpack(a), y = unpack(b);
  if (x.nan() || y.nan()) return propagate(a, b);
  bool sign = x.sign ^ y.sign;
  if (x.kind == Number::Infinite || y.kind == Number::Infinite) return x.zero() || y.zero() ? kInvalid : infinity(sign);
  return pack(sign, x.exponent + y.exponent + 1, u128(x.mantissa) * y.mantissa, c);
}

Raw divide(Raw a, Raw b, Control c) {
  Number x = unpack(a), y = unpack(b);
  if (x.nan() || y.nan()) return propagate(a, b);
  bool sign = x.sign ^ y.sign;
  if (x.kind == Number::Infinite) return y.kind == Number::Infinite ? kInvalid : infinity(sign);
  if (y.kind == Number::Infinite) return zero(sign);
  if (y.zero()) return x.zero() ? kInvalid : infinity(sign);
  if (x.zero()) return zero(sign);
  u128 n = u128(x.mantissa) << 64, q = n / y.mantissa, r = n % y.mantissa;
  r <<= 62;
  q = q << 62 | r / y.mantissa;
  q |= r % y.mantissa != 0;
  return pack(sign, x.exponent - y.exponent + 1, q, c);
}

Raw squareRoot(Raw a, Control c) {
  Number x = unpack(a);
  if (x.nan()) return propagate(a, a);
  if (x.zero()) return a;
  if (x.sign) return kInvalid;
  if (x.kind == Number::Infinite) return a;
  int odd = x.exponent & 1;
  u128 digits = u128(x.mantissa) << (63 + odd), root = 0, rest = 0;
  for (int i = 0; i < 67; i++) {
    rest = rest << 2 | digits >> 126;
    digits <<= 2;
    u128 trial = root << 2 | 1;
    root <<= 1;
    if (rest >= trial) { rest -= trial; root |= 1; }
  }
  return pack(false, (x.exponent - odd) / 2, root << 61 | (rest != 0), c);
}

Raw roundToInteger(Raw a, Rounding mode) {
  Number x = unpack(a);
  if (x.nan()) return propagate(a, a);
  if (x.kind == Number::Infinite || x.zero() || x.exponent >= 63) return a;
  // Rounding with the unit as the lowest representable step.
  u128 v = shiftRight(u128(x.mantissa) << 63, 63 - x.exponent);  // bit 63 is the unit
  u64 whole = u64(v >> 63), rest = u64(v) << 1;
  u64 half = u64(1) << 63;
  whole += mode == NEAREST ? rest > half || (rest == half && (whole & 1)) : mode == UP ? rest && !x.sign : mode == DOWN ? rest && x.sign : 0;
  return pack(x.sign, 127, whole, kExact);
}

// ---- memory formats

template <class T> T get(u64 at) { T v; memcpy(&v, reinterpret_cast<void*>(at), sizeof v); return v; }
template <class T> void put(u64 at, T v) { memcpy(reinterpret_cast<void*>(at), &v, sizeof v); }

Raw fromInteger(int64_t v) { return v ? pack(v < 0, 127, v < 0 ? -u64(v) : u64(v), kExact) : zero(false); }

Raw fromBinary(u64 bits, int exponentBits, int fractionBits) {
  bool sign = bits >> (exponentBits + fractionBits);
  int all = (1 << exponentBits) - 1, e = int(bits >> fractionBits) & all, bias = all >> 1;
  u64 f = bits & ((u64(1) << fractionBits) - 1), m = f << (63 - fractionBits);
  if (e == all) return {u64(1) << 63 | m, uint16_t(sign << 15 | 0x7fff)};
  if (e) return {u64(1) << 63 | m, uint16_t(sign << 15 | (e - bias + 16383))};
  return f ? pack(sign, 1 - bias, u128(m) << 64, kExact) : zero(sign);
}

u64 toBinary(Raw r, int exponentBits, int fractionBits, Rounding mode) {
  Number x = unpack(r);
  u64 all = (u64(1) << exponentBits) - 1, sign = u64(x.sign) << (exponentBits + fractionBits), fraction = (u64(1) << fractionBits) - 1;
  int bias = int(all >> 1);
  if (x.kind == Number::Invalid) { r = kInvalid; sign = u64(1) << (exponentBits + fractionBits); }
  if (x.nan()) return sign | all << fractionBits | (quiet(r).mantissa >> (63 - fractionBits) & fraction);
  if (x.kind == Number::Infinite) return sign | all << fractionBits;
  if (x.zero()) return sign;
  auto v = round(x.sign, x.exponent, u128(x.mantissa) << 64, fractionBits + 1, 1 - bias, bias, mode);
  if (v.infinite) return sign | all << fractionBits;
  bool normal = v.mantissa >> fractionBits;
  return sign | u64(normal ? v.exponent + bias : 0) << fractionBits | (v.mantissa & fraction);
}

int64_t toInteger(Raw r, int bits, Rounding mode) {
  int64_t indefinite = INT64_MIN >> (64 - bits);
  if (unpack(r).kind != Number::Finite) return indefinite;
  Number x = unpack(roundToInteger(r, mode));
  if (x.zero()) return 0;
  if (x.exponent >= bits - 1) return indefinite;  // the most negative number is its own error value
  u64 m = x.mantissa >> (63 - x.exponent);
  return x.sign ? -int64_t(m) : int64_t(m);
}

// Loads are ordered like any other x86 load, stores like any other store.
Raw load(u64 at, uint32_t kind) {
  Raw r{};
  switch (kind) {
    case X87_F32: r = fromBinary(get<uint32_t>(at), 8, 23); break;
    case X87_F64: r = fromBinary(get<u64>(at), 11, 52); break;
    case X87_F80: r = {get<u64>(at), get<uint16_t>(at + 8)}; break;
    case X87_I16: r = fromInteger(get<int16_t>(at)); break;
    case X87_I32: r = fromInteger(get<int32_t>(at)); break;
    case X87_I64: r = fromInteger(get<int64_t>(at)); break;
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  return r;
}

// ---- register stack

uint16_t controlWord(const GuestState* s) { return s->x87_control ^ X87_CONTROL_RESET; }
Control control(const GuestState* s) {
  static const int precision[4] = {24, 64, 53, 64};
  uint16_t w = controlWord(s);
  return {Rounding(w >> 10 & 3), precision[w >> 8 & 3]};
}
uint8_t* slot(GuestState* s, uint32_t i) { return s->st[(s->x87_top + i) & 7]; }
Raw st(GuestState* s, uint32_t i) { Raw r; memcpy(&r.mantissa, slot(s, i), 8); memcpy(&r.se, slot(s, i) + 8, 2); return r; }
void setSt(GuestState* s, uint32_t i, Raw r) { memcpy(slot(s, i), &r.mantissa, 8); memcpy(slot(s, i) + 8, &r.se, 2); }
void push(GuestState* s, Raw r) { s->x87_top = (s->x87_top - 1) & 7; setSt(s, 0, r); }
void pop(GuestState* s, uint32_t n) { s->x87_top = (s->x87_top + n) & 7; }
void conditions(GuestState* s, uint32_t c) { s->x87_status = uint16_t((s->x87_status & ~CONDITIONS) | c); }

Raw arithmetic(uint32_t op, Raw a, Raw b, Control c) {
  switch (op) {
    case X87_ADD: return add(a, b, false, c);
    case X87_SUB: return add(a, b, true, c);
    case X87_SUBR: return add(b, a, true, c);
    case X87_MUL: return multiply(a, b, c);
    case X87_DIV: return divide(a, b, c);
    default: return divide(b, a, c);
  }
}

uint32_t compare(Raw a, Raw b) {
  Number x = unpack(a), y = unpack(b);
  if (x.nan() || y.nan()) return FLAG_ZF | FLAG_PF | FLAG_CF;
  if (x.zero() && y.zero()) return FLAG_ZF;
  auto rank = [](const Number& n) { return n.zero() ? -100000 : n.kind == Number::Infinite ? 100000 : n.exponent; };
  int order;
  if (x.zero() || y.zero() || x.sign == y.sign) {
    bool sign = x.zero() ? y.sign : x.sign;
    order = rank(x) != rank(y) ? (rank(x) < rank(y) ? -1 : 1) : x.kind == Number::Infinite || x.mantissa == y.mantissa ? 0 : x.mantissa < y.mantissa ? -1 : 1;
    if (sign) order = -order;
  } else order = x.sign ? -1 : 1;
  return order == 0 ? FLAG_ZF : order < 0 ? FLAG_CF : 0;
}

// Partial remainder: exact, and large quotients take several rounds, as on x86.
// fprem1 (`nearest`) rounds the quotient to the nearest number, fprem cuts it.
void remainder(GuestState* s, bool nearest) {
  Raw a = st(s, 0), b = st(s, 1);
  Number x = unpack(a), y = unpack(b);
  conditions(s, 0);
  if (x.nan() || y.nan()) return setSt(s, 0, propagate(a, b));
  if (x.kind == Number::Infinite || y.zero()) return setSt(s, 0, kInvalid);
  if (x.zero()) return;
  if (y.kind == Number::Infinite || x.exponent < y.exponent - nearest) return setSt(s, 0, pack(x.sign, x.exponent, u128(x.mantissa) << 64, kExact));
  if (x.exponent < y.exponent) {  // at least a quarter of y: only its own half matters
    if (x.mantissa <= y.mantissa) return;
    setSt(s, 0, pack(!x.sign, x.exponent + 64, (u128(y.mantissa) << 1) - x.mantissa, kExact));
    return conditions(s, C1);
  }
  int d = x.exponent - y.exponent, skip = 0;
  if (d >= 64) { int n = 32 + d % 32; skip = d - n; d = n; }
  u128 r = x.mantissa;
  u64 q = 0;
  for (int i = d;; i--) {
    q <<= 1;
    if (r >= y.mantissa) { r -= y.mantissa; q |= 1; }
    if (!i) break;
    r <<= 1;
  }
  if (nearest && !skip && (2 * r > y.mantissa || (2 * r == y.mantissa && (q & 1)))) { r = y.mantissa - r; x.sign ^= 1; q++; }
  setSt(s, 0, pack(x.sign, y.exponent + skip + 64, r, kExact));
  conditions(s, skip ? C2 : (q & 4 ? C0 : 0) | (q & 2 ? C3 : 0) | (q & 1 ? C1 : 0));
}

// ---- logarithms and angles
// Computed in the 113-bit format that ARM64 systems use for `long double`, then
// rounded once: a processor may differ in the last of its 64 bits.

using Wide = long double;

Wide widen(Raw a) {
  if (unpack(a).kind == Number::Invalid) a = kInvalid;
  u128 bits = u128(a.se) << 112 | u128(a.mantissa << 1 >> 1) << 49;
  Wide w;
  static_assert(sizeof w == sizeof bits);
  memcpy(&w, &bits, sizeof w);
  return w;
}

Raw narrow(Wide w) {
  if (std::isnan(w)) return kInvalid;
  u128 bits;
  memcpy(&bits, &w, sizeof bits);
  bool sign = bits >> 127;
  int e = int(bits >> 112) & 0x7fff;
  if (e == 0x7fff) return infinity(sign);
  u128 f = bits << 16 >> 16;
  return pack(sign, (e ? e : 1) - 16383, (f | u128(e != 0) << 112) << 15, kExact);
}

void transcendental(GuestState* s, uint32_t op, Raw a, Raw other) {
  constexpr Wide kLn2 = 0.693147180559945309417232121458176568L;
  bool two = op == X87_Y_LOG2_X || op == X87_Y_LOG2_X1 || op == X87_ARCTANGENT;
  Raw wrong = two && unpack(other).nan() ? propagate(a, other) : propagate(a, a);
  bool nan = unpack(a).nan() || (two && unpack(other).nan());
  Wide x = widen(a), y = widen(other);
  auto pick = [&](Wide v) { return nan ? wrong : narrow(v); };
  switch (op) {
    case X87_Y_LOG2_X: pop(s, 1); return setSt(s, 0, pick(y * log2l(x)));
    case X87_Y_LOG2_X1: pop(s, 1); return setSt(s, 0, pick(y * (log1pl(x) / kLn2)));
    case X87_ARCTANGENT: pop(s, 1); return setSt(s, 0, pick(atan2l(y, x)));
    case X87_EXP2_M1: return setSt(s, 0, pick(expm1l(x * kLn2)));
  }
  conditions(s, 0);
  if (unpack(a).kind == Number::Finite && unpack(a).exponent >= 63) return conditions(s, C2);  // too large: the program has to reduce it
  setSt(s, 0, pick(op == X87_COSINE ? cosl(x) : op == X87_TANGENT ? tanl(x) : sinl(x)));
  if (op == X87_SINE_COSINE) push(s, pick(cosl(x)));
  if (op == X87_TANGENT) push(s, std::isfinite(x) ? Raw{u64(1) << 63, 16383} : pick(x - x));
}

// st(0) * 2^st(1), with st(1) cut to an integer.
Raw scale(Raw a, Raw by, Control c) {
  Number x = unpack(a), y = unpack(by);
  if (x.nan() || y.nan()) return propagate(a, by);
  if (y.kind == Number::Infinite) return y.sign ? (x.kind == Number::Infinite ? kInvalid : zero(x.sign)) : x.zero() ? kInvalid : infinity(x.sign);
  if (x.kind == Number::Infinite || x.zero() || y.zero()) return a;
  int n = y.exponent < 20 ? int(toInteger(by, 32, ZERO)) : y.sign ? -(1 << 20) : 1 << 20;
  return pack(x.sign, x.exponent + n, u128(x.mantissa) << 64, {c.rounding, 64});
}

void extract(GuestState* s, Raw a) {
  Number x = unpack(a);
  if (x.nan()) { setSt(s, 0, propagate(a, a)); return push(s, propagate(a, a)); }
  if (x.kind == Number::Infinite) { setSt(s, 0, infinity(false)); return push(s, a); }
  if (x.zero()) { setSt(s, 0, infinity(true)); return push(s, a); }
  setSt(s, 0, fromInteger(x.exponent));
  push(s, {x.mantissa, uint16_t(x.sign << 15 | 16383)});
}

}  // namespace

extern "C" {

void monarch_x87_load(GuestState* s, u64 at, uint32_t kind) {
  Raw r = load(at, kind);
  if (kind != X87_F80 && unpack(r).kind == Number::Nan) r = quiet(r);
  push(s, r);
}

void monarch_x87_store(GuestState* s, u64 at, uint32_t kind, uint32_t pops) {
  Raw r = st(s, 0);
  Rounding mode = kind & X87_TRUNCATE ? ZERO : control(s).rounding;
  std::atomic_thread_fence(std::memory_order_release);
  switch (kind & ~X87_TRUNCATE) {
    case X87_F32: put(at, uint32_t(toBinary(r, 8, 23, mode))); break;
    case X87_F64: put(at, toBinary(r, 11, 52, mode)); break;
    case X87_F80: put(at, r.mantissa); put(at + 8, r.se); break;
    case X87_I16: put(at, int16_t(toInteger(r, 16, mode))); break;
    case X87_I32: put(at, int32_t(toInteger(r, 32, mode))); break;
    case X87_I64: put(at, toInteger(r, 64, mode)); break;
  }
  pop(s, pops);
}

void monarch_x87_arithmetic(GuestState* s, uint32_t op, uint32_t to, uint32_t from, uint32_t pops) {
  setSt(s, to, arithmetic(op, st(s, to), st(s, from), control(s)));
  pop(s, pops);
}

void monarch_x87_arithmetic_memory(GuestState* s, uint32_t op, u64 at, uint32_t kind) {
  setSt(s, 0, arithmetic(op, st(s, 0), load(at, kind), control(s)));
}

// Returns the result as EFLAGS bits and also leaves it in the status word.
uint32_t monarch_x87_compare(GuestState* s, uint32_t with, uint32_t pops, uint32_t toStatus) {
  uint32_t f = compare(st(s, 0), st(s, with));
  if (toStatus) conditions(s, (f & FLAG_CF ? C0 : 0) | (f & FLAG_PF ? C2 : 0) | (f & FLAG_ZF ? C3 : 0));
  pop(s, pops);
  return f;
}

void monarch_x87_compare_memory(GuestState* s, u64 at, uint32_t kind, uint32_t pops) {
  uint32_t f = compare(st(s, 0), load(at, kind));
  conditions(s, (f & FLAG_CF ? C0 : 0) | (f & FLAG_PF ? C2 : 0) | (f & FLAG_ZF ? C3 : 0));
  pop(s, pops);
}

void monarch_x87_register(GuestState* s, uint32_t op, uint32_t i) {
  Raw a = st(s, 0), other = st(s, i);
  switch (op) {
    case X87_PUSH: push(s, other); break;
    case X87_COPY: setSt(s, i, a); break;
    case X87_COPY_POP: setSt(s, i, a); pop(s, 1); break;
    case X87_MOVE: setSt(s, 0, other); break;
    case X87_EXCHANGE: setSt(s, i, a); setSt(s, 0, other); break;
    case X87_POP: pop(s, 1); break;
    case X87_ONE: push(s, {u64(1) << 63, 16383}); break;
    case X87_ZERO: push(s, zero(false)); break;
    case X87_NEGATE: a.se ^= 0x8000; setSt(s, 0, a); break;
    case X87_ABS: a.se &= 0x7fff; setSt(s, 0, a); break;
    case X87_SQRT: setSt(s, 0, squareRoot(a, control(s))); break;
    case X87_ROUND: setSt(s, 0, roundToInteger(a, control(s).rounding)); break;
    case X87_REMAINDER: remainder(s, false); break;
    case X87_REMAINDER_NEAREST: remainder(s, true); break;
    // The nearest values; x86 rounds these by the current mode.
    case X87_PI: push(s, {0xc90fdaa22168c235, 16384}); break;
    case X87_LOG2_10: push(s, {0xd49a784bcd1b8afe, 16384}); break;
    case X87_LOG2_E: push(s, {0xb8aa3b295c17f0bc, 16383}); break;
    case X87_LOG10_2: push(s, {0x9a209a84fbcff799, 16381}); break;
    case X87_LN_2: push(s, {0xb17217f7d1cf79ac, 16382}); break;
    case X87_SCALE: setSt(s, 0, scale(a, other, control(s))); break;
    case X87_EXTRACT: extract(s, a); break;
    case X87_RESET: s->x87_control = s->x87_status = s->x87_top = 0; break;
    case X87_EXAMINE: {
      Number n = unpack(a);
      uint32_t c = n.kind == Number::Invalid ? 0 : n.kind == Number::Nan ? C0 : n.kind == Number::Infinite ? C0 | C2 : n.zero() ? C3 : a.se & 0x7fff ? C2 : C2 | C3;
      conditions(s, c | (a.se >> 15 ? C1 : 0));
      break;
    }
    case X87_TEST: {
      uint32_t f = compare(a, zero(false));
      conditions(s, (f & FLAG_CF ? C0 : 0) | (f & FLAG_PF ? C2 : 0) | (f & FLAG_ZF ? C3 : 0));
      break;
    }
    default: transcendental(s, op, a, other); break;
  }
}

uint32_t monarch_x87_status(GuestState* s) { return s->x87_status | uint32_t(s->x87_top) << 11; }
uint32_t monarch_x87_control(GuestState* s) { return controlWord(s); }
void monarch_x87_set_control(GuestState* s, uint32_t w) { s->x87_control = uint16_t(w | 0x40) ^ X87_CONTROL_RESET; }

namespace {
void setStatus(GuestState* s, uint32_t w) { s->x87_status = uint16_t(w & ~0x3800u); s->x87_top = w >> 11 & 7; }
}

// fnstenv and fldenv. Which registers are in use is not tracked: they are
// reported as empty, and what the program says about it is ignored.
void monarch_x87_environment(GuestState* s, u64 at, uint32_t restore) {
  if (restore) {
    monarch_x87_set_control(s, get<uint16_t>(at));
    return setStatus(s, get<uint16_t>(at + 4));
  }
  uint32_t v[7] = {0xffff0000u | controlWord(s), 0xffff0000u | monarch_x87_status(s), 0xffffffffu, 0, 0, 0, 0xffff0000u};
  memcpy(reinterpret_cast<void*>(at), v, sizeof v);
  monarch_x87_set_control(s, controlWord(s) | 0x3fu);
}

// fxsave and fxrstor.
void monarch_x87_registers(GuestState* s, u64 at, uint32_t restore) {
  if (restore) {
    monarch_x87_set_control(s, get<uint16_t>(at));
    setStatus(s, get<uint16_t>(at + 2));
    monarch_set_mxcsr(s, get<uint32_t>(at + 24));
    for (int i = 0; i < 8; i++) setSt(s, i, {get<u64>(at + 32 + 16 * i), get<uint16_t>(at + 40 + 16 * i)});
    memcpy(s->xmm, reinterpret_cast<void*>(at + 160), sizeof s->xmm);
    return;
  }
  memset(reinterpret_cast<void*>(at), 0, 160);
  put(at, controlWord(s));
  put(at + 2, uint16_t(monarch_x87_status(s)));
  put(at + 24, uint32_t(s->mxcsr ^ MXCSR_RESET));
  put(at + 28, uint32_t(0xffff));
  for (int i = 0; i < 8; i++) { Raw r = st(s, i); put(at + 32 + 16 * i, r.mantissa); put(at + 40 + 16 * i, r.se); }
  memcpy(reinterpret_cast<void*>(at + 160), s->xmm, sizeof s->xmm);
}

}  // extern "C"
