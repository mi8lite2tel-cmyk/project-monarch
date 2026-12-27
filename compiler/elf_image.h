#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace monarch {

struct Range {
  uint64_t start = 0, end = 0;
  bool contains(uint64_t a) const { return a >= start && a < end; }
};

struct Relocation { uint64_t offset, addend; };
struct Import { uint64_t offset; std::string name; uint64_t addend; };

// A linked x86-64 ELF file, laid out as it would be in memory.
class ElfImage {
 public:
  explicit ElfImage(const std::string& path);

  const std::vector<uint8_t>& bytes() const { return image_; }
  bool isCode(uint64_t a) const { return inAny(code_, a); }
  bool isReadOnly(uint64_t a) const { return inAny(readonly_, a); }
  // Start and end of the unwind entry that covers `a`; null when there is none.
  const Range* unwindRange(uint64_t a) const;
  const std::map<uint64_t, Range>& unwindRanges() const { return fde_; }
  Range codeRange(uint64_t a) const;

  uint64_t base() const { return base_; }
  std::vector<Relocation> relocations;
  std::vector<Import> imports;
  size_t skippedRelocations = 0;            // thread-local and ifunc entries, not handled yet
  std::map<std::string, uint64_t> symbols;  // defined functions

  template <class T> bool read(uint64_t a, T& out) const {
    if (a < base_ || a - base_ > image_.size() || image_.size() - (a - base_) < sizeof(T)) return false;
    __builtin_memcpy(&out, image_.data() + (a - base_), sizeof(T));
    return true;
  }

 private:
  static bool inAny(const std::vector<Range>& v, uint64_t a) {
    for (auto& r : v) if (r.contains(a)) return true;
    return false;
  }
  void parseUnwind(uint64_t addr, uint64_t size);
  std::vector<uint8_t> image_;
  uint64_t base_ = 0;
  std::vector<Range> code_, readonly_;
  std::map<uint64_t, Range> fde_;
};

}  // namespace monarch
