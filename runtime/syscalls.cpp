// Linux system calls of an x86-64 program on an ARM64 kernel. Most differ only
// in their number; the rest differ in flags or in the layout of a structure.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/ioctl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "internal.h"
#include "x86_syscalls.h"

namespace monarch_runtime {

thread_local Thread* t_thread = nullptr;

void writeProfile() {
  if (const char* file = getenv("MONARCH_PROFILE")) monarch_write_misaligned(file);
}

// ---- threads

Bridge g_bridges[kBridgeCount];
int (*g_connectToDisplay)() = nullptr;
const Device* g_gamepad = nullptr;
void (*g_onFault)() = nullptr;
void (*g_onExit)(int) = nullptr;
void (*g_onMissingLibrary)(const char*) = nullptr;

// The code that is running keeps its registers in the processor or on the ARM
// stack, so the function gets a state of its own.
uint64_t callProgram(uint64_t function, uint64_t stack, int argc, const uint64_t* argv) {
  GuestState s{};
  s.fs_base = t_thread->state.fs_base;
  s.gs_base = t_thread->state.gs_base;
  s.gpr[G_RSP] = stack;
  uint64_t result = monarch_call(&s, function, argc, argv);
  if (s.dispatch_cache) free(reinterpret_cast<void*>(s.dispatch_cache));
  return result;
}

bool prepareThread(Thread& t) {
  void* p = mmap(nullptr, kSignalStacks, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) return false;
  t.signalStacks = static_cast<uint8_t*>(p);
  return true;
}

void enterThread(Thread& t) {
  stack_t own = {};
  own.ss_sp = t.signalStacks + kSignalStack * kSignalDepth;
  own.ss_size = kHostSignalStack;
  sigaltstack(&own, &t.hostAltStack);
  t_thread = &t;
}

void leaveThread(Thread& t) {
  t_thread = nullptr;
  sigaltstack(&t.hostAltStack, nullptr);
}

void releaseThread(Thread& t) {
  if (t.signalStacks) munmap(t.signalStacks, kSignalStacks);
  free(reinterpret_cast<void*>(t.state.dispatch_cache));
}

namespace {

// ---- locks of a thread that ended

constexpr uint64_t kLocksSize = 24;

// Android forbids both calls and QEMU does not have them, so the runtime keeps the
// list. The system gets it as well: only it can act when the process is killed.
int64_t setLocks(uint64_t list, uint64_t size) {
  if (size != kLocksSize) return -EINVAL;
  if (t_thread) t_thread->locks = reinterpret_cast<RobustList*>(list);
  hostCall(SYS_set_robust_list, list, size);
  return 0;
}

int64_t getLocks(int64_t tid, uint64_t list, uint64_t size) {
  if (!t_thread || (tid && tid != hostCall(SYS_gettid))) return hostCall(SYS_get_robust_list, tid, list, size);
  *reinterpret_cast<RobustList**>(list) = t_thread->locks;
  *reinterpret_cast<uint64_t*>(size) = kLocksSize;
  return 0;
}

// What Linux does at the end of a thread (exit_robust_list in kernel/futex): each lock
// it still holds is marked, and one thread that waits for it goes on.
void releaseLocks(Thread& t) {
  RobustList* list = t.locks;
  if (!list) return;
  t.locks = nullptr;
  hostCall(SYS_set_robust_list, 0, kLocksSize);  // its memory may be used for something else soon
  uint32_t tid = uint32_t(hostCall(SYS_gettid));
  auto release = [&](uint64_t entry, bool pending) {
    bool inherits = entry & 1;  // the waiting threads of such a lock are woken by the system
    auto* lock = reinterpret_cast<uint32_t*>((entry & ~uint64_t(1)) + uint64_t(list->toLock));
    uint32_t v = __atomic_load_n(lock, __ATOMIC_SEQ_CST);
    bool wake = pending && !inherits && !v;  // it was just unlocking
    while ((v & FUTEX_TID_MASK) == tid) {
      if (!__atomic_compare_exchange_n(lock, &v, (v & FUTEX_WAITERS) | FUTEX_OWNER_DIED, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
      wake = !inherits && (v & FUTEX_WAITERS);
      break;
    }
    if (wake) hostCall(SYS_futex, reinterpret_cast<uint64_t>(lock), FUTEX_WAKE, 1);
  };
  uint64_t pending = list->pending;
  int limit = 2048;  // as in Linux: a broken list may be a circle
  for (uint64_t e = list->next, next; (e & ~uint64_t(1)) != reinterpret_cast<uint64_t>(list) && limit--; e = next) {
    next = *reinterpret_cast<uint64_t*>(e & ~uint64_t(1));  // before the lock can change hands
    if (e != pending) release(e, false);
  }
  if (pending) release(pending, true);
}

struct CloneArgs { uint64_t flags, pidfd, childTid, parentTid, exitSignal, stack, stackSize, tls; };

struct ThreadStart {
  Thread* thread;
  uint64_t resume;
  const CloneArgs& args;
  std::atomic<int32_t> tid{0};
};

void* threadMain(void* p) {
  auto* start = static_cast<ThreadStart*>(p);
  Thread* t = start->thread;
  enterThread(*t);
  uint64_t resume = start->resume;
  monarch_set_mxcsr(&t->state, t->state.mxcsr ^ MXCSR_RESET);
  int32_t tid = int32_t(hostCall(SYS_gettid));
  // Before the thread runs: it may end, and clear its number, before the creator continues.
  if (start->args.flags & CLONE_PARENT_SETTID) *reinterpret_cast<int32_t*>(start->args.parentTid) = tid;
  if (start->args.flags & CLONE_CHILD_SETTID) *reinterpret_cast<int32_t*>(start->args.childTid) = tid;
  start->tid = tid;
  hostCall(SYS_futex, reinterpret_cast<uint64_t>(&start->tid), FUTEX_WAKE_PRIVATE, 1);  // `start` is gone after this
  // An x86 thread ends with a system call somewhere below; it returns here.
  if (!monarch_setjmp_enter(t->exitPlace)) monarch_dispatch(&t->state, resume);
  releaseLocks(*t);
  uint32_t* clear = t->clearTid;
  leaveThread(*t);
  releaseThread(*t);
  delete t;
  if (clear) {  // from here on the program may reuse the x86 stack
    __atomic_store_n(clear, 0, __ATOMIC_SEQ_CST);
    hostCall(SYS_futex, reinterpret_cast<uint64_t>(clear), FUTEX_WAKE, INT_MAX);
  }
  return nullptr;
}

int64_t startThread(GuestState* s, const CloneArgs& a, uint64_t resume) {
  auto* t = new Thread();
  t->state = *s;
  t->state.dispatch_cache = 0;
  t->state.gpr[G_RAX] = 0;
  t->state.gpr[G_RSP] = a.stack + a.stackSize;
  if (a.flags & CLONE_SETTLS) t->state.fs_base = a.tls;
  if (a.flags & CLONE_CHILD_CLEARTID) t->clearTid = reinterpret_cast<uint32_t*>(a.childTid);
  if (!prepareThread(*t)) { delete t; return -ENOMEM; }
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 16 << 20);  // reserved, not used
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  ThreadStart start{t, resume, a};
  pthread_t id;
  int error = pthread_create(&id, &attr, threadMain, &start);
  pthread_attr_destroy(&attr);
  if (error) { releaseThread(*t); delete t; return -error; }
  int32_t tid;
  while (!(tid = start.tid)) hostCall(SYS_futex, reinterpret_cast<uint64_t>(&start.tid), FUTEX_WAIT_PRIVATE, 0);
  return tid;
}

// A child with a memory of its own. vfork shares the memory, which the callers
// (posix_spawn) only use to pass an error code back; that one is lost here.
int64_t startProcess(GuestState* s, const CloneArgs& a, uint64_t resume) {
  int gate[2] = {-1, -1};
  if (a.flags & CLONE_VFORK && pipe2(gate, O_CLOEXEC)) return -errno;
  pid_t pid = fork();
  if (pid < 0) return -errno;
  if (pid) {
    if (a.flags & CLONE_PARENT_SETTID) *reinterpret_cast<uint32_t*>(a.parentTid) = uint32_t(pid);
    if (gate[0] >= 0) {  // the end closes when the child runs another program or ends
      close(gate[1]);
      char c;
      while (read(gate[0], &c, 1) < 0 && errno == EINTR) {}
      close(gate[0]);
    }
    return pid;
  }
  if (gate[0] >= 0) close(gate[0]);
  if (a.flags & CLONE_CHILD_SETTID) *reinterpret_cast<uint32_t*>(a.childTid) = uint32_t(getpid());
  if (t_thread) {
    t_thread->clearTid = a.flags & CLONE_CHILD_CLEARTID ? reinterpret_cast<uint32_t*>(a.childTid) : nullptr;
    t_thread->locks = nullptr;
  }
  if (!a.stack) return 0;
  s->gpr[G_RSP] = a.stack + a.stackSize;
  s->gpr[G_RAX] = 0;
  monarch_dispatch(s, resume);
  _exit(127);
}

// ---- memory

std::mutex g_memory;
uint64_t g_heapStart = 0, g_heapEnd = 0, g_heapLimit = 0;

uint64_t setBreak(uint64_t want) {
  constexpr uint64_t kReserve = uint64_t(1) << 30;
  std::lock_guard lock(g_memory);
  if (!g_heapStart) {
    void* p = mmap(nullptr, kReserve, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return 0;
    g_heapStart = g_heapEnd = reinterpret_cast<uint64_t>(p);
    g_heapLimit = g_heapStart + kReserve;
  }
  if (want >= g_heapStart && want <= g_heapLimit) {
    if (want < g_heapEnd) {  // memory that comes back must be zero
      uint64_t from = (want + 4095) & ~uint64_t(4095);
      memset(reinterpret_cast<void*>(want), 0, std::min(from, g_heapEnd) - want);
      if (from < g_heapEnd) madvise(reinterpret_cast<void*>(from), g_heapEnd - from, MADV_DONTNEED);
    }
    g_heapEnd = want;
  }
  return g_heapEnd;
}

constexpr uint64_t kDenyWrite = 0x800;  // only the system loader sets it, for the first part of a library

// For a library aligned to more than a page (old linkers used 2 MB) the loader of
// glibc 2.35 and newer first reserves a larger area, puts the library at an aligned
// place inside, goes on with the address that this second call returns, and gives
// back what lies before and after. The library goes next to its ARM code here too,
// so the first of these two calls frees the whole area and the second one nothing.
struct Reservation { uint64_t start, size, before, after; };
thread_local Reservation t_reservation;

int64_t mapMemory(uint64_t addr, uint64_t size, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t offset) {
  flags &= ~uint64_t(0x40);  // MAP_32BIT
  // x86 code is data here: it is read by nobody but the program itself.
  prot &= ~uint64_t(PROT_EXEC);
  Reservation& area = t_reservation;
  const bool reserved = flags & MAP_FIXED && !area.before && addr - area.start < area.size;
  if ((!(flags & MAP_FIXED) || reserved) && flags & kDenyWrite && offset == 0 && int(fd) >= 0) {
    // The ARM code expects its x86 image at one place, right next to itself.
    char name[PATH_MAX], link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", int(fd));
    ssize_t n = readlink(link, name, sizeof name - 1);
    name[std::max<ssize_t>(n, 0)] = 0;
    MonarchModule* m = moduleForFile(int(fd), name);
    if (!m) {
      static std::string last;  // some programs try the same file again and again
      static std::mutex busy;
      std::lock_guard lock(busy);
      if (last != name) fprintf(stderr, "monarch: %s has not been recompiled\n", (last = name).c_str());
      return -ENOEXEC;
    }
    if (size > m->image_size) return -ENOMEM;
    addr = m->base = reinterpret_cast<uint64_t>(m->image);
    addModule(m);
    flags |= MAP_FIXED;
    if (reserved) {
      area.before = addr - area.start;
      area.after = area.start + area.size - ((addr + size + 4095) & ~uint64_t(4095));
    }
  }
  int64_t r = hostCall(SYS_mmap, addr, size, prot, flags, fd, offset);
  if (r > 0 && prot == PROT_NONE && flags & kDenyWrite && flags & MAP_ANONYMOUS && !(flags & MAP_FIXED)) area = {uint64_t(r), size, 0, 0};
  return r;
}

int64_t unmapMemory(uint64_t addr, uint64_t size) {
  Reservation& area = t_reservation;
  if (area.before && addr == area.start && size == area.before) return hostCall(SYS_munmap, area.start, area.size);
  if (area.before && addr == area.start + area.size - area.after && size == area.after) {
    area = {};
    return 0;
  }
  if (addr == area.start && size == area.size) area = {};  // the library could not be loaded
  if (!findModule(addr)) return hostCall(SYS_munmap, addr, size);
  // The place belongs to the ARM library, which stays loaded.
  int64_t r = hostCall(SYS_mmap, addr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, uint64_t(-1), 0);
  return r < 0 ? r : 0;
}

// ---- signals

struct Action { uint64_t handler, flags, restorer, mask; };  // the kernel's layout, equal on both sides
// Repairs of misaligned accesses arrive as SIGBUS, calls that Android forbids as SIGSYS.
constexpr uint64_t kOurs = uint64_t(1) << (SIGBUS - 1) | uint64_t(1) << (SIGSYS - 1), kOnStack = 0x08000000, kInfo = 4, kResetHand = 0x80000000;
Action g_actions[65];
std::mutex g_signals;
int64_t g_mainThread;     // of the program
uint64_t g_keepBlocked;   // see enterProgram()

struct X86Context {  // struct ucontext of x86-64, 968 bytes; registers are not known here and stay zero
  uint64_t flags, link;
  uint64_t stack, stackFlags, stackSize;
  uint64_t reg[23];
  uint64_t fpstate, reserved[8];
  uint64_t mask[16];
  uint64_t fp[64];
};

void onSignal(int sig, siginfo_t* info, void* context) {
  Action a = g_actions[sig];
  Thread* t = t_thread;
  const bool fault = isFault(sig, info);
  if (!t && !fault && a.handler > 1) {  // sent to the process, and a thread of the app around the program got it
    if (hostCall(SYS_rt_tgsigqueueinfo, uint64_t(getpid()), uint64_t(g_mainThread), uint64_t(sig), reinterpret_cast<uint64_t>(info)) < 0)
      hostCall(SYS_tgkill, uint64_t(getpid()), uint64_t(g_mainThread), uint64_t(sig));
    return;
  }
  if (a.handler <= 1 || !t || t->signalDepth >= int(kSignalDepth)) {  // a fault without a handler: end like the original
    if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL) reportFault(sig, info, context);
    signal(sig, SIG_DFL);
    if (!fault) raise(sig);  // a fault happens again by itself
    return;
  }
  int saved = errno;
  // A program that catches its own crash says little about it. Some use faults on purpose, and often: not all of them.
  static std::atomic<int> told = 0;
  if (fault && sig != SIGTRAP && told.fetch_add(1, std::memory_order_relaxed) < 3) reportFault(sig, info, context);
  uint64_t top = reinterpret_cast<uint64_t>(t->signalStacks) + kSignalStack * uint64_t(t->signalDepth + 1);
  if (a.flags & kOnStack && !(t->altStack.ss_flags & SS_DISABLE) && t->signalDepth == 0) top = reinterpret_cast<uint64_t>(t->altStack.ss_sp) + t->altStack.ss_size;
  auto* x = reinterpret_cast<X86Context*>((top - sizeof(X86Context) - sizeof(siginfo_t)) & ~uint64_t(63));
  memset(x, 0, sizeof *x);
  auto* i = reinterpret_cast<siginfo_t*>(x + 1);
  memcpy(i, info, sizeof *i);
  x->fpstate = reinterpret_cast<uint64_t>(x->fp);
  if (a.flags & kResetHand) g_actions[sig].handler = 0;
  uint64_t args[3] = {uint64_t(sig), reinterpret_cast<uint64_t>(i), reinterpret_cast<uint64_t>(x)};
  t->signalDepth++;
  callProgram(a.handler, reinterpret_cast<uint64_t>(x) - 128, 3, args);
  t->signalDepth--;
  errno = saved;
}

// In an Android app SIGSEGV belongs to the Java machine first. The functions of the C
// library respect that (libsigchain), the system call would push it aside. The numbers
// from 32 on are the other way round: the C library keeps the first ones for itself.
int64_t installAction(int sig, const Action& a) {
  if (sig >= 32) return hostCall(SYS_rt_sigaction, uint64_t(sig), reinterpret_cast<uint64_t>(&a), 0, 8);
  struct sigaction s = {};
  s.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(a.handler);  // a union with sa_handler
  s.sa_flags = int(a.flags);
  memcpy(&s.sa_mask, &a.mask, sizeof a.mask);
  return sigaction(sig, &s, nullptr) ? -errno : 0;
}

int64_t setAction(uint64_t sig, uint64_t in, uint64_t out, uint64_t size) {
  if (sig < 1 || sig > 64 || size != 8) return -EINVAL;
  std::lock_guard lock(g_signals);
  Action old = g_actions[sig];
  if (in) {
    Action a;
    memcpy(&a, reinterpret_cast<void*>(in), sizeof a);
    if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
    g_actions[sig] = a;
    if (!(kOurs >> (sig - 1) & 1)) {
      Action k = {a.handler, a.flags & ~uint64_t(0x04000000 /* SA_RESTORER */ | kResetHand), 0, a.mask & ~kOurs};
      if (a.handler > 1) { k.handler = reinterpret_cast<uint64_t>(onSignal); k.flags |= kInfo; k.flags &= ~kOnStack; }
      if (int64_t r = installAction(int(sig), k); r < 0) return r;
    }
  }
  if (out) memcpy(reinterpret_cast<void*>(out), &old, sizeof old);
  return 0;
}

int64_t setMask(uint64_t how, uint64_t in, uint64_t out, uint64_t size) {
  uint64_t mask;
  if (in && size == 8) {
    memcpy(&mask, reinterpret_cast<void*>(in), 8);
    mask &= ~kOurs;
    if (how == SIG_UNBLOCK) mask &= ~g_keepBlocked;
    if (how == SIG_SETMASK) mask |= g_keepBlocked;
    in = reinterpret_cast<uint64_t>(&mask);
  }
  return hostCall(SYS_rt_sigprocmask, how, in, out, size);
}

int64_t waitForSignal(uint64_t in, uint64_t size) {
  uint64_t mask = 0;
  if (size == 8) memcpy(&mask, reinterpret_cast<void*>(in), 8);
  mask = (mask & ~kOurs) | g_keepBlocked;
  return hostCall(SYS_rt_sigsuspend, reinterpret_cast<uint64_t>(&mask), size);
}

int64_t setAltStack(uint64_t in, uint64_t out) {
  Thread* t = t_thread;
  stack_t old = t->altStack;
  if (in) memcpy(&t->altStack, reinterpret_cast<void*>(in), sizeof(stack_t));
  if (out) memcpy(reinterpret_cast<void*>(out), &old, sizeof old);
  return 0;
}

// ---- files

// Four flags of open() have swapped places between the two architectures.
struct FlagPair { uint32_t x86, arm; };
constexpr FlagPair kOpenFlags[] = {{0x4000, 0x10000} /* O_DIRECT */, {0x8000, 0x20000} /* O_LARGEFILE */, {0x10000, 0x4000} /* O_DIRECTORY */, {0x20000, 0x8000} /* O_NOFOLLOW */};
uint64_t openFlags(uint64_t f, bool toArm) {
  uint64_t r = f & ~uint64_t(0x3c000);
  for (auto& p : kOpenFlags) if (f & (toArm ? p.x86 : p.arm)) r |= toArm ? p.arm : p.x86;
  return r;
}

struct X86Stat {
  uint64_t dev, ino, nlink;
  uint32_t mode, uid, gid, pad;
  uint64_t rdev;
  int64_t size, blockSize, blocks;
  uint64_t atime, atimeNs, mtime, mtimeNs, ctime, ctimeNs;
  int64_t unused[3];
};
static_assert(sizeof(X86Stat) == 144);

int64_t fileStatus(int64_t result, const struct stat& st, uint64_t out) {
  if (result < 0) return result;
  X86Stat x{};
  x.dev = st.st_dev; x.ino = st.st_ino; x.nlink = st.st_nlink; x.mode = st.st_mode; x.uid = st.st_uid; x.gid = st.st_gid;
  x.rdev = st.st_rdev; x.size = st.st_size; x.blockSize = st.st_blksize; x.blocks = st.st_blocks;
  x.atime = uint64_t(st.st_atim.tv_sec); x.atimeNs = uint64_t(st.st_atim.tv_nsec);
  x.mtime = uint64_t(st.st_mtim.tv_sec); x.mtimeNs = uint64_t(st.st_mtim.tv_nsec);
  x.ctime = uint64_t(st.st_ctim.tv_sec); x.ctimeNs = uint64_t(st.st_ctim.tv_nsec);
  memcpy(reinterpret_cast<void*>(out), &x, sizeof x);
  return result;
}

bool isGamepad(uint64_t path) { return g_gamepad && path && !strcmp(reinterpret_cast<const char*>(path), g_gamepad->path); }

int64_t statGamepad(uint64_t out) {
  struct stat st{};
  st.st_nlink = 1;
  st.st_mode = S_IFCHR | 0660;
  st.st_rdev = g_gamepad->number;
  return fileStatus(0, st, out);
}

int64_t statAt(int64_t dir, uint64_t path, uint64_t out, uint64_t flags) {
  if (isGamepad(path)) return statGamepad(out);
  struct stat st;
  return fileStatus(hostCall(SYS_newfstatat, uint64_t(dir), path, reinterpret_cast<uint64_t>(&st), flags), st, out);
}

bool isOwnProgram(uint64_t path) {
  auto* p = reinterpret_cast<const char*>(path);
  return p && !strcmp(p, "/proc/self/exe") && !g_program.path.empty();
}
uint64_t realPath(uint64_t path) {
  if (isOwnProgram(path)) return reinterpret_cast<uint64_t>(g_program.path.c_str());
  const char* moved = pathInRoot(reinterpret_cast<const char*>(path));
  return moved ? reinterpret_cast<uint64_t>(moved) : path;
}

// /proc/cpuinfo looks different on ARM. The program gets the processor that monarch_cpuid() and
// monarch_time() describe (runtime.cpp).
int64_t openProcessor() {
  const int fd = int(hostCall(SYS_memfd_create, reinterpret_cast<uint64_t>("cpuinfo"), MFD_CLOEXEC));
  if (fd < 0) return fd;
  const long count = std::max(1l, sysconf(_SC_NPROCESSORS_CONF));
  std::string text;
  for (long i = 0; i < count; i++) {
    char one[800];
    snprintf(one, sizeof one,
             "processor\t: %ld\nvendor_id\t: GenuineIntel\ncpu family\t: 6\nmodel\t\t: 26\nmodel name\t: Monarch Recompiler\nstepping\t: 5\n"
             "cpu MHz\t\t: 1000.000\ncache size\t: 1024 KB\nphysical id\t: 0\nsiblings\t: %ld\ncore id\t\t: %ld\ncpu cores\t: %ld\napicid\t\t: %ld\ninitial apicid\t: %ld\n"
             "fpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: 4\nwp\t\t: yes\n"
             "flags\t\t: fpu tsc cx8 cmov mmx fxsr sse sse2 syscall lm constant_tsc nonstop_tsc pni ssse3 cx16 sse4_1 popcnt lahf_lm\n"
             "bogomips\t: 2000.00\nclflush size\t: 64\ncache_alignment\t: 64\naddress sizes\t: 39 bits physical, 48 bits virtual\n\n",
             i, count, i, count, i, i);
    text += one;
  }
  if (write(fd, text.data(), text.size()) != ssize_t(text.size())) return close(fd), -EIO;
  lseek(fd, 0, SEEK_SET);
  return fd;
}

// The loader of the program asks for a library in one folder after the other, and in this one last.
void lookedInVain(const char* path) {
  constexpr std::string_view last = "/usr/lib/";
  const std::string_view all = path;
  if (!all.starts_with(last)) return;
  const std::string_view name = all.substr(last.size());
  if (name.starts_with("lib") && name.find('/') == name.npos && name.find(".so") != name.npos) g_onMissingLibrary(std::string(name).c_str());
}

int64_t openAt(uint64_t dir, uint64_t path, uint64_t flags, uint64_t mode) {
  if (isGamepad(path)) return g_gamepad->open(int(openFlags(flags, true)));
  if (path && !strcmp(reinterpret_cast<const char*>(path), "/proc/cpuinfo")) return openProcessor();
  int64_t r = hostCall(SYS_openat, dir, realPath(path), openFlags(flags, true), mode);
  if (r == -ENOENT && g_onMissingLibrary) lookedInVain(reinterpret_cast<const char*>(path));
  return r == -EACCES ? steamCall(SYS_openat, dir, path, flags, mode) : r;
}

// Calls with names of files that are the same for the system except for the names. What the program
// changes belongs to it or to Steam (pathInSteam), what it only reads may also be in its system.
constexpr int64_t kNotOfFiles = INT64_MIN;
constexpr uint64_t kHere = uint64_t(AT_FDCWD);
int64_t fileCall(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
  auto own = [](uint64_t path) {
    const char* moved = pathInSteam(reinterpret_cast<const char*>(path));
    return moved ? reinterpret_cast<uint64_t>(moved) : path;
  };
  auto both = [&](uint64_t from, uint64_t to, auto call) {  // there is room for one name only
    const std::string first = from ? reinterpret_cast<const char*>(own(from)) : "";
    return call(from ? reinterpret_cast<uint64_t>(first.c_str()) : 0, own(to));
  };
  auto rename = [&](uint64_t fromDir, uint64_t from, uint64_t toDir, uint64_t to, uint64_t flags) {
    return both(from, to, [&](uint64_t f, uint64_t t) { return flags ? hostCall(SYS_renameat2, fromDir, f, toDir, t, flags) : hostCall(SYS_renameat, fromDir, f, toDir, t); });
  };
  auto link = [&](uint64_t fromDir, uint64_t from, uint64_t toDir, uint64_t to, uint64_t flags) {
    return both(from, to, [&](uint64_t f, uint64_t t) { return hostCall(SYS_linkat, fromDir, f, toDir, t, flags); });
  };
  switch (nr) {
    case x86::creat: return hostCall(SYS_openat, kHere, own(a), O_CREAT | O_WRONLY | O_TRUNC, b);
    case x86::rename: return rename(kHere, a, kHere, b, 0);
    case x86::renameat: return rename(a, b, c, d, 0);
    case x86::renameat2: return rename(a, b, c, d, e);
    case x86::link: return link(kHere, a, kHere, b, 0);
    case x86::linkat: return link(a, b, c, d, e);
    case x86::symlink: return hostCall(SYS_symlinkat, a, kHere, own(b));
    case x86::symlinkat: return hostCall(SYS_symlinkat, a, b, own(c));
    case x86::mkdir: return hostCall(SYS_mkdirat, kHere, own(a), b);
    case x86::mkdirat: return hostCall(SYS_mkdirat, a, own(b), c);
    case x86::mknodat: return hostCall(SYS_mknodat, a, own(b), c, d);
    case x86::rmdir: return hostCall(SYS_unlinkat, kHere, own(a), AT_REMOVEDIR);
    case x86::unlink: return hostCall(SYS_unlinkat, kHere, own(a), 0);
    case x86::unlinkat: return hostCall(SYS_unlinkat, a, own(b), c);
    case x86::chmod: return hostCall(SYS_fchmodat, kHere, own(a), b);
    case x86::fchmodat: return hostCall(SYS_fchmodat, a, own(b), c);
    case x86::chown: return hostCall(SYS_fchownat, kHere, own(a), b, c, 0);
    case x86::lchown: return hostCall(SYS_fchownat, kHere, own(a), b, c, AT_SYMLINK_NOFOLLOW);
    case x86::fchownat: return hostCall(SYS_fchownat, a, own(b), c, d, e);
    case x86::truncate: return hostCall(SYS_truncate, own(a), b);
    case x86::utimensat: return hostCall(SYS_utimensat, a, own(b), c, d);
    case x86::utime: case x86::utimes: {
      timespec times[2];
      if (b) for (int i = 0; i < 2; i++) {
        if (nr == x86::utime) times[i] = {reinterpret_cast<const time_t*>(b)[i], 0};
        else times[i] = {reinterpret_cast<const timeval*>(b)[i].tv_sec, reinterpret_cast<const timeval*>(b)[i].tv_usec * 1000};
      }
      return hostCall(SYS_utimensat, kHere, own(a), b ? reinterpret_cast<uint64_t>(times) : 0, 0);
    }
    case x86::chdir: return hostCall(SYS_chdir, realPath(a));
    case x86::statfs: return hostCall(SYS_statfs, realPath(a), b);
    case x86::faccessat: return hostCall(SYS_faccessat, a, realPath(b), c);
    case x86::faccessat2: return hostCall(long(nr), a, realPath(b), c, d);  // newer calls have one number everywhere
    case x86::inotify_add_watch: return hostCall(SYS_inotify_add_watch, a, realPath(b), c);
    case x86::getxattr: return hostCall(SYS_getxattr, realPath(a), b, c, d);
    case x86::lgetxattr: return hostCall(SYS_lgetxattr, realPath(a), b, c, d);
    case x86::listxattr: return hostCall(SYS_listxattr, realPath(a), b, c);
  }
  return kNotOfFiles;
}

int64_t deviceControl(uint64_t fd, uint64_t request, uint64_t argument) {
  if (g_gamepad && _IOC_TYPE(request) == 'E' && g_gamepad->owns(int(fd))) return g_gamepad->control(uint32_t(request), reinterpret_cast<void*>(argument));
  return hostCall(SYS_ioctl, fd, request, argument);
}

int64_t readLink(int64_t dir, uint64_t path, uint64_t out, uint64_t size) {
  if (!isOwnProgram(path)) return hostCall(SYS_readlinkat, uint64_t(dir), realPath(path), out, size);
  uint64_t n = std::min<uint64_t>(size, g_program.path.size());
  memcpy(reinterpret_cast<void*>(out), g_program.path.data(), n);
  return int64_t(n);
}

int64_t fileControl(uint64_t fd, uint64_t command, uint64_t arg) {
  if (command == F_SETFL) arg = openFlags(arg, true);
  int64_t r = hostCall(SYS_fcntl, fd, command, arg);
  return command == F_GETFL && r >= 0 ? int64_t(openFlags(uint64_t(r), false)) : r;
}

// ---- waiting

struct __attribute__((packed)) X86Event { uint32_t events; uint64_t data; };

int64_t epollControl(uint64_t epoll, uint64_t op, uint64_t fd, uint64_t event) {
  epoll_event e{};
  if (event) {
    X86Event x;
    memcpy(&x, reinterpret_cast<void*>(event), sizeof x);
    e.events = x.events;
    e.data.u64 = x.data;
  }
  return hostCall(SYS_epoll_ctl, epoll, op, fd, event ? reinterpret_cast<uint64_t>(&e) : 0);
}

int64_t epollWait(uint64_t epoll, uint64_t out, uint64_t count, uint64_t timeout, uint64_t mask, uint64_t maskSize) {
  if (int64_t(int32_t(count)) <= 0) return -EINVAL;
  std::vector<epoll_event> events(std::min<uint64_t>(count, 4096));
  int64_t n = hostCall(SYS_epoll_pwait, epoll, reinterpret_cast<uint64_t>(events.data()), events.size(), timeout, mask, maskSize);
  for (int64_t i = 0; i < n; i++) {
    X86Event x{events[size_t(i)].events, events[size_t(i)].data.u64};
    memcpy(reinterpret_cast<void*>(out + uint64_t(i) * sizeof x), &x, sizeof x);
  }
  return n;
}

int64_t pollMs(uint64_t fds, uint64_t count, int32_t ms) {
  timespec t{ms / 1000, ms % 1000 * 1000000L};
  return hostCall(SYS_ppoll, fds, count, ms < 0 ? 0 : reinterpret_cast<uint64_t>(&t), 0, 8);
}

int64_t select(uint64_t n, uint64_t r, uint64_t w, uint64_t x, uint64_t timeout) {
  timespec t{};
  if (timeout) {
    int64_t tv[2];
    memcpy(tv, reinterpret_cast<void*>(timeout), sizeof tv);
    t = {tv[0], tv[1] * 1000};
  }
  int64_t result = hostCall(SYS_pselect6, n, r, w, x, timeout ? reinterpret_cast<uint64_t>(&t) : 0, 0);
  if (timeout) {
    int64_t tv[2] = {t.tv_sec, t.tv_nsec / 1000};
    memcpy(reinterpret_cast<void*>(timeout), tv, sizeof tv);
  }
  return result;
}

int64_t connectTo(uint64_t fd, uint64_t address, uint64_t size) {
  // The place of display :0, as a file or as an abstract name.
  static constexpr std::string_view kDisplay = "/tmp/.X11-unix/X0";
  auto* a = reinterpret_cast<const sockaddr_un*>(address);
  constexpr size_t kPath = offsetof(sockaddr_un, sun_path);
  if (g_connectToDisplay && size > kPath && a->sun_family == AF_UNIX) {
    std::string_view path{a->sun_path, std::min<size_t>(size, sizeof *a) - kPath};
    if (!path[0]) path.remove_prefix(1);
    if (path.substr(0, path.find('\0')) == kDisplay) {
      int ours = g_connectToDisplay();
      if (ours < 0) return -ECONNREFUSED;
      // It takes the place of the socket the program made, with the same flags.
      int64_t flags = hostCall(SYS_fcntl, fd, F_GETFL), kept = hostCall(SYS_fcntl, fd, F_GETFD);
      hostCall(SYS_fcntl, uint64_t(ours), F_SETFL, uint64_t(flags));
      int64_t r = flags < 0 ? flags : hostCall(SYS_dup3, uint64_t(ours), fd, kept & FD_CLOEXEC ? O_CLOEXEC : 0);
      close(ours);
      return r < 0 ? r : 0;
    }
  }
  return steamCall(SYS_connect, fd, address, size, 0);
}

int64_t semaphoreControl(uint64_t id, uint64_t number, uint64_t command, uint64_t argument) {
  if ((command & 0xff) != IPC_STAT) return steamCall(SYS_semctl, id, number, command, argument);
  struct semid_ds own;
  int64_t r = steamCall(SYS_semctl, id, number, command, reinterpret_cast<uint64_t>(&own));
  if (r < 0) return r;
  // x86-64 has a gap behind each time. The rights in front are alike.
  uint64_t out[13] = {};
  memcpy(out, &own.sem_perm, 48);
  out[6] = uint64_t(own.sem_otime);
  out[8] = uint64_t(own.sem_ctime);
  out[10] = own.sem_nsems;
  memcpy(reinterpret_cast<void*>(argument), out, sizeof out);
  return r;
}

int64_t archControl(GuestState* s, uint64_t code, uint64_t address) {
  auto put = [&](uint64_t v) { memcpy(reinterpret_cast<void*>(address), &v, 8); return 0; };
  switch (code) {
    case 0x1001: s->gs_base = address; return 0;
    case 0x1002: s->fs_base = address; return 0;
    case 0x1003: return put(s->fs_base);
    case 0x1004: return put(s->gs_base);
    default: return -EINVAL;
  }
}

int64_t name(uint64_t out) {
  int64_t r = hostCall(SYS_uname, out);
  if (r == 0) strcpy(reinterpret_cast<utsname*>(out)->machine, "x86_64");
  return r;
}

[[noreturn]] void endThread(uint64_t code) {
  Thread* t = t_thread;
  if (t && !t->isMain) monarch_setjmp_resume(t->exitPlace);
  for (;;) hostCall(SYS_exit, code);  // the process goes on while other threads run
}

uint64_t callBridge(uint64_t nr, uint64_t arguments) {
  uint64_t bridge = nr >> 16 & 0xff;
  if (bridge >= kBridgeCount || !g_bridges[bridge]) fail("this monarch-run was built without the bridge to a native library, number", bridge);
  return g_bridges[bridge](uint32_t(nr & 0xffff), reinterpret_cast<const uint64_t*>(arguments));
}

int64_t dispatchCall(GuestState* s, uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
#define SAME(n) case x86::n: return hostCall(SYS_##n, a, b, c, d, e, f);
  switch (nr) {
    // Equal except for the number.
    SAME(read) SAME(write) SAME(close) SAME(lseek) SAME(pread64) SAME(pwrite64) SAME(readv) SAME(writev) SAME(preadv) SAME(pwritev)
    SAME(preadv2) SAME(pwritev2) SAME(sched_yield) SAME(mremap) SAME(msync) SAME(mincore) SAME(madvise)
    SAME(dup) SAME(dup3) SAME(pipe2) SAME(nanosleep) SAME(getitimer) SAME(setitimer) SAME(getpid) SAME(sendfile) SAME(socket)
    SAME(sendto) SAME(recvfrom) SAME(sendmsg) SAME(recvmsg) SAME(sendmmsg) SAME(recvmmsg) SAME(shutdown)
    SAME(getsockname) SAME(getpeername) SAME(socketpair) SAME(setsockopt) SAME(getsockopt) SAME(wait4) SAME(waitid) SAME(kill)
    SAME(flock) SAME(fsync) SAME(fdatasync) SAME(ftruncate) SAME(getcwd)
    SAME(fchdir) SAME(fchmod) SAME(fchown) SAME(umask) SAME(getrlimit) SAME(setrlimit)
    SAME(prlimit64) SAME(getrusage) SAME(sysinfo) SAME(times) SAME(getuid) SAME(getgid) SAME(geteuid) SAME(getegid) SAME(setpgid) SAME(getpgid)
    SAME(getppid) SAME(getsid) SAME(setsid) SAME(getgroups) SAME(getresuid) SAME(getresgid) SAME(rt_sigpending) SAME(rt_sigtimedwait) SAME(rt_sigqueueinfo)
    SAME(fstatfs) SAME(getpriority) SAME(setpriority) SAME(sched_setparam) SAME(sched_getparam) SAME(sched_setscheduler)
    SAME(sched_getscheduler) SAME(sched_get_priority_max) SAME(sched_get_priority_min) SAME(sched_rr_get_interval) SAME(sched_setaffinity)
    SAME(sched_getaffinity) SAME(sched_setattr) SAME(sched_getattr) SAME(mlock) SAME(munlock) SAME(mlockall) SAME(munlockall) SAME(mlock2) SAME(prctl)
    SAME(gettid) SAME(tkill) SAME(getdents64) SAME(restart_syscall) SAME(fadvise64) SAME(timer_create) SAME(timer_settime)
    SAME(timer_gettime) SAME(timer_getoverrun) SAME(timer_delete) SAME(clock_getres) SAME(ioprio_get)
    SAME(ioprio_set) SAME(inotify_init1) SAME(inotify_rm_watch) SAME(pselect6) SAME(ppoll) SAME(splice)
    SAME(tee) SAME(timerfd_create) SAME(timerfd_settime) SAME(timerfd_gettime) SAME(fallocate) SAME(signalfd4) SAME(eventfd2)
    SAME(epoll_create1) SAME(getcpu) SAME(getrandom) SAME(memfd_create) SAME(copy_file_range) SAME(membarrier)
    SAME(fgetxattr) SAME(sync) SAME(syncfs) SAME(readahead) SAME(capget)
#undef SAME
    // The C library reads the clock without entering the kernel. Games ask for the time very often.
    case x86::clock_gettime: return readClock(clockid_t(a), reinterpret_cast<timespec*>(b));
    case x86::gettimeofday: return gettimeofday(reinterpret_cast<timeval*>(a), reinterpret_cast<struct timezone*>(b)) ? -errno : 0;
    case x86::clock_nanosleep: {
      timespec place;
      return hostCall(SYS_clock_nanosleep, a, b, b & TIMER_ABSTIME ? reinterpret_cast<uint64_t>(systemTime(clockid_t(a), reinterpret_cast<const timespec*>(c), place)) : c, d);
    }
    case x86::futex: {  // only this kind waits until a moment, the others for a time
      timespec place;
      if ((b & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET && !(b & FUTEX_CLOCK_REALTIME)) d = reinterpret_cast<uint64_t>(systemTime(CLOCK_MONOTONIC, reinterpret_cast<const timespec*>(d), place));
      return hostCall(SYS_futex, a, b, c, d, e, f);
    }
    // Old calls that ARM64 only has in their newer form.
    case x86::open: return openAt(kHere, a, b, c);
    case x86::statx: return hostCall(SYS_statx, a, realPath(b), c, d, e);
    case x86::ioctl: return deviceControl(a, b, c);
    case x86::connect: return connectTo(a, b, c);
    case x86::openat: return openAt(a, b, c, d);
    case x86::access: return isGamepad(a) ? 0 : hostCall(SYS_faccessat, kHere, realPath(a), b);
    case x86::pipe: return hostCall(SYS_pipe2, a, 0);
    case x86::dup2: return a == b ? (hostCall(SYS_fcntl, a, F_GETFD) < 0 ? -EBADF : int64_t(b)) : hostCall(SYS_dup3, a, b, 0);
    case x86::mknod: return hostCall(SYS_mknodat, kHere, a, b, c);
    case x86::readlink: return readLink(AT_FDCWD, a, b, c);
    case x86::readlinkat: return readLink(int64_t(a), b, c, d);
    case x86::getpgrp: return hostCall(SYS_getpgid, 0);
    case x86::pause: return hostCall(SYS_ppoll, 0, 0, 0, 0, 0);
    case x86::poll: return pollMs(a, b, int32_t(c));
    case x86::select: return select(a, b, c, d, e);
    case x86::epoll_create: return hostCall(SYS_epoll_create1, 0);
    case x86::epoll_wait: return epollWait(a, b, c, d, 0, 8);
    case x86::epoll_pwait: return epollWait(a, b, c, d, e, f);
    case x86::epoll_ctl: return epollControl(a, b, c, d);
    case x86::inotify_init: return hostCall(SYS_inotify_init1, 0);
    case x86::eventfd: return hostCall(SYS_eventfd2, a, 0);
    case x86::signalfd: return hostCall(SYS_signalfd4, a, b, c, 0);
    case x86::time: {
      timespec t;
      clock_gettime(CLOCK_REALTIME, &t);
      if (a) memcpy(reinterpret_cast<void*>(a), &t.tv_sec, 8);
      return t.tv_sec;
    }
    case x86::alarm: {
      int64_t v[4] = {0, 0, int64_t(uint32_t(a)), 0}, old[4] = {};
      hostCall(SYS_setitimer, 0, reinterpret_cast<uint64_t>(v), reinterpret_cast<uint64_t>(old));
      return old[2] + (old[3] ? 1 : 0);
    }
    // Different flags or structures.
    case x86::stat: return statAt(AT_FDCWD, realPath(a), b, 0);
    case x86::lstat: return statAt(AT_FDCWD, a, b, AT_SYMLINK_NOFOLLOW);
    case x86::newfstatat: return statAt(int64_t(a), realPath(b), c, d);
    case x86::fstat: { struct stat st; return fileStatus(hostCall(SYS_fstat, a, reinterpret_cast<uint64_t>(&st)), st, b); }
    case x86::fcntl: return fileControl(a, b, c);
    case x86::uname: return name(a);
    case x86::arch_prctl: return archControl(s, a, b);
    // Memory, threads and signals.
    case x86::bind: return steamCall(SYS_bind, a, b, c, 0);
    case x86::listen: return steamCall(SYS_listen, a, b, 0, 0);
    case x86::accept: return steamCall(SYS_accept4, a, b, c, 0);  // Android forbids the older call
    case x86::accept4: return steamCall(SYS_accept4, a, b, c, d);
    case x86::semget: return steamCall(SYS_semget, a, b, c, 0);
    case x86::semop: return steamCall(SYS_semop, a, b, c, 0);
    case x86::semtimedop: return steamCall(SYS_semtimedop, a, b, c, d);
    case x86::semctl: return semaphoreControl(a, b, c, d);
    case x86::shmget: return sharedMemoryCall(SYS_shmget, a, b, c);
    case x86::shmat: return sharedMemoryCall(SYS_shmat, a, b, c);
    case x86::shmctl: return sharedMemoryCall(SYS_shmctl, a, b, c);
    case x86::shmdt: return sharedMemoryCall(SYS_shmdt, a, 0, 0);
    case x86::brk: return int64_t(setBreak(a));
    case x86::mmap: return mapMemory(a, b, c, d, e, f);
    case x86::munmap: return unmapMemory(a, b);
    case x86::mprotect: return hostCall(SYS_mprotect, a, b, c & ~uint64_t(PROT_EXEC));
    case x86::set_robust_list: return setLocks(a, b);
    case x86::get_robust_list: return getLocks(int64_t(a), b, c);
    case x86::set_tid_address: if (t_thread) t_thread->clearTid = reinterpret_cast<uint32_t*>(a); return hostCall(SYS_gettid);
    case x86::rt_sigaction: return setAction(a, b, c, d);
    case x86::rt_sigprocmask: return setMask(a, b, c, d);
    case x86::rt_sigsuspend: return waitForSignal(a, b);
    case x86::sigaltstack: return setAltStack(a, b);
    case x86::fork: case x86::vfork: return startProcess(s, {SIGCHLD, 0, 0, 0, 0, 0, 0, 0}, 0);
    case x86::execve: return hostCall(SYS_execve, realPath(a), b, c);
    case x86::exit: endThread(a);
    case x86::exit_group:
      writeProfile();
      writeCounts();
      if (g_onExit) g_onExit(int(a));
      if (t_thread) releaseLocks(*t_thread);  // those of other threads only the system can release
      for (;;) hostCall(SYS_exit_group, a);
    case x86::tgkill:
      writeProfile();  // a program that crashed ends itself this way
      return hostCall(SYS_tgkill, a, b, c);
    case x86::rseq: return -ENOSYS;  // glibc then does without it
  }
  if (const int64_t r = fileCall(nr, a, b, c, d, e); r != kNotOfFiles) return r;
  if (nr >= 424 && nr != x86::clone3) return hostCall(long(nr), a, b, c, d, e, f);  // newer calls have one number everywhere
  static std::atomic<bool> reported[512];
  if (nr < 512 && !reported[nr].exchange(true)) fprintf(stderr, "monarch: system call %llu is not supported\n", (unsigned long long)nr);
  return -ENOSYS;
}

}  // namespace

// Android has a thread that waits for SIGQUIT to write down what the app is doing, and
// the signal is blocked everywhere else. A program that unblocked it would get it and end.
void enterProgram() {
  g_mainThread = hostCall(SYS_gettid);
  uint64_t blocked = 0;
  hostCall(SYS_rt_sigprocmask, SIG_BLOCK, 0, reinterpret_cast<uint64_t>(&blocked), 8);
  g_keepBlocked = blocked & uint64_t(1) << (SIGQUIT - 1);
}
}  // namespace monarch_runtime

using namespace monarch_runtime;

extern "C" {

uint64_t monarch_syscall(GuestState* s, uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  if (nr >= kBridgeCalls) return callBridge(nr, a);
  static const bool trace = getenv("MONARCH_TRACE");
  int64_t r = dispatchCall(s, nr, a, b, c, d, e, f);
  if (trace) {
    const bool first = nr == x86::open || nr == x86::stat || nr == x86::lstat || nr == x86::access || nr == x86::unlink || nr == x86::readlink || nr == x86::mkdir || nr == x86::execve;
    const bool second = nr == x86::openat || nr == x86::newfstatat || nr == x86::faccessat || nr == x86::readlinkat;
    const char* path = reinterpret_cast<const char*>(first ? a : second ? b : 0);
    fprintf(stderr, "[%lld] syscall %llu(%llx, %llx, %llx, %llx, %llx, %llx) = %lld %s\n", (long long)hostCall(SYS_gettid), (unsigned long long)nr, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, (unsigned long long)e,
            (unsigned long long)f, (long long)r, path ? path : "");
  }
  return uint64_t(r);
}

uint64_t monarch_clone(GuestState* s, uint64_t resume) {
  CloneArgs a{};
  if (s->gpr[G_RAX] == x86::clone3) memcpy(&a, reinterpret_cast<void*>(s->gpr[G_RDI]), sizeof a);
  else a = {s->gpr[G_RDI], 0, s->gpr[10], s->gpr[G_RDX], 0, s->gpr[G_RSI], 0, s->gpr[8]};
  if (a.flags & CLONE_VM && !(a.flags & CLONE_VFORK)) return uint64_t(startThread(s, a, resume));
  return uint64_t(startProcess(s, a, resume));
}

}  // extern "C"
