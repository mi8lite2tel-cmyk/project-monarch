#include "elf_image.h"

#include <elf.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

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
    lo = std::min(lo, p.p_vaddr & ~uint64_t(4095));
    hi = std::max(hi, p.p_vaddr + p.p_memsz);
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
        if (ELF64_ST_TYPE(y.st_info) == STT_FUNC && y.st_shndx != SHN_UNDEF && isCode(y.st_value))
{
          symbols[f.str(strs.sh_offset + y.st_name)] = y.st_value;
          if (s.sh_type == SHT_DYNSYM) exported.push_back(y.st_value);
        }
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
        if (type == R_X86_64_DTPMOD64 || type == R_X86_64_DTPOFF64 || type == R_X86_64_TPOFF64 || type == R_X86_64_IRELATIVE || type == R_X86_64_COPY) {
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
  for (auto& [n, a] : symbols) starts_.push_back(a);
  for (auto& [a, r] : fde_) starts_.push_back(a);
  std::sort(starts_.begin(), starts_.end());
}

// Reads function bounds from .eh_frame. Only the pc-relative 4-byte encoding
// that GCC and Clang emit for x86-64 is accepted; other records are skipped.
void ElfImage::parseUnwind(uint64_t addr, uint64_t size) {
  uint64_t p = addr, end = addr + size;
  while (p + 4 <= end) {
    uint32_t len = 0, id = 0;
    if (!read(p, len) || len == 0 || len == 0xffffffff || !read(p + 4, id)) break;
    uint64_t next = p + 4 + len;
    if (next > end) break;
    if (id != 0) {
      uint64_t cie = p + 4 - id;
      // CIE: length, id, version, augmentation string, then ULEB/SLEB fields.
      uint64_t q = cie + 9;
      std::string aug;
      for (uint8_t c; read(q++, c) && c;) aug += char(c);
      auto uleb = [&] { uint64_t v = 0; int sh = 0; uint8_t c; do { if (!read(q++, c)) return v; v |= uint64_t(c & 127) << sh; sh += 7; } while (c & 128 && sh < 63); return v; };
      uint8_t enc = 0;
      if (!aug.empty() && aug[0] == 'z') {
        uleb(); uleb(); uleb(); uleb();
        for (char c : aug.substr(1)) {
          uint8_t e = 0;
          if (c == 'R') { read(q, enc); break; }
          if (c == 'P') { read(q++, e); q += (e & 7) == 3 ? 4 : 8; }
          if (c == 'L') q++;
        }
      }
      int32_t rel; uint32_t sz;
      if (enc == 0x1b && read(p + 8, rel) && read(p + 12, sz) && sz) {
        uint64_t start = p + 8 + int64_t(rel);
        if (isCode(start)) fde_[start] = {start, std::min(start + sz, codeRange(start).end)};
      }
    }
    p = next;
  }
}

// Matches the bytes at every offset: a false match needs a random displacement
// that hits read-only data exactly at an address somebody asks about.
void ElfImage::findReferences() {
  for (auto& r : code_)
    for (uint64_t a = r.start; a + 7 <= r.end; a++) {
      const uint8_t* p = image_.data() + (a - base_);
      if ((p[0] != 0x48 && p[0] != 0x4c) || p[1] != 0x8d || (p[2] & 0xc7) != 0x05) continue;
      int32_t d;
      __builtin_memcpy(&d, p + 3, 4);
      if (uint64_t t = a + 7 + int64_t(d); isReadOnly(t)) references_.push_back(t);
    }
  std::sort(references_.begin(), references_.end());
}

const Range* ElfImage::unwindRange(uint64_t a) const {
  auto it = fde_.upper_bound(a);
  if (it == fde_.begin()) return nullptr;
  --it;
  return it->second.contains(a) ? &it->second : nullptr;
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
