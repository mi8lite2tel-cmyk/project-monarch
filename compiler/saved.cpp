#include "saved.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace monarch {
namespace {

// Both have the same functions, so that one list of fields serves both directions. Numbers
// take seven bits per byte: most of them are small.
struct Writer {
  static constexpr bool kReads = false;
  std::string bytes;
  uint64_t number(uint64_t v) {
    for (uint64_t rest = v;; rest >>= 7) {
      bytes.push_back(char(rest > 127 ? rest | 128 : rest));
      if (rest <= 127) return v;
    }
  }
};

struct Reader {
  static constexpr bool kReads = true;
  std::string bytes;
  size_t at = 0;
  uint64_t number(uint64_t = 0) {
    uint64_t v = 0;
    for (unsigned shift = 0;; shift += 7) {
      if (at == bytes.size() || shift > 63) throw std::runtime_error("damaged file of contracts");
      const auto b = uint8_t(bytes[at++]);
      v |= uint64_t(b & 127) << shift;
      if (b < 128) return v;
    }
  }
};

template <class IO, class T> void field(IO& io, T& v) { v = T(io.number(uint64_t(v))); }
template <class IO> void field(IO& io, std::string& s) {
  s.resize(io.number(s.size()));
  for (char& c : s) c = char(io.number(uint8_t(c)));
}

// Addresses are saved as the distance from the one before.
template <class IO, class V, class F> void entries(IO& io, std::map<uint64_t, V>& all, F&& fields) {
  uint64_t n = io.number(all.size()), last = 0;
  if constexpr (IO::kReads) while (n--) fields(all[last += io.number()]);
  else for (auto& [a, v] : all) { io.number(a - last); last = a; fields(v); }
}
template <class IO> void field(IO& io, std::set<uint64_t>& all) {
  uint64_t n = io.number(all.size()), last = 0;
  if constexpr (IO::kReads) while (n--) all.insert(all.end(), last += io.number());
  else for (uint64_t a : all) { io.number(a - last); last = a; }
}

template <class IO> void fields(IO& io, Contract& k) {
  for (bool* b : {&k.proven, &k.usesReturnAddress, &k.addressTaken, &k.called, &k.offered}) field(io, *b);
  for (RegSet* r : {&k.in, &k.out, &k.writes}) field(io, *r);
  field(io, k.importSlot);
  field(io, k.elided);
}

template <class IO> void fields(IO& io, Contracts& c) {
  entries(io, c.functions, [&](Contract& k) { fields(io, k); });
  entries(io, c.slots, [&](Contract& k) { fields(io, k); });
  entries(io, c.joined, [&](std::set<uint64_t>& parts) { field(io, parts); });
  entries(io, c.specials.setjmp, [&](SaveMask& m) { field(io, m); });
  entries(io, c.specials.replaced, [&](std::string& routine) { field(io, routine); });
  field(io, c.returnAddressMatters);
}

}  // namespace

void saveContracts(const Contracts& contracts, const std::string& path) {
  Writer w;
  fields(w, const_cast<Contracts&>(contracts));  // a Writer changes nothing
  {
    std::ofstream out(path + ".new", std::ios::binary);
    if (!(out << w.bytes).flush()) throw std::runtime_error("cannot write " + path);
  }
  std::filesystem::rename(path + ".new", path);
}

Contracts loadContracts(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path);
  Reader r{{std::istreambuf_iterator<char>(in), {}}};
  Contracts c;
  fields(r, c);
  if (r.at != r.bytes.size()) throw std::runtime_error("damaged file of contracts");
  return c;
}

}  // namespace monarch
