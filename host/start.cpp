// monarch-host: runs ARM64 programs for Linux inside an Android app, without root.
//
//   monarch-host <root> <program> [arguments]
//
// Android lets an app start only the programs that were installed with it, so every program runs in
// a process of this one: it loads the program and the dynamic linker the way the kernel does. All
// of it happens at one fixed address, so that the filter knows the host again after every start.
// docs/architecture.md 10.4 has the whole picture.
#include "calls.h"
#include "games.h"
#include "paths.h"

#include <asm/unistd.h>
#include <linux/auxvec.h>
#include <linux/elf.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/mman.h>
#include <linux/prctl.h>

// The argument number seven of monarchHostCall goes to x8, the number of the call.
asm(R"(
  .text
  .globl monarchHostCall, monarchHostCallEnd, _start
  .type monarchHostCall, %function
monarchHostCall:
  mov x8, x6
  svc #0
monarchHostCallEnd:
  ret
  .type _start, %function
_start:
  mov x29, #0
  mov x30, #0
  mov x0, sp
  bl monarchHostStart
  // The program starts with the stack as the kernel made it and nothing to call at its end.
  mov x16, x0
  mov x0, #0
  mov x30, #0
  br x16
)");

// Clang calls these on its own.
extern "C" {
[[gnu::used]] void* memcpy(void* to, const void* from, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    static_cast<char*>(to)[i] = static_cast<const char*>(from)[i];
    asm volatile("");
  }
  return to;
}
[[gnu::used]] void* memset(void* to, int value, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    static_cast<char*>(to)[i] = static_cast<char>(value);
    asm volatile("");
  }
  return to;
}
}

namespace host {

void stop(const char* what, const char* which) {
  Text<kPath + 256> text;
  text.add("monarch-host: ").add(what).add(": ").add(which).add("\n");
  call(__NR_write, 2, text.data, text.size);
  call(__NR_exit_group, 127);
  __builtin_trap();
}

namespace {

// The host starts itself again with this variable in front of the environment:
// root, program and name of the started file, with line breaks between them.
constexpr char kVariable[] = "MONARCH_HOST=";
char g_ownFile[512];

constexpr unsigned long kPage = 4096;
unsigned long g_page = kPage;  // of the kernel, from the auxiliary vector
unsigned long down(unsigned long a) { return a & -g_page; }
unsigned long up(unsigned long a) { return down(a + g_page - 1); }

struct Loaded { unsigned long entry, headers, count, base; bool forX86; };

Loaded load(const char* path, Text<kPath>* interpreter) {
  Text<kPath> name;
  const char* real = realPath(path, name);
  const long file = real ? call(__NR_openat, AT_FDCWD, real, O_RDONLY | O_CLOEXEC, 0) : -ENAMETOOLONG;
  if (failed(file)) stop("cannot open", path);
  Elf64_Ehdr header;
  Elf64_Phdr parts[32];
  if (call(__NR_pread64, file, &header, sizeof header, 0) != sizeof header || header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 32 ||
      call(__NR_pread64, file, parts, header.e_phnum * sizeof(Elf64_Phdr), header.e_phoff) != static_cast<long>(header.e_phnum * sizeof(Elf64_Phdr)))
    stop("not a program that can be loaded", path);
  if (header.e_machine != EM_AARCH64) return call(__NR_close, file), Loaded{0, 0, 0, 0, true};

  unsigned long low = ~0ul, high = 0, align = g_page;
  for (int i = 0; i < header.e_phnum; ++i) {
    const Elf64_Phdr& p = parts[i];
    if (p.p_type == PT_INTERP && interpreter) {
      char text[512];
      const size_t n = p.p_filesz < sizeof text ? p.p_filesz : sizeof text - 1;
      if (call(__NR_pread64, file, text, n, p.p_offset) != static_cast<long>(n)) stop("cannot read", path);
      text[n] = 0;
      interpreter->add(text);
    }
    if (p.p_type != PT_LOAD) continue;
    if (p.p_vaddr < low) low = p.p_vaddr;
    if (p.p_vaddr + p.p_memsz > high) high = p.p_vaddr + p.p_memsz;
    if (p.p_align > align) align = p.p_align;
  }
  if (low >= high) stop("nothing to load in", path);
  low = down(low);
  const unsigned long size = up(high) - low;

  // Room for the whole program first, so that nothing else can come in between.
  unsigned long base = 0;
  if (header.e_type == ET_DYN) {
    const long room = call(__NR_mmap, 0, size + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (failed(room)) stop("no room for", path);
    const unsigned long start = static_cast<unsigned long>(room), end = start + size + align;
    const unsigned long first = (start + align - 1) & -align;
    if (first > start) call(__NR_munmap, start, first - start);
    if (end > first + size) call(__NR_munmap, first + size, end - first - size);
    base = first - low;
  } else if (call(__NR_mmap, low, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != static_cast<long>(low)) {
    stop("its addresses are taken", path);
  }

  Loaded result{base + header.e_entry, 0, header.e_phnum, base, false};
  for (int i = 0; i < header.e_phnum; ++i) {
    const Elf64_Phdr& p = parts[i];
    if (p.p_type != PT_LOAD) continue;
    const int access = (p.p_flags & PF_R ? PROT_READ : 0) | (p.p_flags & PF_W ? PROT_WRITE : 0) | (p.p_flags & PF_X ? PROT_EXEC : 0);
    const unsigned long start = base + p.p_vaddr, fileEnd = start + p.p_filesz, end = start + p.p_memsz;
    if (p.p_filesz && failed(call(__NR_mmap, down(start), up(fileEnd) - down(start), access, MAP_PRIVATE | MAP_FIXED, file, p.p_offset - (start - down(start)))))
      stop("cannot load", path);
    if (end > fileEnd) {
      const unsigned long whole = p.p_filesz ? up(fileEnd) : down(start);
      if (p.p_filesz && p.p_flags & PF_W) memset(reinterpret_cast<void*>(fileEnd), 0, (whole < end ? whole : up(end)) - fileEnd);
      if (end > whole && failed(call(__NR_mmap, whole, up(end) - whole, access, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0)))
        stop("no memory for", path);
    }
    if (header.e_phoff >= p.p_offset && header.e_phoff < p.p_offset + p.p_filesz) result.headers = start + header.e_phoff - p.p_offset;
  }
  call(__NR_close, file);
  return result;
}

// The next line of the variable, copied to `to`.
template <size_t N>
const char* line(const char* from, char (&to)[N]) {
  size_t n = 0;
  while (from[n] && from[n] != '\n' && n < N - 1) to[n] = from[n], ++n;
  to[n] = 0;
  return from[n] ? from + n + 1 : from + n;
}

void readOwnFile() {
  const long n = call(__NR_readlinkat, AT_FDCWD, "/proc/self/exe", g_ownFile, sizeof g_ownFile - 1);
  if (failed(n)) stop("cannot read", "/proc/self/exe");
  g_ownFile[n] = 0;
}

[[noreturn]] void firstStart(char** arguments, long count, char** environment) {
  if (count < 3) stop("usage", "monarch-host <root> <program> [arguments]");
  // The kernel's own name of the root, because that is what getcwd() and readlink() show.
  const long folder = call(__NR_openat, AT_FDCWD, arguments[1], O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
  if (failed(folder)) stop("no such folder", arguments[1]);
  Text<64> link;
  link.add("/proc/self/fd/").number(static_cast<unsigned long>(folder));
  const long n = call(__NR_readlinkat, AT_FDCWD, link.data, g_settings.root, sizeof g_settings.root - 1);
  if (failed(n) || n == 1 || n == sizeof g_settings.root - 1) stop("cannot be the root", arguments[1]);
  g_settings.rootLength = static_cast<size_t>(n);
  call(__NR_close, folder);
  if (failed(installFilter())) stop("the kernel refuses", "the seccomp filter");
  // Until the next start of the host nobody answers trapped calls, but the host makes none.
  const long error = execute(arguments[2], arguments + 2, environment);
  Text<32> number;
  stop(number.add("error ").number(static_cast<unsigned long>(-error)).data, arguments[2]);
}

}  // namespace

namespace {

// For the log: with which commands the client starts a game.
void tellAboutGames(const char* program, char* const* arguments) {
  bool game = false;
  static constexpr const char* kFolders[] = {"/steamapps/", "/compatibilitytools.d/"};
  for (const char* folder : kFolders) for (const char* p = program; *p && !game; ++p) game = startsWith(p, folder);
  for (size_t i = 0; arguments && arguments[i] && !game; ++i) game = same(arguments[i], "SteamLaunch");
  if (!game) return;
  Text<2048> all, text;
  text.add("monarch-host: Steam runs ").add(program);
  for (size_t i = 1; arguments && arguments[i] && (all = text).good; ++i) text.add(" ").add(arguments[i]);
  if (!text.good) text = all;
  text.add("\n");
  call(__NR_write, 2, text.data, text.size);
}

// The client starts every game with its steam-launch-wrapper. That only sets up what SteamOS has
// (systemd, its journal), and needs a newer C library than the one that Valve gives the client.
// So the command behind it runs at once.
void skipWrapper(const char*& path, char* const*& arguments) {
  const char* name = path;
  for (const char* p = path; *p; ++p) if (*p == '/') name = p + 1;
  if (!same(name, "steam-launch-wrapper") || !arguments || !arguments[0]) return;
  size_t i = 1;
  while (arguments[i] && !same(arguments[i], "--")) ++i;
  if (!arguments[i] || !arguments[i + 1] || arguments[i + 1][0] != '/') return;
  arguments += i + 1;
  path = arguments[0];
}

}  // namespace

long execute(const char* path, char* const* arguments, char* const* environment) {
  if (!path) return -EFAULT;
  skipWrapper(path, arguments);
  Text<kPath> settings;
  char buffer[256];
  char* extra[8];  // the interpreters of scripts and their options, last one first
  size_t extras = 0;
  const char* program = path;
  Text<kPath> named;  // the full name, for /proc/self/exe
  char words[2][256];
  bool script = false;

  for (int depth = 0;; ++depth) {
    if (depth == 2) return -ELOOP;
    named = {};
    if (*program != '/') {
      char folder[kPath / 4];
      const long n = call(__NR_getcwd, folder, sizeof folder);
      if (failed(n)) return n;
      const char* seen = programPath(folder);
      named.add(same(seen, "/") ? "" : seen).add("/");
      while (startsWith(program, "./")) program += 2;
    }
    named.add(program);
    if (!named.good) return -ENAMETOOLONG;
    // /proc/self/exe becomes the program behind it.
    if (startsWith(named.data, "/proc/")) {
      char target[1024];
      const long n = readLink(AT_FDCWD, named.data, target, sizeof target - 1);
      if (!failed(n)) named = {}, named.add(target, static_cast<size_t>(n));
    }
    long n;
    {
      Text<kPath> name;
      const char* real = realPath(named.data, name);
      if (!real) return -ENAMETOOLONG;
      if (const long e = call(__NR_faccessat, AT_FDCWD, real, 1 /* X_OK */); failed(e)) return e;
      const long file = call(__NR_openat, AT_FDCWD, real, O_RDONLY | O_CLOEXEC, 0);
      if (failed(file)) return file;
      n = call(__NR_read, file, buffer, sizeof buffer - 1);
      call(__NR_close, file);
    }
    if (n == -EISDIR) return -EACCES;
    if (failed(n)) return n;
    buffer[n] = 0;
    if (n >= 64 && startsWith(buffer, "\177ELF")) {
      const auto* header = reinterpret_cast<const Elf64_Ehdr*>(buffer);
      if (header->e_ident[EI_CLASS] != ELFCLASS64 || (header->e_machine != EM_AARCH64 && header->e_machine != EM_X86_64)) return -ENOEXEC;
      break;
    }
    if (buffer[0] != '#' || buffer[1] != '!') return -ENOEXEC;
    // "#! interpreter one option"
    script = true;
    char* p = buffer + 2;
    while (*p == ' ' || *p == '\t') ++p;
    char* first = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n') ++p;
    const bool more = *p == ' ' || *p == '\t';
    if (*p) *p++ = 0;
    char* option = p;
    if (more) {
      while (*option == ' ' || *option == '\t') ++option;
      p = option;
      while (*p && *p != '\n') ++p;
      while (p > option && (p[-1] == ' ' || p[-1] == '\t')) --p;
      *p = 0;
    }
    if (!*first) return -ENOEXEC;
    memcpy(words[depth], buffer, sizeof buffer);
    if (more && *option) extra[extras++] = words[depth] + (option - buffer);
    extra[extras++] = words[depth] + (first - buffer);
    program = words[depth] + (first - buffer);
  }

  tellAboutGames(named.data, arguments);
  settings.add(kVariable).add(g_settings.root).add("\n").add(named.data).add("\n").add(path);
  if (!settings.good) return -ENAMETOOLONG;
  size_t argumentCount = 0, variableCount = 0;
  if (arguments) while (arguments[argumentCount]) ++argumentCount;
  if (environment) while (environment[variableCount]) ++variableCount;
  const size_t total = argumentCount + variableCount + extras + 4;
  // Little goes to the stack: in a child of vfork() it would stay behind in the parent.
  char* small[512];
  char** list = small;
  if (total > 512) {
    const long room = call(__NR_mmap, 0, total * sizeof(char*), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (failed(room)) return room;
    list = reinterpret_cast<char**>(room);
  }
  char** to = list;
  if (script) {
    while (extras) *to++ = extra[--extras];
    *to++ = const_cast<char*>(path);
    for (size_t i = 1; i < argumentCount; ++i) *to++ = arguments[i];
  } else {
    for (size_t i = 0; i < argumentCount; ++i) *to++ = arguments[i];
  }
  *to++ = nullptr;
  char** variables = to;
  *to++ = settings.data;
  for (size_t i = 0; i < variableCount; ++i) *to++ = environment[i];
  *to = nullptr;
  const long error = call(__NR_execve, g_ownFile, list, variables);
  if (list != small) call(__NR_munmap, list, total * sizeof(char*));
  return error;
}

// Gets the stack as the kernel made it, and gives the address where the program starts.
extern "C" unsigned long monarchHostStart(unsigned long* stack) {
  const long count = static_cast<long>(stack[0]);
  char** arguments = reinterpret_cast<char**>(stack + 1);
  char** environment = arguments + count + 1;
  readOwnFile();
  if (!environment[0] || !startsWith(environment[0], kVariable)) firstStart(arguments, count, environment);

  const char* text = line(environment[0] + sizeof kVariable - 1, g_settings.root);
  g_settings.rootLength = length(g_settings.root);
  const char* started = line(text, g_settings.program);
  catchCalls();
  Text<16> name;
  for (const char* p = baseName(started); *p && name.size < 15; ++p) name.add(p, 1);
  call(__NR_prctl, PR_SET_NAME, name.data);

  // The program must not see the variable: everything behind it moves up.
  char** p = environment;
  while (p[1]) p[0] = p[1], ++p;
  *p++ = nullptr;
  auto* values = reinterpret_cast<unsigned long*>(p);
  for (;; values += 2) {
    values[0] = values[1];
    values[1] = values[2];
    if (values[0] == AT_PAGESZ) g_page = values[1];
    if (values[0] == AT_NULL) break;
  }

  Text<kPath> interpreter;
  const Loaded program = load(g_settings.program, &interpreter);
  if (program.forX86) handOver(g_settings.program, arguments, environment);
  Loaded linker{program.entry, 0, 0, 0, false};
  if (interpreter.size) linker = load(interpreter.data, nullptr);
  for (values = reinterpret_cast<unsigned long*>(p); values[0] != AT_NULL; values += 2) switch (values[0]) {
    case AT_PHDR: values[1] = program.headers; break;
    case AT_PHNUM: values[1] = program.count; break;
    case AT_BASE: values[1] = linker.base; break;
    case AT_ENTRY: values[1] = program.entry; break;
    case AT_EXECFN: values[1] = reinterpret_cast<unsigned long>(started); break;
  }
  return linker.entry;
}

}  // namespace host
