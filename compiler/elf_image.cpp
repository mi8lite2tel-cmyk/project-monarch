#include "elf_image.h"

#include <elf.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "../runtime/file_hash.h"

#ifndef SHT_RELR
#define SHT_RELR 19
#endif

namespace monarch {
namespace {

// Bounds-checked view of the file: input files are not trusted.
struct File {
  std::vector<uint8_t> d;
  template <class T> T at(uint64_t off) const {
    if (off > d.size() || d.size() - off < sizeof(T)) throw std::runtime_error("ELF: truncated file");
    T v;
    __builtin_memcpy(&v, d.data() + off, sizeof(T));
    return v;
  }
  std::string str(uint64_t off) const {
    std::string s;
    while (off < d.size() && d[off]) s += char(d[off++]);
    return s;
  }
};

}  // namespace

ElfImage::ElfImage(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path);
  File f{{std::istreambuf_iterator<char>(in), {}}};
  hash_ = monarch_file_hash(f.d.data(), f.d.size());
  auto eh = f.at<Elf64_Ehdr>(0);
  if (__builtin_memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_machine != EM_X86_64)
    throw std::runtime_error("not an x86-64 ELF file");
  if (eh.e_type != ET_DYN && eh.e_type != ET_EXEC) throw std::runtime_error("link the object file first");

  std::vector<Elf64_Phdr> load;
  Range relro;
  uint64_t lo = UINT64_MAX, hi = 0;
  for (int i = 0; i < eh.e_phnum; i++) {
    auto p = f.at<Elf64_Phdr>(eh.e_phoff + uint64_t(i) * eh.e_phentsize);
    if (p.p_type == PT_GNU_RELRO) relro = {p.p_vaddr, p.p_vaddr + p.p_memsz};
    if (p.p_type != PT_LOAD) continue;
    if (p.p_vaddr + p.p_memsz < p.p_vaddr) throw std::runtime_error("ELF: bad segment");
    load.push_back(p);
    lo = std::min<uint64_t>(lo, p.p_vaddr & ~uint64_t(4095));
    hi = std::max<uint64_t>(hi, p.p_vaddr + p.p_memsz);
  }
  if (load.empty() || hi - lo > (uint64_t(1) << 31)) throw std::runtime_error("ELF: unsupported segment layout");
  base_ = lo;
  image_.resize(hi - lo);
  for (auto& p : load) {
    if (p.p_offset > f.d.size() || p.p_filesz > f.d.size() - p.p_offset || p.p_filesz > p.p_memsz)
      throw std::runtime_error("ELF: truncated segment");
    std::copy_n(f.d.begin() + p.p_offset, p.p_filesz, image_.begin() + (p.p_vaddr - lo));
    if (!(p.p_flags & PF_W) && !(p.p_flags & PF_X)) readonly_.push_back({p.p_vaddr, p.p_vaddr + p.p_memsz});
  }

  if (eh.e_entry) exported.push_back(eh.e_entry);

  std::vector<Elf64_Shdr> sh;
  for (int i = 0; i < eh.e_shnum; i++) sh.push_back(f.at<Elf64_Shdr>(eh.e_shoff + uint64_t(i) * eh.e_shentsize));
  auto section = [&](uint32_t i) -> const Elf64_Shdr& {
    if (i >= sh.size()) throw std::runtime_error("ELF: bad section link");
    return sh[i];
  };
  for (auto& s : sh)
    if (s.sh_flags & SHF_EXECINSTR) {
      // Everything that reads code relies on these ranges, so they must lie inside the image.
      if (s.sh_addr < lo || s.sh_addr > hi || s.sh_size > hi - s.sh_addr) throw std::runtime_error("ELF: code section outside the segments");
      code_.push_back({s.sh_addr, s.sh_addr + s.sh_size});
    }

  for (auto& s : sh) {
    if (s.sh_type == SHT_SYMTAB || s.sh_type == SHT_DYNSYM) {
      auto& strs = section(s.sh_link);
      for (uint64_t o = 0; o + sizeof(Elf64_Sym) <= s.sh_size; o += sizeof(Elf64_Sym)) {
        auto y = f.at<Elf64_Sym>(s.sh_offset + o);
        int kind = ELF64_ST_TYPE(y.st_info);
        if ((kind == STT_FUNC || kind == STT_GNU_IFUNC) && y.st_shndx != SHN_UNDEF && isCode(y.st_value)) {
          symbols[f.str(strs.sh_offset + y.st_name)] = y.st_value;
          if (kind == STT_GNU_IFUNC) resolvers.insert(y.st_value);
          if (s.sh_type == SHT_DYNSYM) exported.push_back(y.st_value);
        }
      }
    } else if (s.sh_type == SHT_DYNAMIC) {
      for (uint64_t o = 0; o + sizeof(Elf64_Dyn) <= s.sh_size; o += sizeof(Elf64_Dyn)) {
        auto d = f.at<Elf64_Dyn>(s.sh_offset + o);
        if ((d.d_tag == DT_INIT || d.d_tag == DT_FINI) && isCode(d.d_un.d_ptr)) exported.push_back(d.d_un.d_ptr);
      }
    } else if (s.sh_type == SHT_RELR) {
      // Packed pointers: an address, then bit masks for the 63 words after it.
      auto add = [&](uint64_t at) {
        uint64_t to;
        if (!read(at, to)) throw std::runtime_error("ELF: relocation out of range");
        relocations.push_back({at, to});
      };
      uint64_t next = 0;
      for (uint64_t o = 0; o + 8 <= s.sh_size; o += 8) {
        auto word = f.at<uint64_t>(s.sh_offset + o);
        if (!(word & 1)) { add(word); next = word + 8; continue; }
        for (int bit = 1; bit < 64; bit++) if (word >> bit & 1) add(next + 8 * uint64_t(bit - 1));
        next += 63 * 8;
      }
    } else if (s.sh_type == SHT_RELA && (s.sh_flags & SHF_ALLOC)) {
      auto& syms = section(s.sh_link);
      auto& strs = section(syms.sh_link);
      for (uint64_t o = 0; o + sizeof(Elf64_Rela) <= s.sh_size; o += sizeof(Elf64_Rela)) {
        auto r = f.at<Elf64_Rela>(s.sh_offset + o);
        if (r.r_offset < lo || r.r_offset - lo + 8 > image_.size()) throw std::runtime_error("ELF: relocation out of range");
        uint32_t type = ELF64_R_TYPE(r.r_info);
        if (type == R_X86_64_RELATIVE) {
          relocations.push_back({r.r_offset, uint64_t(r.r_addend)});
          continue;
        }
        if (type == R_X86_64_IRELATIVE && isCode(uint64_t(r.r_addend))) exported.push_back(uint64_t(r.r_addend));  // the loader calls it
        if (type == R_X86_64_DTPMOD64 || type == R_X86_64_DTPOFF64 || type == R_X86_64_TPOFF64 || type == R_X86_64_TLSDESC || type == R_X86_64_IRELATIVE || type == R_X86_64_COPY) {
          skippedRelocations++;
          continue;
        }
        if (type != R_X86_64_JUMP_SLOT && type != R_X86_64_GLOB_DAT && type != R_X86_64_64)
          throw std::runtime_error("ELF: unsupported relocation type " + std::to_string(type));
        auto y = f.at<Elf64_Sym>(syms.sh_offset + ELF64_R_SYM(r.r_info) * sizeof(Elf64_Sym));
        uint64_t add = type == R_X86_64_64 ? uint64_t(r.r_addend) : 0;
        if (y.st_shndx != SHN_UNDEF) relocations.push_back({r.r_offset, y.st_value + add});
        else imports.push_back({r.r_offset, f.str(strs.sh_offset + y.st_name), add});
      }
    }
    if (s.sh_type != SHT_NOBITS && f.str(section(eh.e_shstrndx).sh_offset + s.sh_name) == ".eh_frame")
      parseUnwind(s.sh_addr, s.sh_size);
  }
  findReferences();
  for (auto& r : relocations) if (isCode(r.addend)) pointers_.push_back(r.addend);
  if (fixed()) for (uint64_t a = base_, v; read(a, v); a += 8) if (!isCode(a) && isCode(v)) pointers_.push_back(v);
  std::sort(pointers_.begin(), pointers_.end());
  for (auto& [n, a] : symbols) starts_.push_back(a);
  for (auto& [a, r] : fde_) starts_.push_back(a);
  std::sort(starts_.begin(), starts_.end());
}

// Reads the variable-length numbers and encoded pointers of unwind tables.
class ElfImage::Reader {
 public:
  Reader(const ElfImage& img, uint64_t at) : at(at), img(img) {}
  uint64_t at;
  bool ok = true;

  template <class T> T get() {
    T v{};
    if (!img.read(at, v)) ok = false;
    at += sizeof(T);
    return v;
  }
  uint64_t uleb() {
    uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      uint8_t c = get<uint8_t>();
      v |= uint64_t(c & 127) << shift;
      if (!(c & 128)) return v;
    }
    ok = false;
    return v;
  }
  // DW_EH_PE_*: low four bits are the format, the next three the base.
  uint64_t pointer(uint8_t encoding) {
    uint64_t from = at, v = 0;
    switch (encoding & 15) {
      case 0: case 4: case 12: v = get<uint64_t>(); break;
      case 1: v = uleb(); break;
      case 2: v = get<uint16_t>(); break;
      case 3: v = get<uint32_t>(); break;
      case 10: v = uint64_t(int64_t(get<int16_t>())); break;
      case 11: v = uint64_t(int64_t(get<int32_t>())); break;
      default: ok = false;
    }
    if (v && (encoding & 0x70) == 0x10) v += from;
    else if (encoding & 0x70) ok = false;
    return v;
  }

 private:
  const ElfImage& img;
};

// Reads function bounds and exception tables from .eh_frame. Only the pc-relative
// 4-byte encoding that GCC and Clang emit for x86-64 is accepted for the bounds.
void ElfImage::parseUnwind(uint64_t addr, uint64_t size) {
  uint64_t p = addr, end = addr + size;
  while (p + 4 <= end) {
    uint32_t len = 0, id = 0;
    if (!read(p, len) || len == 0 || len == 0xffffffff || !read(p + 4, id)) break;
    uint64_t next = p + 4 + len;
    if (next > end) break;
    if (id != 0) {
      // CIE: length, id, version, augmentation string, then ULEB/SLEB fields.
      Reader cie(*this, p + 4 - id + 9);
      std::string aug;
      for (uint8_t c; cie.ok && aug.size() < 8 && (c = cie.get<uint8_t>());) aug += char(c);
      uint8_t bounds = 0, tables = 0xff;
      Handlers h;
      if (!aug.empty() && aug[0] == 'z') {
        cie.uleb(); cie.uleb(); cie.uleb(); cie.uleb();
        for (char c : aug.substr(1)) {
          if (c == 'R') bounds = cie.get<uint8_t>();
          if (c == 'L') tables = cie.get<uint8_t>();
          if (c == 'P') { uint8_t e = cie.get<uint8_t>(); h.personality = cie.pointer(e); h.personalityInSlot = e & 0x80; }
        }
      }
      int32_t rel; uint32_t sz;
      if (cie.ok && bounds == 0x1b && read(p + 8, rel) && read(p + 12, sz) && sz) {
        uint64_t start = p + 8 + int64_t(rel);
        if (isCode(start)) {
          fde_[start] = {start, std::min(start + sz, codeRange(start).end)};
          Reader fde(*this, p + 16);
          if (tables != 0xff && fde.uleb()) h.table = fde.pointer(tables);
          uint8_t probe;
          if (h.table && h.personality && fde.ok && read(h.table, probe)) handlers_[start] = h;
        }
      }
    }
    p = next;
  }
}

std::vector<CallSite> ElfImage::callSites(const Range& fn, const Handlers& h) const {
  Reader r(*this, h.table);
  uint8_t e = r.get<uint8_t>();
  uint64_t pads = e == 0xff ? fn.start : r.pointer(e);
  if (r.get<uint8_t>() != 0xff) r.uleb();  // the type table is only read at run time
  e = r.get<uint8_t>();
  uint64_t length = r.uleb(), end = r.at + length;
  std::vector<CallSite> out;
  while (r.ok && r.at < end) {
    uint64_t start = r.pointer(e), size = r.pointer(e), pad = r.pointer(e);
    r.uleb();  // action
    if (r.ok) out.push_back({{fn.start + start, fn.start + start + size}, pad ? pads + pad : 0});
  }
  if (!r.ok) throw std::runtime_error("ELF: damaged exception table");
  return out;
}

// Matches the bytes at every offset: a false match needs a random displacement
// that hits exactly the address somebody asks about. Jump tables may lie between
// the functions, so code counts too.
void ElfImage::findReferences() {
  for (auto& r : code_)
    for (uint64_t a = r.start; a + 7 <= r.end; a++) {
      const uint8_t* p = image_.data() + (a - base_);
      if ((p[0] != 0x48 && p[0] != 0x4c) || p[1] != 0x8d || (p[2] & 0xc7) != 0x05) continue;
      int32_t d;
      __builtin_memcpy(&d, p + 3, 4);
      if (uint64_t t = a + 7 + int64_t(d); isReadOnly(t) || isCode(t)) references_.push_back(t);
    }
  std::sort(references_.begin(), references_.end());
}

const Range* ElfImage::unwindRange(uint64_t a) const {
  auto it = fde_.upper_bound(a);
  if (it == fde_.begin()) return nullptr;
  --it;
  return it->second.contains(a) ? &it->second : nullptr;
}

std::vector<uint64_t> ElfImage::labels(const Range& r) const {
  std::vector<uint64_t> out;
  constexpr uint32_t kEndbr64 = 0xfa1e0ff3;
  uint32_t v;
  for (uint64_t a = r.start + 1; a < r.end && read(a, v); a++) if (v == kEndbr64) out.push_back(a);
  for (auto it = std::upper_bound(pointers_.begin(), pointers_.end(), r.start); it != pointers_.end() && *it < r.end; ++it) out.push_back(*it);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

Range ElfImage::functionRange(uint64_t entry) const {
  if (auto* r = unwindRange(entry)) return *r;
  auto next = std::upper_bound(starts_.begin(), starts_.end(), entry);
  uint64_t end = codeRange(entry).end;
  return {entry, next == starts_.end() ? end : std::min(end, *next)};
}

Range ElfImage::codeRange(uint64_t a) const {
  for (auto& r : code_) if (r.contains(a)) return r;
  return {};
}

}  // namespace monarch
