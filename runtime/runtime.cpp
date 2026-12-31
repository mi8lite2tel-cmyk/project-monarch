// Core of the runtime: finds the ARM code for an x86 address, repairs misaligned
// accesses and reports faults. System calls are in syscalls.cpp, exceptions in
// unwind.cpp, the start of a whole program in program.cpp.
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "file_hash.h"
#include "internal.h"

using namespace monarch_runtime;

namespace {

struct Loaded {
  MonarchModule* module;
  std::vector<int32_t> table;  // one cell per 16 bytes of image: distance from the module to the function, 0: none
  std::vector<MonarchModule*> pieces;  // of the same file, translated when something jumped there

  bool contains(uint64_t a) const { return a - module->base < module->image_size; }
  int32_t distance(const MonarchFunction& f) const { return int32_t(reinterpret_cast<const char*>(&f.entry) + f.entry - reinterpret_cast<const char*>(module)); }
  GuestFunction find(uint64_t offset) const {
    if (offset % 16 == 0 && table[offset / 16]) return reinterpret_cast<GuestFunction>(reinterpret_cast<char*>(module) + table[offset / 16]);
    if (offset % 16) if (auto f = search(module, offset)) return f;
    for (auto* p : pieces) if (auto f = search(p, offset)) return f;
    return nullptr;
  }

 private:
  static GuestFunction search(const MonarchModule* m, uint64_t offset) {
    auto *first = m->functions, *last = first + m->function_count;
    auto* f = std::lower_bound(first, last, offset, [](const MonarchFunction& f, uint64_t o) { return f.offset < o; });
    return f != last && f->offset == offset ? reinterpret_cast<GuestFunction>(reinterpret_cast<uint64_t>(&f->entry) + uint64_t(int64_t(f->entry))) : nullptr;
  }
};

std::shared_mutex g_lock;
std::vector<Loaded*> g_modules;  // sorted by address, never removed

struct ImportSlot { const char* name; GuestFunction fn; };
std::vector<ImportSlot> g_imports;     // modules without a system loader see &g_imports[i] as the function address
std::atomic<uint64_t> g_unaligned{0};  // accesses repaired by the signal handler
constexpr uint64_t kReturnToHost = 0x4d4f4e4152434800;

const Loaded* lookup(uint64_t a) {
  auto it = std::upper_bound(g_modules.begin(), g_modules.end(), a, [](uint64_t a, const Loaded* l) { return a < l->module->base; });
  return it != g_modules.begin() && (*--it)->contains(a) ? *it : nullptr;
}

// Remembers recent targets of indirect calls, one table per thread. Modules are
// never unloaded, so an entry stays true.
struct DispatchCache {
  static constexpr size_t kLines = 1024;
  struct { uint64_t target; GuestFunction fn; } line[kLines];
};

GuestFunction translateNow(uint64_t target);

__attribute__((noinline)) void dispatchSlowly(GuestState* s, uint64_t target) {
  GuestFunction fn = nullptr;
  bool missing = false;
  {
    std::shared_lock lock(g_lock);
    if (const Loaded* l = lookup(target)) missing = !(fn = l->find(target - l->module->base));
  }
  if (missing && !(fn = translateNow(target))) fail("jump to unknown code", target);
  if (fn) {
    if (!s->dispatch_cache) s->dispatch_cache = reinterpret_cast<uint64_t>(calloc(1, sizeof(DispatchCache)));
    if (auto* cache = reinterpret_cast<DispatchCache*>(s->dispatch_cache)) {
      // A signal handler may use the cache in the middle of this.
      auto& line = cache->line[target / 16 % DispatchCache::kLines];
      line.target = 0;
      std::atomic_signal_fence(std::memory_order_seq_cst);
      line.fn = fn;
      std::atomic_signal_fence(std::memory_order_seq_cst);
      line.target = target;
    }
    return fn(s);
  }
  uint64_t slot = target - reinterpret_cast<uint64_t>(g_imports.data());
  if (slot >= g_imports.size() * sizeof(ImportSlot) || slot % sizeof(ImportSlot)) fail("jump outside the program", target);
  auto& im = g_imports[slot / sizeof(ImportSlot)];
  if (!im.fn) { fprintf(stderr, "monarch: import %s has no native version\n", im.name); abort(); }
  im.fn(s);
  // A native function returns like x86 `ret`: it takes the return address off the guest stack.
  memcpy(&s->rip, reinterpret_cast<void*>(s->gpr[G_RSP]), 8);
  s->gpr[G_RSP] += 8;
}

// LDAPR and STLR fault on addresses that x86 accepts (docs 6.4).
constexpr size_t kSites = 8192;
struct { std::atomic<uint64_t> pc, count; std::atomic<uint32_t> op; } g_sites[kSites];  // ARM instructions that were repaired

void onFault(int sig, siginfo_t* info, void* context) {
  if (repairMisaligned(sig, context)) return;
  reportFault(sig, info, context);
  signal(sig, SIG_DFL);
  if (!isFault(sig, info)) raise(sig);  // a fault happens again by itself
}

// Android stops an app that makes a system call outside its list. The program
// gets the answer of a kernel that does not have the call.
void onForbiddenCall(int sig, siginfo_t* info, void* context) {
  constexpr int kSeccomp = 1;  // SYS_SECCOMP
  if (info->si_code != kSeccomp) { signal(sig, SIG_DFL); raise(sig); return; }
#ifdef __aarch64__
  static_cast<ucontext_t*>(context)->uc_mcontext.regs[0] = uint64_t(-ENOSYS);
#else
  (void)context;
#endif
}

}  // namespace

namespace monarch_runtime {

void fail(const char* what, uint64_t a) {
  const Loaded* l = lookup(a);
  if (l) {
    Dl_info info{};
    dladdr(l->module, &info);
    fprintf(stderr, "monarch: %s at image+0x%llx of %s\n", what, (unsigned long long)(a - l->module->base), info.dli_fname ? info.dli_fname : "the program");
  } else {
    fprintf(stderr, "monarch: %s at 0x%llx\n", what, (unsigned long long)a);
  }
  abort();
}

// ---- code that nobody had found before the program ran
//
// It lies in files of its own, <hash>.more-<address>.so, which stay for the next start.

static std::string g_directory = ".";
static std::string g_ready;
static std::mutex g_filesMutex;
static std::map<std::pair<dev_t, ino_t>, MonarchModule*> g_files;
static std::map<const MonarchModule*, std::string> g_x86Files;
bool (*g_translate)(const std::string&, uint64_t) = nullptr;

static MonarchModule* openTranslated(const std::string& path, uint64_t hash, const char* name) {
  void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library) { fprintf(stderr, "monarch: %s: %s\n", name, dlerror()); return nullptr; }
  auto** symbol = static_cast<MonarchModule**>(dlsym(library, "monarch_export"));
  if (symbol && (*symbol)->abi == MONARCH_ABI && (*symbol)->file_hash == hash && (*symbol)->needs_file) return *symbol;
  fprintf(stderr, "monarch: %s was made by another version of monarchc\n", path.c_str());
  return nullptr;
}

static std::string pieceName(uint64_t hash, const char* rest) {
  char s[32];
  snprintf(s, sizeof s, "%016llx.more-", (unsigned long long)hash);
  return s + std::string(rest);
}

static std::vector<MonarchModule*> piecesOf(const MonarchModule* m) {
  std::vector<MonarchModule*> found;
  DIR* all = m->needs_file ? opendir(g_directory.c_str()) : nullptr;
  if (!all) return found;
  const std::string start = pieceName(m->file_hash, "");
  while (const dirent* e = readdir(all)) {
    const std::string name = e->d_name;
    if (!name.starts_with(start) || !name.ends_with(".so")) continue;
    if (auto* p = openTranslated(g_directory + "/" + name, m->file_hash, name.c_str())) p->base = m->base, found.push_back(p);
  }
  closedir(all);
  return found;
}

}  // namespace monarch_runtime

namespace {

// Null: it does not work. The other threads go on meanwhile, unless they need the same.
GuestFunction translateNow(uint64_t target) {
  static std::mutex one;
  std::lock_guard alone(one);
  Loaded* l;
  uint64_t offset;
  {
    std::shared_lock lock(g_lock);
    l = const_cast<Loaded*>(lookup(target));
    offset = target - l->module->base;
    if (auto fn = l->find(offset)) return fn;  // another thread was faster
  }
  std::string file;
  {
    std::lock_guard lock(g_filesMutex);
    if (auto f = g_x86Files.find(l->module); f != g_x86Files.end()) file = f->second;
  }
  if (!g_translate || file.empty()) return nullptr;
  timespec from, to;
  clock_gettime(CLOCK_MONOTONIC, &from);
  const uint64_t address = l->module->image_base + offset;
  fprintf(stderr, "monarch: nothing had led to the code at image+0x%llx of %s before, translating it now\n", (unsigned long long)offset, file.c_str());
  sigset_t all, before;  // the threads of the compiler are not for signals of the program
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, &before);
  const bool good = g_translate(file, address);
  pthread_sigmask(SIG_SETMASK, &before, nullptr);
  if (!good) return nullptr;
  char name[24];
  snprintf(name, sizeof name, "%016llx.so", (unsigned long long)address);
  auto* piece = openTranslated(g_directory + "/" + pieceName(l->module->file_hash, name), l->module->file_hash, file.c_str());
  if (!piece) return nullptr;
  piece->base = l->module->base;
  clock_gettime(CLOCK_MONOTONIC, &to);
  fprintf(stderr, "monarch: %llu functions after %.1f s\n", (unsigned long long)piece->function_count, double(to.tv_sec - from.tv_sec) + double(to.tv_nsec - from.tv_nsec) / 1e9);
  std::unique_lock lock(g_lock);
  l->pieces.push_back(piece);
  return l->find(offset);
}

}  // namespace

namespace monarch_runtime {

void addModule(MonarchModule* m) {
  auto* l = new Loaded{m, std::vector<int32_t>(m->image_size / 16 + 1), piecesOf(m)};
  for (uint64_t i = 0; i < m->function_count; i++)
    if (auto& f = m->functions[i]; f.offset % 16 == 0) l->table[f.offset / 16] = l->distance(f);
  std::unique_lock lock(g_lock);
  auto it = std::lower_bound(g_modules.begin(), g_modules.end(), l, [](auto* a, auto* b) { return a->module->base < b->module->base; });
  if (it != g_modules.end() && (*it)->module == m) { delete l; return; }  // mapped again after dlclose
  g_modules.insert(it, l);
}

MonarchModule* findModule(uint64_t a) {
  std::shared_lock lock(g_lock);
  const Loaded* l = lookup(a);
  return l ? l->module : nullptr;
}

// ---- recompiled files on disk

void setModuleDirectory(const std::string& d, const std::string& ready) { g_directory = d, g_ready = ready; }
const std::string& moduleDirectory() { return g_directory; }

MonarchModule* moduleForFile(int fd, const char* name) {
  std::lock_guard lock(g_filesMutex);
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !st.st_size) return nullptr;
  auto& m = g_files[{st.st_dev, st.st_ino}];
  if (m) return m;
  void* p = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
  if (p == MAP_FAILED) return nullptr;
  uint64_t hash = monarch_file_hash(p, size_t(st.st_size));
  munmap(p, size_t(st.st_size));
  char file[32];
  snprintf(file, sizeof file, "/%016llx.so", (unsigned long long)hash);
  std::string path = g_directory + file;
  // The translator only links those that a program names. Others are opened by name while it runs.
  if (access(path.c_str(), R_OK) && (g_ready.empty() || access((path = g_ready + file).c_str(), R_OK))) return nullptr;
  m = openTranslated(path, hash, name);
  char link[32], real[PATH_MAX];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  if (const ssize_t n = m ? readlink(link, real, sizeof real) : -1; n > 0) g_x86Files[m] = std::string(real, size_t(n));
  return m;
}

// A child after fork() would count the work of its parent again.
static const pid_t g_process = getpid();

void writeCounts() {
  struct Earlier { uint64_t ms = 0; std::map<uint64_t, uint64_t> counts; };  // of runs before this one, by address
  static std::map<MonarchModule*, Earlier> earlier;
  static std::mutex mutex;
  std::lock_guard one(mutex);
  if (getpid() != g_process) return;
  timespec used{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used);
  std::vector<MonarchModule*> modules;
  {
    std::lock_guard lock(g_filesMutex);
    for (auto& [file, m] : g_files) if (m && m->counted_count) modules.push_back(m);
  }
  for (MonarchModule* m : modules) {
    char file[32];
    snprintf(file, sizeof file, "/%016llx.counts", (unsigned long long)m->file_hash);
    const std::string path = g_directory + file;
    auto [old, first] = earlier.try_emplace(m);
    if (first) {
      std::ifstream in(path);
      in >> old->second.ms;
      for (uint64_t a, n; in >> std::hex >> a >> std::dec >> n;) old->second.counts[a] = n;
    }
    auto sum = old->second.counts;
    for (uint64_t i = 0; i < m->counted_count; i++) if (m->counts[i]) sum[m->image_base + m->counted[i]] += m->counts[i];
    if (sum.empty()) continue;
    std::vector<std::pair<uint64_t, uint64_t>> order(sum.begin(), sum.end());
    std::sort(order.begin(), order.end(), [](auto& a, auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    {
      std::ofstream out(path + ".new");
      out << old->second.ms + uint64_t(used.tv_sec) * 1000 + uint64_t(used.tv_nsec) / 1'000'000 << '\n';
      for (auto& [a, n] : order) out << std::hex << a << ' ' << std::dec << n << '\n';
      if (!out.flush()) continue;
    }
    rename((path + ".new").c_str(), path.c_str());
  }
}

// ---- faults

// The access is redone here as a plain one with barriers. It is not a single
// atomic access, which x86 only promises within one cache line.
bool repairMisaligned(int, void* context) {
#ifdef __aarch64__
  auto& m = static_cast<ucontext_t*>(context)->uc_mcontext;
  uint32_t op;
  memcpy(&op, reinterpret_cast<void*>(m.pc), 4);
  uint32_t kind = op & 0x3ffffc00, size = 1u << (op >> 30), rn = op >> 5 & 31, rt = op & 31;
  bool isLoad = kind == 0x38bfc000 /* LDAPR */ || kind == 0x08dffc00 /* LDAR */, isStore = kind == 0x089ffc00 /* STLR */;
  uint64_t at = rn == 31 ? m.sp : m.regs[rn];
  if ((!isLoad && !isStore) || at % size == 0) return false;
  if (isLoad) {
    uint64_t v = 0;
    memcpy(&v, reinterpret_cast<void*>(at), size);
    __asm__ volatile("dmb ishld" ::: "memory");
    if (rt != 31) m.regs[rt] = v;
  } else {
    uint64_t v = rt == 31 ? 0 : m.regs[rt];
    __asm__ volatile("dmb ish" ::: "memory");
    memcpy(reinterpret_cast<void*>(at), &v, size);
  }
  g_unaligned.fetch_add(1, std::memory_order_relaxed);
  for (size_t i = (m.pc >> 2) * 2654435761u % kSites, n = 0; n < kSites; i = (i + 1) % kSites, n++) {
    uint64_t seen = 0;
    if (g_sites[i].pc.compare_exchange_strong(seen, m.pc, std::memory_order_relaxed) || seen == m.pc) {
      g_sites[i].op.store(op, std::memory_order_relaxed);
      g_sites[i].count.fetch_add(1, std::memory_order_relaxed);
      break;
    }
  }
  m.pc += 4;
  return true;
#else
  (void)context;
  return false;
#endif
}

// Prints an address of ARM code. `llvm-symbolizer` turns one inside a module that
// was not stripped into the x86 address ("line number") it came from.
static void showPlace(const char* what, uint64_t pc) {
  Dl_info at{};
  if (dladdr(reinterpret_cast<void*>(pc), &at) && at.dli_fname) fprintf(stderr, "  %s %s+0x%llx\n", what, at.dli_fname, (unsigned long long)(pc - reinterpret_cast<uint64_t>(at.dli_fbase)));
  else fprintf(stderr, "  %s 0x%llx\n", what, (unsigned long long)pc);
}

static void showCallers(uint64_t frame) {
  for (int i = 0; i < 24 && frame && frame % 16 == 0; i++) {
    uint64_t next[2];
    const iovec to{next, 16}, from{reinterpret_cast<void*>(frame), 16};
    if (hostCall(SYS_process_vm_readv, uint64_t(getpid()), reinterpret_cast<uint64_t>(&to), 1, reinterpret_cast<uint64_t>(&from), 1) != 16) break;
    showPlace("  from", next[1]);
    if (next[0] <= frame) break;
    frame = next[0];
  }
}

void showCallers() {
#ifdef __aarch64__
  showCallers(reinterpret_cast<uint64_t>(__builtin_frame_address(0)));
#endif
}

void reportFault(int sig, siginfo_t* info, void* context) {
#ifdef __aarch64__
  auto& m = static_cast<ucontext_t*>(context)->uc_mcontext;
  if (isFault(sig, info)) fprintf(stderr, "monarch: signal %d, address %p\n", sig, info->si_addr);
  else fprintf(stderr, "monarch: signal %d, sent by process %d\n", sig, int(info->si_pid));
  if (g_onFault) g_onFault();
  showPlace("at", m.pc);
  showPlace("called from", m.regs[30]);
  showCallers(m.regs[29]);
#else
  (void)sig, (void)info, (void)context;
#endif
}

void installFaultHandler() {
  struct sigaction sa = {};
  sa.sa_sigaction = onFault;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGBUS, &sa, nullptr);
  sigaction(SIGSEGV, &sa, nullptr);
  sa.sa_sigaction = onForbiddenCall;
  sigaction(SIGSYS, &sa, nullptr);
}

}  // namespace monarch_runtime

extern "C" {

uint64_t monarch_unaligned_count(void) { return g_unaligned.load(std::memory_order_relaxed); }

void monarch_init(MonarchModule* m, const MonarchNative* natives, size_t count) {
  installFaultHandler();
  m->base = reinterpret_cast<uint64_t>(m->image);
  if (m->image_base) {
    void* want = reinterpret_cast<void*>(m->image_base);
    void* at = mmap(want, m->image_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != want) fail("cannot map the program", m->image_base);
    memcpy(at, m->image, m->image_size);
    m->base = m->image_base;
  }
  addModule(m);
  auto put = [m](uint64_t off, uint64_t v) { memcpy(reinterpret_cast<void*>(m->base + off), &v, 8); };
  for (uint64_t i = 0; i < m->relocation_count; i++) put(m->relocations[i].offset, m->base + m->relocations[i].addend);
  g_imports.reserve(m->import_count);
  for (uint64_t i = 0; i < m->import_count; i++) {
    auto& im = m->imports[i];
    GuestFunction fn = nullptr;
    for (size_t n = 0; n < count; n++) if (!strcmp(natives[n].name, im.name)) fn = natives[n].fn;
    g_imports.push_back({im.name, fn});
    put(im.offset, reinterpret_cast<uint64_t>(&g_imports.back()) + im.addend);
  }
}

// One line per ARM instruction: link-time address (first, for addr2line), load or store and
// number of bytes, number of repairs, file.
void monarch_write_misaligned(const char* path) {
  FILE* f = fopen(path, "w");
  if (!f) return;
  for (auto& s : g_sites) {
    uint64_t pc = s.pc.load(std::memory_order_relaxed);
    if (!pc) continue;
    Dl_info info{};
    uint64_t bias = 0;
    if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fbase) {
      auto* eh = static_cast<const Elf64_Ehdr*>(info.dli_fbase);
      auto* ph = reinterpret_cast<const Elf64_Phdr*>(static_cast<const char*>(info.dli_fbase) + eh->e_phoff);
      bias = reinterpret_cast<uint64_t>(eh);
      for (int i = 0; i < eh->e_phnum; i++) if (ph[i].p_type == PT_LOAD) { bias -= ph[i].p_vaddr; break; }
    }
    uint32_t op = s.op.load(std::memory_order_relaxed);
    fprintf(f, "%llx %c%u %llu %s\n", (unsigned long long)(pc - bias), (op & 0x3ffffc00) == 0x089ffc00 ? 's' : 'l', 1u << (op >> 30), (unsigned long long)s.count.load(std::memory_order_relaxed), info.dli_fname ? info.dli_fname : "?");
  }
  fclose(f);
}

// The common case is a few instructions and a jump, without a stack frame.
void monarch_dispatch(GuestState* s, uint64_t target) {
  auto* cache = reinterpret_cast<DispatchCache*>(s->dispatch_cache);
  if (__builtin_expect(cache != nullptr, 1)) {
    auto& line = cache->line[target / 16 % DispatchCache::kLines];
    if (__builtin_expect(line.target == target, 1)) return line.fn(s);
  }
  dispatchSlowly(s, target);
}

// Later calls through this slot go straight to the function if it has the
// contract that the calling file was built with. The first target may still be
// the resolver of the system loader, so a few targets are tried.
void monarch_import(GuestState* s, uint64_t target, const MonarchBinding** slot, uint64_t contract) {
  constexpr uint64_t kNever = ~uint64_t(0);
  auto& place = *reinterpret_cast<std::atomic<const MonarchBinding*>*>(slot);
  auto* now = place.load(std::memory_order_acquire);
  // An unapproved binding remembers how often it was tried in `body`.
  auto tries = now->target == kNever ? reinterpret_cast<uintptr_t>(now->body) : kNever;
  if (tries < 4) {
    const MonarchOffer* found = nullptr;
    {
      std::shared_lock lock(g_lock);
      if (const Loaded* l = lookup(target)) {
        uint64_t offset = target - l->module->base;
        auto *first = l->module->offers, *last = first + l->module->offer_count;
        auto* o = std::lower_bound(first, last, offset, [](const MonarchOffer& o, uint64_t v) { return o.offset < v; });
        if (o != last && o->offset == offset && (o->in | uint64_t(o->out) << 32) == contract) found = o;
      }
    }
    if (auto* next = static_cast<MonarchBinding*>(malloc(sizeof(MonarchBinding)))) {
      if (found) *next = {target, reinterpret_cast<const char*>(&found->body) + found->body};
      else *next = {kNever, reinterpret_cast<const void*>(tries + 1)};
      if (!place.compare_exchange_strong(now, next, std::memory_order_release, std::memory_order_relaxed)) free(next);
    }
  }
  monarch_dispatch(s, target);
}

void monarch_fallback(GuestState*, uint64_t target) { fail("code that monarchc could not translate", target); }
void monarch_return_mismatch(GuestState* s, uint64_t) { fail("unexpected return address", s->rip); }
void monarch_trap(GuestState*, uint64_t at, uint32_t kind) {
  static const char* const names[] = {"division error", nullptr, nullptr, "breakpoint", nullptr, nullptr, "ud2 (abort)"};
  fail(kind == TRAP_UNSUPPORTED ? "instruction that monarchc does not know" : kind == TRAP_UNREACHABLE ? "end of a function that must not return" : kind < 7 && names[kind] ? names[kind] : "trap", at);
}

uint64_t monarch_call(GuestState* s, uint64_t target, int argc, const uint64_t* argv) {
  static const int order[6] = {G_RDI, G_RSI, G_RDX, G_RCX, 8, 9};
  uint64_t sp = s->gpr[G_RSP], top = sp & ~uint64_t(15);
  for (int i = argc - 1; i >= 6; i--) ((uint64_t*)(top - 8 * ((argc - 5) & ~1)))[i - 6] = argv[i];
  if (argc > 6) top -= 8 * ((argc - 5) & ~1);
  for (int i = 0; i < argc && i < 6; i++) s->gpr[order[i]] = argv[i];
  s->gpr[G_RSP] = top - 8;
  memcpy(reinterpret_cast<void*>(top - 8), &kReturnToHost, 8);
  monarch_dispatch(s, target);
  if (s->rip != kReturnToHost) fail("unexpected return address", s->rip);
  s->gpr[G_RSP] = sp;
  return s->gpr[G_RAX];
}

// Both helpers are fenced: the surrounding code orders its accesses one by one,
// but these loops use plain ones.
// A negative width goes towards lower addresses (after std).
void monarch_rep_movs(uint64_t dst, uint64_t src, uint64_t count, int32_t step) {
  uint64_t width = uint64_t(step < 0 ? -step : step), n = count * width;
  auto* d = reinterpret_cast<uint8_t*>(dst);
  auto* s = reinterpret_cast<const uint8_t*>(src);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (step < 0) for (uint64_t i = 0; i < n; i += width) memmove(d - i, s - i, width);
  else if (dst - src >= n) memmove(d, s, n);                       // no byte is read after it was written
  else for (uint64_t i = 0; i < n; i += width) memmove(d + i, s + i, width);  // overlapping copy repeats the pattern
  std::atomic_thread_fence(std::memory_order_seq_cst);
}

void monarch_rep_stos(uint64_t dst, uint64_t value, uint64_t count, int32_t step) {
  uint64_t width = uint64_t(step < 0 ? -step : step);
  if (step < 0) dst -= (count - 1) * width;
  auto* d = reinterpret_cast<uint8_t*>(dst);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (width == 1) memset(d, int(value), count);
  else for (uint64_t i = 0; i < count; i++) memcpy(d + i * width, &value, width);
  std::atomic_thread_fence(std::memory_order_seq_cst);
}

uint64_t monarch_rep_cmps(uint64_t dst, uint64_t src, uint64_t count, uint32_t width, uint32_t untilEqual) {
  auto *d = reinterpret_cast<const uint8_t*>(dst), *s = reinterpret_cast<const uint8_t*>(src);
  uint64_t i = 0;
  while (i < count) {
    bool equal = !memcmp(d + i * width, s + i * width, width);
    i++;
    if (equal == bool(untilEqual)) break;
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  return i;
}

uint64_t monarch_rep_scas(uint64_t dst, uint64_t value, uint64_t count, uint32_t width, uint32_t untilEqual) {
  auto* d = reinterpret_cast<const uint8_t*>(dst);
  uint64_t i = 0;
  while (i < count) {
    bool equal = !memcmp(d + i * width, &value, width);
    i++;
    if (equal == bool(untilEqual)) break;
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  return i;
}

// Rounding mode and flush-to-zero have direct counterparts in FPCR. ARM has one
// switch where x86 has two: denormals are flushed when either is set.
void monarch_set_mxcsr(GuestState* s, uint32_t v) {
  s->mxcsr = v ^ MXCSR_RESET;
#ifdef __aarch64__
  static const uint64_t rounding[4] = {0, 2, 1, 3};  // nearest, down, up, to zero
  uint64_t fpcr;
  __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
  fpcr &= ~(uint64_t(7) << 22);
  fpcr |= rounding[v >> 13 & 3] << 22 | uint64_t((v & 0x8040) != 0) << 24;
  __asm__ volatile("msr fpcr, %0" ::"r"(fpcr));
#endif
}

uint64_t monarch_time(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
}

// Reports an x86-64 processor with SSE4.1 and no AVX: exactly what monarchc
// translates. Programs with AVX variants then choose their SSE code. The name
// must be a known one: glibc does not read the features of an unknown maker.
void monarch_cpuid(GuestState* s) {
  uint32_t a = 0, b = 0, c = 0, d = 0;
  constexpr uint32_t kFeatures = 1u << 0 | 1u << 4 | 1u << 8 | 1u << 15 | 1u << 23 | 1u << 24 | 1u << 25 | 1u << 26;  // FPU TSC CX8 CMOV MMX FXSR SSE SSE2
  switch (uint32_t(s->gpr[G_RAX])) {
    // An early Core i7: the C library knows it, and it has just the features offered here.
    case 0: a = 4; memcpy(&b, "Genu", 4); memcpy(&d, "ineI", 4); memcpy(&c, "ntel", 4); break;
    case 1: a = 0x000106a5; d = kFeatures; c = 1u << 0 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 23; break;  // SSE3 SSSE3 CX16 SSE4.1 POPCNT
    case 2: a = 0xff01; break;  // the caches are listed in leaf 4
    case 4: {
      // Those of a Cortex-X1 in a phone: 64 KB, 1 MB, 4 MB. memcpy picks its method by them.
      constexpr struct { uint32_t type, level, ways, sets; } kCaches[] = {{1, 1, 4, 256}, {2, 1, 4, 256}, {3, 2, 8, 2048}, {3, 3, 16, 4096}};
      if (uint32_t n = uint32_t(s->gpr[G_RCX]); n < 4) {
        a = kCaches[n].type | kCaches[n].level << 5 | 1u << 8;
        b = 63 | (kCaches[n].ways - 1) << 22;
        c = kCaches[n].sets - 1;
      }
      break;
    }
    case 0x80000000: a = 0x80000006; break;
    case 0x80000001: d = 1u << 11 | 1u << 29; c = 1; break;  // syscall, long mode, LAHF
    case 0x80000002: memcpy(&a, "Mona", 4); memcpy(&b, "rch ", 4); memcpy(&c, "Reco", 4); memcpy(&d, "mpil", 4); break;
    case 0x80000003: memcpy(&a, "er\0", 4); break;
    case 0x80000006: c = 1024u << 16 | 6u << 12 | 64; break;
  }
  s->gpr[G_RAX] = a; s->gpr[G_RBX] = b; s->gpr[G_RCX] = c; s->gpr[G_RDX] = d;
}

}  // extern "C"
