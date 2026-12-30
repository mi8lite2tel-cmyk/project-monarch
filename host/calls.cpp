// The handler of SIGSYS: the calls that filter.cpp sends here and those that Android forbids.
// It holds no locks (but see systemv.cpp) and keeps nothing on the way, so a signal may interrupt it anywhere, and it
// needs little stack, because a program may call from the small stack of a signal handler.
#include "calls.h"
#include "connections.h"
#include "paths.h"
#include "systemv.h"

#include <asm/sigcontext.h>
#include <asm/unistd.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/signal.h>
#include <asm/ucontext.h>
#include <linux/socket.h>
#include <asm/stat.h>
#include <asm/statfs.h>
#include <linux/stat.h>
#include <linux/un.h>

namespace host {
namespace {

// What the kernel takes in rt_sigaction.
struct Action {
  void (*handler)(int, siginfo_t*, void*);
  unsigned long flags;
  void* restorer;
  uint64_t mask;
};
constexpr uint64_t kOurs = 1ull << (SIGSYS - 1);

Action g_programAction;  // what the program wants to happen on SIGSYS; only told back to it

// glibc's get_robust_list() finds the list of a thread. Android forbids both calls, and glibc does
// without the kernel then. But a program that asks for the address gets it from here.
struct RobustList { int thread; void* head; size_t size; };
RobustList g_robustLists[4096];

long setRobustList(void* head, size_t size) {
  const int thread = static_cast<int>(call(__NR_gettid));
  RobustList& list = g_robustLists[thread % 4096];
  __atomic_store_n(&list.thread, 0, __ATOMIC_RELEASE);
  list.head = head;
  list.size = size;
  __atomic_store_n(&list.thread, thread, __ATOMIC_RELEASE);
  return 0;
}
long getRobustList(int thread, void** head, size_t* size) {
  if (thread == 0) thread = static_cast<int>(call(__NR_gettid));
  if (thread < 0) return -EINVAL;
  const RobustList& list = g_robustLists[thread % 4096];
  if (__atomic_load_n(&list.thread, __ATOMIC_ACQUIRE) != thread) return -ESRCH;
  *head = list.head;
  *size = list.size;
  return 0;
}

// A call with one file name among its arguments.
[[gnu::noinline]] long withPath(long number, unsigned long* a, int which) {
  Text<kPath> name;
  const char* path = realPath(reinterpret_cast<const char*>(a[which]), name);
  if (a[which] && !path) return -ENAMETOOLONG;
  unsigned long b[6];
  for (int i = 0; i < 6; ++i) b[i] = a[i];
  b[which] = reinterpret_cast<unsigned long>(path);
  return call(number, b[0], b[1], b[2], b[3], b[4], b[5]);
}

// glibc makes shared memory only in a folder that is a tmpfs. In an app it lies on the flash.
long fileSystem(unsigned long* a) {
  const long result = withPath(__NR_statfs, a, 0);
  const char* path = reinterpret_cast<const char*>(a[0]);
  if (result == 0 && startsWith(path, "/dev/shm") && (!path[8] || path[8] == '/')) reinterpret_cast<statfs*>(a[1])->f_type = 0x01021994;  // TMPFS_MAGIC
  return result;
}

// Android's rules for app folders have no hard links. Programs use them to give a finished file its
// name, and glibc does that with semaphores that it has in memory already. So the new name gets the
// file itself, and a link stays behind at the old one. Only removing the new name shows it.
[[gnu::noinline]] long moveAndLink(long fromFolder, const char* from, long toFolder, const char* to) {
  struct stat info;
  if (const long e = call(__NR_newfstatat, fromFolder, from, &info, AT_SYMLINK_NOFOLLOW); failed(e)) return e;
  Text<kPath> target;
  if (S_ISLNK(info.st_mode)) {
    const long n = call(__NR_readlinkat, fromFolder, from, target.data, sizeof target.data - 1);
    if (failed(n)) return n;
    target.data[n] = 0;
    return call(__NR_symlinkat, target.data, toFolder, to);
  }
  if (!S_ISREG(info.st_mode)) return -EPERM;
  if (*to != '/') {
    Text<64> folder;
    if (toFolder == AT_FDCWD) folder.add("/proc/self/cwd");
    else folder.add("/proc/self/fd/").number(static_cast<unsigned long>(toFolder));
    const long n = call(__NR_readlinkat, AT_FDCWD, folder.data, target.data, sizeof target.data - 1);
    if (failed(n)) return n;
    target.data[target.size = static_cast<size_t>(n)] = 0;
    target.add("/");
  }
  if (!target.add(to).good) return -ENAMETOOLONG;
  if (const long e = call(__NR_renameat2, fromFolder, from, toFolder, to, 1 /* RENAME_NOREPLACE */); failed(e)) return e;
  return call(__NR_symlinkat, target.data, fromFolder, from);
}

[[gnu::noinline]] long withTwoPaths(long number, unsigned long* a) {
  Text<kPath> from, to;
  const char* first = realPath(reinterpret_cast<const char*>(a[1]), from);
  const char* second = realPath(reinterpret_cast<const char*>(a[3]), to);
  if (!first || !second) return -ENAMETOOLONG;
  const long result = call(number, a[0], first, a[2], second, a[4]);
  if (number == __NR_linkat && (result == -EACCES || result == -EPERM) && a[4] == 0)
    return moveAndLink(static_cast<int>(a[0]), first, static_cast<int>(a[2]), second);
  return result;
}

[[gnu::noinline]] long makeLink(const char* target, long folder, const char* path) {
  Text<kPath> name, realTarget;
  const char* to = realPath(target, realTarget);
  const char* real = realPath(path, name);
  if (!to || !real) return -ENAMETOOLONG;
  return call(__NR_symlinkat, to, folder, real);
}

[[gnu::noinline]] long currentFolder(char* to, size_t size) {
  char name[kPath];
  const long n = call(__NR_getcwd, name, sizeof name);
  if (failed(n)) return n;
  const char* path = programPath(name);
  const size_t needed = length(path) + 1;
  if (needed > size) return -ERANGE;
  for (size_t i = 0; i < needed; ++i) to[i] = path[i];
  return static_cast<long>(needed);
}

// bind() and connect(): sockets with a file name.
[[gnu::noinline]] long withAddress(long number, long socket, const void* address, size_t size) {
  const auto* given = static_cast<const sockaddr_un*>(address);
  constexpr size_t kHead = offsetof(sockaddr_un, sun_path);
  if (!address || size <= kHead || size > sizeof(sockaddr_un) || given->sun_family != 1 /* AF_UNIX */ || !given->sun_path[0])
    return call(number, socket, address, size);
  char path[sizeof given->sun_path + 1];
  size_t n = 0;
  for (; n < size - kHead && given->sun_path[n]; ++n) path[n] = given->sun_path[n];
  path[n] = 0;
  Text<kPath> name;
  const char* real = realPath(path, name);
  if (!real) return -ENAMETOOLONG;
  sockaddr_un own;
  own.sun_family = 1;
  Text<sizeof own.sun_path> text;
  long folder = -1;
  if (!text.add(real).good) {
    // An address has room for 107 characters. A name through an open folder is short.
    const char* last = baseName(real);
    Text<kPath> rest;
    rest.add(real, static_cast<size_t>(last - real));
    folder = call(__NR_openat, AT_FDCWD, rest.data, O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
    if (failed(folder)) return folder;
    text = {};
    if (!text.add("/proc/self/fd/").number(static_cast<unsigned long>(folder)).add("/").add(last).good) {
      call(__NR_close, folder);
      return -ENAMETOOLONG;
    }
  }
  for (size_t i = 0; i <= text.size; ++i) own.sun_path[i] = text.data[i];
  const long result = call(number, socket, &own, kHead + text.size + 1);
  if (folder >= 0) call(__NR_close, folder);
  return result;
}

long signalAction(int signal, const Action* action, Action* old, size_t size) {
  if (size != sizeof(uint64_t)) return -EINVAL;
  if (signal == SIGSYS) {
    const Action before = g_programAction;
    if (action) g_programAction = *action;
    if (old) *old = before;
    return 0;
  }
  if (!action) return call(__NR_rt_sigaction, signal, 0, old, size);
  Action own = *action;
  own.mask &= ~kOurs;
  return call(__NR_rt_sigaction, signal, &own, old, size);
}

// The mask of the thread comes into force when the handler returns.
long signalMask(int how, const uint64_t* set, uint64_t* old, size_t size, uint64_t& mask) {
  if (size != sizeof(uint64_t)) return -EINVAL;
  const uint64_t before = mask;
  if (set) {
    const uint64_t bits = *set;
    switch (how) {
      case SIG_BLOCK: mask |= bits; break;
      case SIG_UNBLOCK: mask &= ~bits; break;
      case SIG_SETMASK: mask = bits; break;
      default: return -EINVAL;
    }
    mask &= ~kOurs;
  }
  if (old) *old = before;
  return 0;
}

long withMask(long number, unsigned long* a, int which) {
  uint64_t mask = *reinterpret_cast<const uint64_t*>(a[which]) & ~kOurs;
  unsigned long b[6];
  for (int i = 0; i < 6; ++i) b[i] = a[i];
  b[which] = reinterpret_cast<unsigned long>(&mask);
  return call(number, b[0], b[1], b[2], b[3], b[4], b[5]);
}

long select(unsigned long* a) {
  struct Mask { const uint64_t* set; size_t size; } mask = *reinterpret_cast<const Mask*>(a[5]);
  uint64_t bits = 0;
  if (mask.set) {
    bits = *mask.set & ~kOurs;
    mask.set = &bits;
  }
  return call(__NR_pselect6, a[0], a[1], a[2], a[3], a[4], &mask);
}

[[gnu::noinline]] long executeAt(long folder, const char* path, char* const* arguments, char* const* environment, long flags) {
  if (*path == '/' || folder == AT_FDCWD) return flags & ~AT_EMPTY_PATH ? -EINVAL : execute(path, arguments, environment);
  if (flags & ~AT_EMPTY_PATH) return -EINVAL;
  Text<64> link;
  link.add("/proc/self/fd/").number(static_cast<unsigned long>(folder));
  char name[kPath];
  const long n = readLink(AT_FDCWD, link.data, name, sizeof name - 1);
  if (failed(n)) return -EBADF;
  Text<kPath> file;
  file.add(name, static_cast<size_t>(n));
  if (*path) file.add("/").add(path);
  return file.good ? execute(file.data, arguments, environment) : -ENAMETOOLONG;
}

long answer(long number, unsigned long* a, uint64_t& mask) {
  auto text = [&](int i) { return reinterpret_cast<const char*>(a[i]); };
  switch (number) {
    case __NR_openat: {
      const long file = withPath(number, a, 1);
      if (file != -EACCES) return file;
      const long made = openConnections(text(1));
      return made == -ENOENT ? file : made;
    }
    case __NR_faccessat: case __NR_newfstatat: case __NR_statx: case __NR_mkdirat:
    case __NR_mknodat: case __NR_unlinkat: case __NR_fchmodat: case __NR_fchownat: case __NR_utimensat:
    case __NR_inotify_add_watch:
      return withPath(number, a, 1);
    case __NR_chdir: case __NR_truncate: case __NR_setxattr: case __NR_lsetxattr:
    case __NR_getxattr: case __NR_lgetxattr: case __NR_listxattr: case __NR_llistxattr:
    case __NR_removexattr: case __NR_lremovexattr:
      return withPath(number, a, 0);
    case __NR_statfs: return fileSystem(a);
    case __NR_renameat: case __NR_renameat2: case __NR_linkat: return withTwoPaths(number, a);
    case __NR_symlinkat: return makeLink(text(0), static_cast<long>(a[1]), text(2));
    case __NR_readlinkat:
      return static_cast<int>(a[3]) <= 0 ? -EINVAL : readLink(static_cast<int>(a[0]), text(1), reinterpret_cast<char*>(a[2]), a[3]);
    case __NR_getcwd: return currentFolder(reinterpret_cast<char*>(a[0]), a[1]);
    case __NR_bind: case __NR_connect: {
      const long result = withAddress(number, static_cast<long>(a[0]), text(1), static_cast<unsigned>(a[2]));
      if (number == __NR_connect && (!failed(result) || result == -EINPROGRESS)) rememberSocket(static_cast<long>(a[0]));
      return result;
    }
    case __NR_listen: {
      const long result = call(number, a[0], a[1]);
      if (!failed(result)) rememberSocket(static_cast<long>(a[0]));
      return result;
    }
    case __NR_accept: case __NR_accept4: {  // Android forbids the first one
      const long client = call(__NR_accept4, a[0], a[1], a[2], number == __NR_accept ? 0 : a[3]);
      if (!failed(client)) rememberSocket(client);
      return client;
    }

    case __NR_execve:
      return execute(text(0), reinterpret_cast<char* const*>(a[1]), reinterpret_cast<char* const*>(a[2]));
    case __NR_execveat:
      return executeAt(static_cast<int>(a[0]), text(1), reinterpret_cast<char* const*>(a[2]), reinterpret_cast<char* const*>(a[3]), static_cast<long>(a[4]));

    case __NR_rt_sigaction:
      return signalAction(static_cast<int>(a[0]), reinterpret_cast<const Action*>(a[1]), reinterpret_cast<Action*>(a[2]), a[3]);
    case __NR_rt_sigprocmask:
      return signalMask(static_cast<int>(a[0]), reinterpret_cast<const uint64_t*>(a[1]), reinterpret_cast<uint64_t*>(a[2]), a[3], mask);
    case __NR_rt_sigsuspend: return withMask(number, a, 0);
    case __NR_ppoll: return withMask(number, a, 3);
    case __NR_epoll_pwait: case 441 /* epoll_pwait2 */: return withMask(number, a, 4);
    case __NR_pselect6: return select(a);
    case __NR_prctl: case __NR_seccomp: return -EINVAL;
    // Crash reporters stop their program with it to look at the memory. If a SIGSYS is on its way at
    // that moment they take it for their own stop: the call gets lost and the program stands still.
    case __NR_ptrace: return -EPERM;

    // From here on what Android forbids to apps.
    case __NR_set_robust_list: return setRobustList(reinterpret_cast<void*>(a[0]), a[1]);
    case __NR_get_robust_list:
      return getRobustList(static_cast<int>(a[0]), reinterpret_cast<void**>(a[1]), reinterpret_cast<size_t*>(a[2]));
    case __NR_semget: return semaphoreGet(static_cast<int>(a[0]), static_cast<int>(a[1]), static_cast<int>(a[2]));
    case __NR_semop: case __NR_semtimedop:
      return semaphoreOperate(static_cast<int>(a[0]), reinterpret_cast<const sembuf*>(a[1]), a[2],
                              number == __NR_semop ? nullptr : reinterpret_cast<const timespec*>(a[3]));
    case __NR_semctl: return semaphoreControl(static_cast<int>(a[0]), static_cast<int>(a[1]), static_cast<int>(a[2]), a[3]);
    case __NR_shmget: return memoryGet(static_cast<int>(a[0]), a[1], static_cast<int>(a[2]));
    case __NR_shmat: return memoryAttach(static_cast<int>(a[0]), reinterpret_cast<const void*>(a[1]), static_cast<int>(a[2]));
    case __NR_shmdt: return memoryDetach(reinterpret_cast<const void*>(a[0]));
    case __NR_shmctl: return memoryControl(static_cast<int>(a[0]), static_cast<int>(a[1]), reinterpret_cast<void*>(a[2]));
    case __NR_setuid: case __NR_setfsuid: return a[0] == static_cast<unsigned long>(call(__NR_getuid)) ? 0 : -EPERM;
    case __NR_setgid: case __NR_setfsgid: return a[0] == static_cast<unsigned long>(call(__NR_getgid)) ? 0 : -EPERM;
    case __NR_setreuid: return call(__NR_setresuid, a[0], a[1], -1);
    case __NR_setregid: return call(__NR_setresgid, a[0], a[1], -1);
    case __NR_setgroups: case __NR_mount: case __NR_umount2: case __NR_chroot: case __NR_syslog:
    case __NR_settimeofday: case __NR_clock_settime: case __NR_adjtimex: case __NR_clock_adjtime:
    case __NR_sethostname: case __NR_setdomainname: case __NR_reboot:
      return -EPERM;
    default: return -ENOSYS;  // libraries know that from old kernels
  }
}

#ifdef MONARCH_TRACE
// For the search of errors: every call that came here, with its file name and result.
void trace(long number, const unsigned long* a, long result) {
  Text<600> text;
  text.add("[").number(static_cast<unsigned long>(call(__NR_gettid))).add("] ").number(static_cast<unsigned long>(number));
  auto name = [&](int i) {
    const char* path = reinterpret_cast<const char*>(a[i]);
    size_t n = 0;
    while (path && n < 200 && path[n]) ++n;
    text.add(" ").add(path ? path : "(null)", path ? n : 6);
  };
  switch (number) {
    case __NR_openat: case __NR_faccessat: case __NR_newfstatat: case __NR_statx: case __NR_mkdirat: case __NR_mknodat:
    case __NR_unlinkat: case __NR_readlinkat: name(1); break;
    case __NR_execve: case __NR_chdir: case __NR_statfs: name(0); break;
    case __NR_linkat: case __NR_renameat: case __NR_renameat2: name(1); name(3); break;
    case __NR_symlinkat: name(0); name(2); break;
    case __NR_connect: case __NR_bind:
      if (const auto* address = reinterpret_cast<const sockaddr_un*>(a[1]); address && address->sun_family == 1) text.add(" ").add(address->sun_path);
      break;
    case __NR_rt_sigprocmask: case __NR_rt_sigaction: return;
    default: for (int i = 0; i < 6; ++i) text.add(" ").number(a[i]);
  }
  text.add(" = ");
  if (failed(result)) text.add("-");
  text.number(static_cast<unsigned long>(failed(result) ? -result : result)).add("\n");
  call(__NR_write, 2, text.data, text.size);
}
#endif

void handler(int, siginfo_t* info, void* context) {
  if (info->si_code != 1 /* SYS_SECCOMP */) return;
  auto& state = static_cast<ucontext*>(context)->uc_mcontext;
  auto* a = reinterpret_cast<unsigned long*>(state.regs);
  unsigned long arguments[6] = {a[0], a[1], a[2], a[3], a[4], a[5]};
  uint64_t& mask = *reinterpret_cast<uint64_t*>(&static_cast<ucontext*>(context)->uc_sigmask);
  const long result = answer(info->si_syscall, arguments, mask);
#ifdef MONARCH_TRACE
  trace(info->si_syscall, arguments, result);
#endif
  a[0] = static_cast<unsigned long>(result);
}

}  // namespace

void catchCalls() {
  // Not on the signal stack of the program, and open for the calls of nested signal handlers.
  const Action action{handler, SA_SIGINFO | SA_NODEFER | SA_RESTART, nullptr, 0};
  call(__NR_rt_sigaction, SIGSYS, &action, 0, sizeof action.mask);
  call(__NR_rt_sigprocmask, SIG_UNBLOCK, &kOurs, 0, sizeof kOurs);
}

}  // namespace host
