// Starts a whole x86-64 Linux program the way the kernel does: maps it and its
// system loader, builds the first stack and jumps to the loader. The loader is
// the original one from glibc, recompiled. It finds the libraries, applies the
// relocations and runs the constructors exactly like on a PC.
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include "internal.h"
#include "low.h"

namespace monarch_runtime {

Program g_program;

// x86 libraries that lead to a native one, wherever the program looks for them.
static const std::map<std::string, std::string, std::less<>>& bridgeLibraries() {
  static const auto found = [] {
    std::map<std::string, std::string, std::less<>> m;
    std::error_code none;
    for (auto& e : std::filesystem::directory_iterator(moduleDirectory() + "/bridge", none)) m[e.path().filename()] = e.path();
    return m;
  }();
  return found;
}

const char* pathInRoot(const char* path) {
  static const char* const root = getenv("MONARCH_ROOT");
  if (!path || *path != '/') return nullptr;
  const std::map<std::string, std::string, std::less<>>& bridges = bridgeLibraries();
  if (auto b = bridges.find(std::string_view(strrchr(path, '/') + 1)); b != bridges.end()) return b->second.c_str();
  if (const char* shared = pathInSteam(path)) return shared;
  if (!root) return nullptr;
  static thread_local char full[PATH_MAX];
  if (size_t(snprintf(full, sizeof full, "%s%s", root, path)) >= sizeof full) return nullptr;
  return hostCall(SYS_faccessat, uint64_t(AT_FDCWD), reinterpret_cast<uint64_t>(full), F_OK) ? nullptr : full;
}

namespace {

constexpr uint64_t kPage = 4096;
uint64_t down(uint64_t a) { return a & ~(kPage - 1); }
uint64_t up(uint64_t a) { return down(a + kPage - 1); }

struct Image {
  Elf64_Ehdr header;
  std::vector<Elf64_Phdr> parts;
  uint64_t bias = 0;  // what to add to addresses in the file
  std::string loader;
};

[[noreturn]] void refuse(const std::string& path, const char* why) { throw std::runtime_error(path + ": " + why); }

void* mapAt(uint64_t at, uint64_t size, int prot, int flags, int fd, uint64_t offset) {
  void* p = mmap(reinterpret_cast<void*>(at), size, prot, MAP_PRIVATE | flags, fd, off_t(offset));
  if (p == MAP_FAILED) throw std::runtime_error("cannot map the program: " + std::string(strerror(errno)));
  return p;
}

std::vector<std::pair<uint64_t, uint64_t>> g_kept;  // begin and end

struct Mapping { uint64_t begin, end; std::string line; };
std::vector<Mapping> lowMappings() {
  std::vector<Mapping> all;
  std::ifstream maps("/proc/self/maps");
  for (std::string line; std::getline(maps, line);) {
    uint64_t begin, end;
    if (sscanf(line.c_str(), "%" SCNx64 "-%" SCNx64, &begin, &end) == 2 && begin < kHighest && end > kLowest) all.push_back({begin, end, line});
  }
  return all;
}

Image mapFile(const std::string& path) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) refuse(path, strerror(errno));
  Image i{};
  if (pread(fd, &i.header, sizeof i.header, 0) != sizeof i.header || memcmp(i.header.e_ident, ELFMAG, SELFMAG) || i.header.e_machine != EM_X86_64) refuse(path, "not an x86-64 program");
  i.parts.resize(i.header.e_phnum);
  size_t bytes = i.parts.size() * sizeof(Elf64_Phdr);
  if (i.header.e_phentsize != sizeof(Elf64_Phdr) || pread(fd, i.parts.data(), bytes, off_t(i.header.e_phoff)) != ssize_t(bytes)) refuse(path, "damaged file");
  MonarchModule* m = moduleForFile(fd, path.c_str());
  if (!m) refuse(path, "this file has not been recompiled");
  if (m->image_base) {
    for (auto [begin, end] : std::exchange(g_kept, {})) munmap(reinterpret_cast<void*>(begin), end - begin);
    for (auto& l : lowMappings()) if (l.begin < m->image_base + m->image_size && l.end > m->image_base) refuse(path, ("its addresses are taken: " + l.line).c_str());
    mapAt(m->image_base, m->image_size, PROT_NONE, MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  }
  m->base = m->image_base ? m->image_base : reinterpret_cast<uint64_t>(m->image);
  i.bias = m->base - m->image_base;
  for (auto& p : i.parts) {
    if (p.p_type == PT_INTERP) {
      i.loader.resize(p.p_filesz);
      if (pread(fd, i.loader.data(), p.p_filesz, off_t(p.p_offset)) != ssize_t(p.p_filesz)) refuse(path, "damaged file");
      i.loader.resize(strlen(i.loader.c_str()));
    }
    if (p.p_type != PT_LOAD) continue;
    int prot = (p.p_flags & PF_R ? PROT_READ : 0) | (p.p_flags & PF_W ? PROT_WRITE : 0);
    uint64_t start = p.p_vaddr + i.bias, fileEnd = start + p.p_filesz, end = start + p.p_memsz;
    if (p.p_vaddr < m->image_base || p.p_vaddr + p.p_memsz - m->image_base > m->image_size) refuse(path, "segment outside the image");
    if (p.p_filesz) mapAt(down(start), up(fileEnd) - down(start), prot, MAP_FIXED, fd, down(p.p_offset));
    if (end > fileEnd) {
      // Up to the end of the page, like the kernel: the loader allocates memory there.
      if (prot & PROT_WRITE && p.p_filesz) memset(reinterpret_cast<void*>(fileEnd), 0, up(fileEnd) - fileEnd);
      uint64_t rest = p.p_filesz ? up(fileEnd) : down(start);
      if (up(end) > rest) mapAt(rest, up(end) - rest, prot, MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    }
  }
  close(fd);
  addModule(m);
  return i;
}

// Grows down from the top like the stack that execve() leaves behind.
class StackBuilder {
 public:
  explicit StackBuilder(uint64_t top) : at(top) {}
  uint64_t bytes(const void* p, size_t n) {
    at -= n;
    memcpy(reinterpret_cast<void*>(at), p, n);
    return at;
  }
  uint64_t text(const std::string& s) { return bytes(s.c_str(), s.size() + 1); }
  uint64_t at;
};

}  // namespace

void keepLowAddresses() {
  if (getenv(kLowIsKept)) return void(g_kept = {{kLowest, kHighest}});
  uint64_t free = kLowest;
  auto keep = [&](uint64_t end) {
    if (end > free && mmap(reinterpret_cast<void*>(free), end - free, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) == reinterpret_cast<void*>(free)) g_kept.push_back({free, end});
  };
  for (auto& l : lowMappings()) {
    fprintf(stderr, "monarch: a low address is taken: %s\n", l.line.c_str());
    keep(l.begin);
    free = std::max(free, l.end);
  }
  keep(kHighest);
}

void checkAddresses(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  Elf64_Ehdr h{};
  if (!f.read(reinterpret_cast<char*>(&h), sizeof h) || h.e_type != ET_EXEC || h.e_phentsize != sizeof(Elf64_Phdr)) return;
  std::vector<Elf64_Phdr> parts(h.e_phnum);
  f.seekg(off_t(h.e_phoff)).read(reinterpret_cast<char*>(parts.data()), std::streamsize(parts.size() * sizeof parts[0]));
  const auto taken = lowMappings();
  for (auto& p : parts) if (p.p_type == PT_LOAD) for (auto& l : taken) {
    if (l.begin >= p.p_vaddr + p.p_memsz || l.end <= p.p_vaddr) continue;
    if (std::none_of(g_kept.begin(), g_kept.end(), [&](auto& k) { return k.first <= l.begin && l.end <= k.second; })) refuse(path, ("its addresses are taken: " + l.line).c_str());
  }
}

void loadProgram(const std::string& path, int argc, char** argv, char** envp) {
  char full[PATH_MAX];
  if (!realpath(path.c_str(), full)) refuse(path, strerror(errno));
  g_program.path = full;
  Image program = mapFile(full);
  uint64_t entry = program.header.e_entry + program.bias, loaderBase = 0;
  g_program.entry = entry;
  if (!program.loader.empty()) {
    const char* moved = pathInRoot(program.loader.c_str());
    Image loader = mapFile(moved ? moved : program.loader);
    loaderBase = loader.bias;
    g_program.entry = loader.header.e_entry + loader.bias;
  }

  constexpr uint64_t kStack = 8 << 20;
  auto* memory = static_cast<uint8_t*>(mapAt(0, kStack, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  mprotect(memory, kPage, PROT_NONE);
  StackBuilder b(reinterpret_cast<uint64_t>(memory) + kStack - 16);
  uint8_t random[16];
  if (getrandom(random, sizeof random, 0) != sizeof random) throw std::runtime_error("no random numbers");
  uint64_t name = b.text(full), platform = b.text("x86_64"), seed = b.bytes(random, sizeof random);
  std::vector<uint64_t> args, env;
  for (int i = 0; i < argc; i++) args.push_back(b.text(argv[i]));
  for (char** e = envp; *e; e++) if (strncmp(*e, "MONARCH_", 8) && strncmp(*e, "LD_BIND_NOW=", 12)) env.push_back(b.text(*e));
  env.push_back(b.text("LD_BIND_NOW=1"));  // calls between libraries then need no lookup later

  uint64_t headers = 0;
  for (auto& p : program.parts) if (p.p_type == PT_LOAD && p.p_offset <= program.header.e_phoff && program.header.e_phoff < p.p_offset + p.p_filesz) headers = p.p_vaddr + program.header.e_phoff - p.p_offset + program.bias;
  const uint64_t aux[][2] = {
      {AT_PHDR, headers}, {AT_PHENT, sizeof(Elf64_Phdr)}, {AT_PHNUM, program.parts.size()}, {AT_PAGESZ, kPage}, {AT_BASE, loaderBase}, {AT_FLAGS, 0}, {AT_ENTRY, entry},
      {AT_UID, getuid()}, {AT_EUID, geteuid()}, {AT_GID, getgid()}, {AT_EGID, getegid()}, {AT_SECURE, 0}, {AT_CLKTCK, 100},
      {AT_HWCAP, 1u << 0 | 1u << 8 | 1u << 15 | 1u << 24 | 1u << 25 | 1u << 26}, {AT_PLATFORM, platform}, {AT_RANDOM, seed}, {AT_EXECFN, name}, {AT_NULL, 0}};
  std::vector<uint64_t> words{uint64_t(argc)};
  words.insert(words.end(), args.begin(), args.end());
  words.push_back(0);
  words.insert(words.end(), env.begin(), env.end());
  words.push_back(0);
  for (auto& a : aux) words.insert(words.end(), {a[0], a[1]});
  b.at = (b.at - words.size() * 8) & ~uint64_t(15);
  memcpy(reinterpret_cast<void*>(b.at), words.data(), words.size() * 8);
  g_program.stack = b.at;
}

void runProgram() {
  installFaultHandler();
  auto* t = new Thread();
  t->isMain = true;
  if (!prepareThread(*t)) throw std::runtime_error("out of memory");
  enterProgram();
  enterThread(*t);
  t->state.gpr[G_RSP] = g_program.stack;
  monarch_dispatch(&t->state, g_program.entry);
  fail("the program returned from its entry point", g_program.entry);
}

}  // namespace monarch_runtime
