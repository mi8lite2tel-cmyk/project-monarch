#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace monarch {

struct Range {
  uint64_t start = 0, end = 0;
  bool contains(uint64_t a) const { return a >= start && a < end; }
};

// Where the exceptions of a function are handled (.gcc_except_table).
struct Handlers {
  uint64_t table = 0;
  uint64_t personality = 0;        // address of the routine, or of the slot that holds it
  bool personalityInSlot = false;
};
struct CallSite { Range calls; uint64_t pad; };  // pad 0: the exception passes through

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
  // Exception handling of the function part with this unwind entry; null when it has none.
  const Handlers* handlers(uint64_t start) const { auto it = handlers_.find(start); return it == handlers_.end() ? nullptr : &it->second; }
  std::vector<CallSite> callSites(const Range& function, const Handlers&) const;
  Range codeRange(uint64_t a) const;
  // Extent of the function that starts at `entry`. Assembly and ISPC code has no
  // unwind entry: such a function lasts until the next known one.
  Range functionRange(uint64_t entry) const;
  // Addresses inside `r` that a jump through a register may go to: places marked
  // for indirect jumps (endbr64) and places that a pointer in data refers to.
  std::vector<uint64_t> labels(const Range& r) const;
  // True when some instruction takes this address with `lea reg, [rip + x]`.
  bool isReferenced(uint64_t a) const { return std::binary_search(references_.begin(), references_.end(), a); }

  uint64_t fileHash() const { return hash_; }
  uint64_t base() const { return base_; }
  bool fixed() const { return base_ != 0; }  // a non-PIE program: addresses are constants
  std::vector<Relocation> relocations;
  std::vector<Import> imports;
  std::vector<uint64_t> exported;           // entry point and dynamic symbols, callable from outside
  size_t skippedRelocations = 0;            // thread-local, ifunc and copy entries: only the system loader applies them
  std::map<std::string, uint64_t> symbols;  // defined functions
  std::set<uint64_t> resolvers;             // those that return the address of the function to call (ifunc)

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
  class Reader;
  void findReferences();
  std::vector<uint8_t> image_;
  uint64_t base_ = 0, hash_ = 0;
  std::vector<Range> code_, readonly_;
  std::map<uint64_t, Range> fde_;
  std::map<uint64_t, Handlers> handlers_;  // by start of the unwind entry
  std::vector<uint64_t> references_;  // sorted
  std::vector<uint64_t> pointers_;    // sorted, code addresses found in data
  std::vector<uint64_t> starts_;      // sorted, from symbols and unwind entries
};

}  // namespace monarch
