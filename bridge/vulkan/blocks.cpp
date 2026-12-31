// The formats are described in the Khronos Data Format Specification, chapters
// "S3TC", "RGTC" and "BPTC".
#include "blocks.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>

namespace monarch_blocks {
namespace {

template <class T> T load(const uint8_t* p) { T v; memcpy(&v, p, sizeof v); return v; }

// ---- BC1, BC2, BC3: two colours, the others lie between them

uint32_t colour(uint32_t r, uint32_t g, uint32_t b) { return r | g << 8 | b << 16 | 0xff000000; }

void colours(const uint8_t* block, bool cut, uint32_t hole, uint8_t* out, size_t row) {
  const uint32_t c[2] = {load<uint16_t>(block), load<uint16_t>(block + 2)};
  uint32_t part[2][3], palette[4];
  for (int i = 0; i < 2; i++) {
    const uint32_t r = c[i] >> 11, g = c[i] >> 5 & 63, b = c[i] & 31;
    part[i][0] = r << 3 | r >> 2, part[i][1] = g << 2 | g >> 4, part[i][2] = b << 3 | b >> 2;
    palette[i] = colour(part[i][0], part[i][1], part[i][2]);
  }
  auto between = [&](uint32_t first, uint32_t second) {
    uint32_t v[3];
    for (int k = 0; k < 3; k++) v[k] = (part[0][k] * first + part[1][k] * second + (first + second) / 2) / (first + second);
    return colour(v[0], v[1], v[2]);
  };
  const bool four = !cut || c[0] > c[1];
  palette[2] = four ? between(2, 1) : between(1, 1);
  palette[3] = four ? between(1, 2) : hole;
  uint32_t indices = load<uint32_t>(block + 4);
  for (int y = 0; y < 4; y++, out += row) {
    uint32_t pixels[4];
    for (int x = 0; x < 4; x++, indices >>= 2) pixels[x] = palette[indices & 3];
    memcpy(out, pixels, 16);
  }
}

// ---- BC4, BC5 and the alpha of BC3: one channel

template <class T> void channel(const uint8_t* block, uint8_t* out, size_t row, size_t step) {
  int v[8] = {T(block[0]), T(block[1])};
  const bool eight = v[0] > v[1];
  constexpr int kLow = std::is_signed_v<T> ? -127 : 0, kHigh = std::is_signed_v<T> ? 127 : 255;
  v[0] = std::max(v[0], kLow), v[1] = std::max(v[1], kLow);
  const int parts = eight ? 7 : 5;
  for (int i = 1; i < parts; i++) {
    const int sum = (parts - i) * v[0] + i * v[1];
    v[i + 1] = (sum + (sum < 0 ? -parts : parts) / 2) / parts;
  }
  if (!eight) v[6] = kLow, v[7] = kHigh;
  uint64_t indices = load<uint64_t>(block) >> 16;
  for (int y = 0; y < 4; y++, out += row) for (int x = 0; x < 4; x++, indices >>= 3) out[x * step] = uint8_t(v[indices & 7]);
}

// ---- BC6 and BC7: up to three pairs of colours, each for a part of the block

struct Bits {
  unsigned __int128 rest;
  explicit Bits(const uint8_t* block) : rest(load<unsigned __int128>(block)) {}
  uint32_t take(int count) {
    const uint32_t v = uint32_t(rest) & ((1u << count) - 1);
    rest >>= count;
    return v;
  }
};

constexpr uint8_t kWeights2[] = {0, 21, 43, 64}, kWeights3[] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr uint8_t kWeights4[] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
constexpr const uint8_t* weights(int bits) { return bits == 2 ? kWeights2 : bits == 3 ? kWeights3 : kWeights4; }

// Which of two parts each pixel is in, one bit each.
constexpr uint16_t kParts2[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80, 0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce, 0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
    0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a, 0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c, 0x9966, 0x0660,
    0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c, 0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22};
// Which of three, two bits each.
constexpr uint32_t kParts3[64] = {
    0xaa685050, 0x6a5a5040, 0x5a5a4200, 0x5450a0a8, 0xa5a50000, 0xa0a05050, 0x5555a0a0, 0x5a5a5050, 0xaa550000, 0xaa555500, 0xaaaa5500,
    0x90909090, 0x94949494, 0xa4a4a4a4, 0xa9a59450, 0x2a0a4250, 0xa5945040, 0x0a425054, 0xa5a5a500, 0x55a0a0a0, 0xa8a85454, 0x6a6a4040,
    0xa4a45000, 0x1a1a0500, 0x0050a4a4, 0xaaa59090, 0x14696914, 0x69691400, 0xa08585a0, 0xaa821414, 0x50a4a450, 0x6a5a0200, 0xa9a58000,
    0x5090a0a8, 0xa8a09050, 0x24242424, 0x00aa5500, 0x24924924, 0x24499224, 0x50a50a50, 0x500aa550, 0xaaaa4444, 0x66660000, 0xa5a0a5a0,
    0x50a050a0, 0x69286928, 0x44aaaa44, 0x66666600, 0xaa444444, 0x54a854a8, 0x95809580, 0x96969600, 0xa85454a8, 0x80959580, 0xaa141414,
    0x96960000, 0xaaaa1414, 0xa05050a0, 0xa0a5a5a0, 0x96000000, 0x40804080, 0xa9a8a9a8, 0xaaaaaa44, 0x2a4a5254};
// The index of one pixel in each part is stored with a bit less. In the first part that is pixel 0.
constexpr uint8_t kShort2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
                                 15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15};
constexpr uint8_t kShort3[2][64] = {
    {3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15,
     8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3},
    {15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8,
     15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8}};

uint32_t partOf(int parts, uint32_t shape, int pixel) {
  return parts == 1 ? 0 : parts == 2 ? kParts2[shape] >> pixel & 1 : kParts3[shape] >> (pixel * 2) & 3;
}
bool isShort(int parts, uint32_t shape, int pixel) {
  return !pixel || (parts == 2 && kShort2[shape] == pixel) || (parts == 3 && (kShort3[0][shape] == pixel || kShort3[1][shape] == pixel));
}

struct Mode7 { uint8_t parts, shapeBits, turnBits, swapBits, colourBits, alphaBits, ownLowBit, sharedLowBit, indexBits, secondBits; };
constexpr Mode7 kModes7[8] = {{3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0}, {2, 6, 0, 0, 7, 0, 1, 0, 2, 0},
                              {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2}, {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0}};

void block7(const uint8_t* block, uint8_t* out, size_t row) {
  if (!block[0]) {  // no mode
    for (int y = 0; y < 4; y++) memset(out + y * row, 0, 16);
    return;
  }
  Bits bits(block);
  const int number = __builtin_ctz(block[0]);
  bits.take(number + 1);
  const Mode7& m = kModes7[number];
  const uint32_t shape = bits.take(m.shapeBits), turn = bits.take(m.turnBits), swap = bits.take(m.swapBits);
  const int ends = m.parts * 2;
  uint32_t end[6][4];
  for (int c = 0; c < 3; c++) for (int e = 0; e < ends; e++) end[e][c] = bits.take(m.colourBits);
  for (int e = 0; e < ends; e++) end[e][3] = bits.take(m.alphaBits);
  int colourBits = m.colourBits, alphaBits = m.alphaBits;
  if (m.ownLowBit || m.sharedLowBit) {
    uint32_t low[6];
    if (m.ownLowBit) for (int e = 0; e < ends; e++) low[e] = bits.take(1);
    else for (int e = 0; e < ends; e += 2) low[e] = low[e + 1] = bits.take(1);
    for (int e = 0; e < ends; e++) for (uint32_t& v : end[e]) v = v << 1 | low[e];
    colourBits++;
    if (alphaBits) alphaBits++;
  }
  auto widen = [](uint32_t v, int have) { v <<= 8 - have; return v | v >> have; };
  for (int e = 0; e < ends; e++) {
    for (int c = 0; c < 3; c++) end[e][c] = widen(end[e][c], colourBits);
    end[e][3] = alphaBits ? widen(end[e][3], alphaBits) : 255;
  }
  uint8_t index[2][16];
  for (int i = 0; i < 16; i++) index[0][i] = uint8_t(bits.take(m.indexBits - isShort(m.parts, shape, i)));
  if (m.secondBits) for (int i = 0; i < 16; i++) index[1][i] = uint8_t(bits.take(m.secondBits - !i));
  const int forColour = swap, forAlpha = m.secondBits ? !swap : 0;
  const uint8_t* colourWeights = weights(forColour ? m.secondBits : m.indexBits);
  const uint8_t* alphaWeights = weights(forAlpha ? m.secondBits : m.indexBits);
  for (int i = 0; i < 16; i++) {
    const uint32_t* a = end[partOf(m.parts, shape, i) * 2], *b = a + 4;
    const uint32_t w = colourWeights[index[forColour][i]], wa = alphaWeights[index[forAlpha][i]];
    uint8_t* p = out + (i >> 2) * row + (i & 3) * 4;
    for (int c = 0; c < 3; c++) p[c] = uint8_t((a[c] * (64 - w) + b[c] * w + 32) >> 6);
    p[3] = uint8_t((a[3] * (64 - wa) + b[3] * wa + 32) >> 6);
    if (turn) std::swap(p[3], p[turn - 1]);
  }
}

// The ends of BC6 lie in the block in small pieces, in an order of its own for each of the 14 modes:
// colour, number of the end, bits. "9:0" begins with bit 0, "10:15" with bit 15.
struct Mode6 { uint8_t number, bits, delta[3]; bool two, differences; std::string_view order; };
constexpr Mode6 kModes6[] = {
    {0x00, 10, {5, 5, 5}, true, true, "g2.4 b2.4 b3.4 r0.9:0 g0.9:0 b0.9:0 r1.4:0 g3.4 g2.3:0 g1.4:0 b3.0 g3.3:0 b1.4:0 b3.1 b2.3:0 r2.4:0 b3.2 r3.4:0 b3.3"},
    {0x01, 7, {6, 6, 6}, true, true, "g2.5 g3.4 g3.5 r0.6:0 b3.0 b3.1 b2.4 g0.6:0 b2.5 b3.2 g2.4 b0.6:0 b3.3 b3.5 b3.4 r1.5:0 g2.3:0 g1.5:0 g3.3:0 b1.5:0 b2.3:0 r2.5:0 r3.5:0"},
    {0x02, 11, {5, 4, 4}, true, true, "r0.9:0 g0.9:0 b0.9:0 r1.4:0 r0.10 g2.3:0 g1.3:0 g0.10 b3.0 g3.3:0 b1.3:0 b0.10 b3.1 b2.3:0 r2.4:0 b3.2 r3.4:0 b3.3"},
    {0x06, 11, {4, 5, 4}, true, true, "r0.9:0 g0.9:0 b0.9:0 r1.3:0 r0.10 g3.4 g2.3:0 g1.4:0 g0.10 g3.3:0 b1.3:0 b0.10 b3.1 b2.3:0 r2.3:0 b3.0 b3.2 r3.3:0 g2.4 b3.3"},
    {0x0a, 11, {4, 4, 5}, true, true, "r0.9:0 g0.9:0 b0.9:0 r1.3:0 r0.10 b2.4 g2.3:0 g1.3:0 g0.10 b3.0 g3.3:0 b1.4:0 b0.10 b2.3:0 r2.3:0 b3.1 b3.2 r3.3:0 b3.4 b3.3"},
    {0x0e, 9, {5, 5, 5}, true, true, "r0.8:0 b2.4 g0.8:0 g2.4 b0.8:0 b3.4 r1.4:0 g3.4 g2.3:0 g1.4:0 b3.0 g3.3:0 b1.4:0 b3.1 b2.3:0 r2.4:0 b3.2 r3.4:0 b3.3"},
    {0x12, 8, {6, 5, 5}, true, true, "r0.7:0 g3.4 b2.4 g0.7:0 b3.2 g2.4 b0.7:0 b3.3 b3.4 r1.5:0 g2.3:0 g1.4:0 b3.0 g3.3:0 b1.4:0 b3.1 b2.3:0 r2.5:0 r3.5:0"},
    {0x16, 8, {5, 6, 5}, true, true, "r0.7:0 b3.0 b2.4 g0.7:0 g2.5 g2.4 b0.7:0 g3.5 b3.4 r1.4:0 g3.4 g2.3:0 g1.5:0 g3.3:0 b1.4:0 b3.1 b2.3:0 r2.4:0 b3.2 r3.4:0 b3.3"},
    {0x1a, 8, {5, 5, 6}, true, true, "r0.7:0 b3.1 b2.4 g0.7:0 b2.5 g2.4 b0.7:0 b3.5 b3.4 r1.4:0 g3.4 g2.3:0 g1.4:0 b3.0 g3.3:0 b1.5:0 b2.3:0 r2.4:0 b3.2 r3.4:0 b3.3"},
    {0x1e, 6, {6, 6, 6}, true, false, "r0.5:0 g3.4 b3.0 b3.1 b2.4 g0.5:0 g2.5 b2.5 b3.2 g2.4 b0.5:0 g3.5 b3.3 b3.5 b3.4 r1.5:0 g2.3:0 g1.5:0 g3.3:0 b1.5:0 b2.3:0 r2.5:0 r3.5:0"},
    {0x03, 10, {10, 10, 10}, false, false, "r0.9:0 g0.9:0 b0.9:0 r1.9:0 g1.9:0 b1.9:0"},
    {0x07, 11, {9, 9, 9}, false, true, "r0.9:0 g0.9:0 b0.9:0 r1.8:0 r0.10 g1.8:0 g0.10 b1.8:0 b0.10"},
    {0x0b, 12, {8, 8, 8}, false, true, "r0.9:0 g0.9:0 b0.9:0 r1.7:0 r0.10:11 g1.7:0 g0.10:11 b1.7:0 b0.10:11"},
    {0x0f, 16, {4, 4, 4}, false, true, "r0.9:0 g0.9:0 b0.9:0 r1.3:0 r0.10:15 g1.3:0 g0.10:15 b1.3:0 b0.10:15"}};

struct Place { uint8_t end, colour, bit; };
struct Order { uint8_t count = 0; Place places[75] = {}; };
constexpr Order orderOf(std::string_view text) {
  Order o;
  size_t i = 0;
  auto number = [&] {
    int n = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') n = n * 10 + (text[i++] - '0');
    return n;
  };
  while (i < text.size()) {
    const uint8_t colour = text[i] == 'r' ? 0 : text[i] == 'g' ? 1 : 2, end = uint8_t(text[i + 1] - '0');
    i += 3;
    int last = number(), first = last;
    if (i < text.size() && text[i] == ':') i++, first = number();
    for (int b = first;; b += last > first ? 1 : -1) {
      o.places[o.count++] = {end, colour, uint8_t(b)};
      if (b == last) break;
    }
    i++;
  }
  return o;
}
constexpr auto kOrders = [] {
  std::array<Order, std::size(kModes6)> all;
  for (size_t i = 0; i < all.size(); i++) all[i] = orderOf(kModes6[i].order);
  return all;
}();
static_assert([] {  // up to the shape 77 bits with two parts, up to the indices 65 with one
  for (size_t i = 0; i < kOrders.size(); i++) if (kOrders[i].count + (kModes6[i].number < 2 ? 2 : 5) != (kModes6[i].two ? 77 : 65)) return false;
  return true;
}());

int extend(int v, int bits) { return int(uint32_t(v) << (32 - bits)) >> (32 - bits); }

void block6(const uint8_t* block, bool isSigned, uint8_t* out, size_t row) {
  constexpr uint16_t kOne = 0x3c00;
  Bits bits(block);
  uint32_t number = bits.take(2);
  if (number > 1) number |= bits.take(3) << 2;
  const Mode6* m = nullptr;
  for (auto& mode : kModes6) if (mode.number == number) m = &mode;
  if (!m) {  // a reserved mode
    const uint16_t black[4] = {0, 0, 0, kOne};
    for (int i = 0; i < 16; i++) memcpy(out + (i >> 2) * row + (i & 3) * 8, black, 8);
    return;
  }
  int end[4][3] = {};
  const Order& order = kOrders[size_t(m - kModes6)];
  for (int i = 0; i < order.count; i++) end[order.places[i].end][order.places[i].colour] |= int(bits.take(1) << order.places[i].bit);
  const int parts = m->two ? 2 : 1;
  const uint32_t shape = m->two ? bits.take(5) : 0;
  for (int c = 0; c < 3; c++) {
    if (isSigned) end[0][c] = extend(end[0][c], m->bits);
    for (int e = 1; e < parts * 2; e++) {
      if (m->differences) end[e][c] = (extend(end[e][c], m->delta[c]) + end[0][c]) & ((1 << m->bits) - 1);
      if (isSigned) end[e][c] = extend(end[e][c], m->bits);
    }
    for (int e = 0; e < parts * 2; e++) {
      int& v = end[e][c];
      if (!isSigned) {
        if (m->bits < 15 && v) v = v == (1 << m->bits) - 1 ? 0xffff : ((v << 16) + 0x8000) >> m->bits;
      } else if (m->bits < 16 && v) {
        const int size = std::abs(v), wide = size >= (1 << (m->bits - 1)) - 1 ? 0x7fff : ((size << 15) + 0x4000) >> (m->bits - 1);
        v = v < 0 ? -wide : wide;
      }
    }
  }
  const int indexBits = m->two ? 3 : 4;
  for (int i = 0; i < 16; i++) {
    const int* a = end[partOf(parts, shape, i) * 2], *b = a + 3;
    const int w = weights(indexBits)[bits.take(indexBits - isShort(parts, shape, i))];
    uint16_t pixel[4] = {0, 0, 0, kOne};
    for (int c = 0; c < 3; c++) {
      const int v = (a[c] * (64 - w) + b[c] * w + 32) >> 6;
      pixel[c] = uint16_t(!isSigned ? v * 31 >> 6 : v < 0 ? (-v * 31 >> 5) | 0x8000 : v * 31 >> 5);
    }
    memcpy(out + (i >> 2) * row + (i & 3) * 8, pixel, 8);
  }
}

void unpackBlock(Kind kind, const uint8_t* block, uint8_t* out, size_t row) {
  switch (kind) {
    case Kind::Bc1Opaque: return colours(block, true, 0xff000000, out, row);
    case Kind::Bc1: return colours(block, true, 0, out, row);
    case Kind::Bc2: {
      colours(block + 8, false, 0, out, row);
      uint64_t alpha = load<uint64_t>(block);
      for (int i = 0; i < 16; i++, alpha >>= 4) out[(i >> 2) * row + (i & 3) * 4 + 3] = uint8_t((alpha & 15) * 17);
      return;
    }
    case Kind::Bc3:
      colours(block + 8, false, 0, out, row);
      return channel<uint8_t>(block, out + 3, row, 4);
    case Kind::Bc4: return channel<uint8_t>(block, out, row, 1);
    case Kind::Bc4Signed: return channel<int8_t>(block, out, row, 1);
    case Kind::Bc5: return channel<uint8_t>(block, out, row, 2), channel<uint8_t>(block + 8, out + 1, row, 2);
    case Kind::Bc5Signed: return channel<int8_t>(block, out, row, 2), channel<int8_t>(block + 8, out + 1, row, 2);
    case Kind::Bc6: return block6(block, false, out, row);
    case Kind::Bc6Signed: return block6(block, true, out, row);
    case Kind::Bc7: return block7(block, out, row);
    case Kind::None: return;
  }
}

}  // namespace

void unpack(Kind kind, const uint8_t* blocks, size_t step, uint32_t width, uint32_t height, uint8_t* pixels) {
  const size_t size = pixelSize(kind), row = width * size, length = blockSize(kind);
  for (uint32_t y = 0; y < height; y += 4, blocks += step) {
    // The memory that programs write textures to may be slow to read in small pieces.
    uint8_t near[64 * 16];
    for (uint32_t x = 0; x < width; x += 4) {
      const uint32_t n = x / 4, at = n % 64;
      if (!at) memcpy(near, blocks + n * length, std::min<size_t>(64, (width + 3) / 4 - n) * length);
      uint8_t* out = pixels + y * row + x * size;
      if (x + 4 <= width && y + 4 <= height) {
        unpackBlock(kind, near + at * length, out, row);
      } else {  // the block hangs over the edge
        uint8_t whole[4 * 32];
        unpackBlock(kind, near + at * length, whole, 32);
        for (uint32_t line = 0; line < std::min(4u, height - y); line++) memcpy(out + line * row, whole + line * 32, std::min(4u, width - x) * size);
      }
    }
  }
}

}  // namespace monarch_blocks
