// The seccomp filter: which calls of a program the host has to see. Everything that is called
// often (futex, read, write, recvmsg, clock_gettime...) passes without a stop.
#include "calls.h"

#include <asm/unistd.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <linux/signal.h>

namespace host {
namespace {

enum Rule : uint8_t {
  kPass,
  kTrap,
  kTrapFourth,
  kTrapFifth,
  kTrapSixth,
  kTrapMask,        // rt_sigprocmask that blocks signals
  kTrapSignal,      // rt_sigaction that changes something, or that asks about SIGSYS
  kTrapSeccomp,     // prctl(PR_SET_SECCOMP)
};

constexpr int kCalls = 512;

Rule ruleOf(int number) {
  switch (number) {
    // File names.
    case __NR_getcwd: case __NR_chdir: case __NR_mknodat: case __NR_mkdirat: case __NR_unlinkat:
    case __NR_symlinkat: case __NR_linkat: case __NR_renameat: case __NR_renameat2: case __NR_statfs:
    case __NR_truncate: case __NR_faccessat: case __NR_fchmodat: case __NR_fchownat: case __NR_openat:
    case __NR_readlinkat: case __NR_newfstatat: case __NR_statx: case __NR_utimensat:
    case __NR_inotify_add_watch: case __NR_setxattr: case __NR_lsetxattr: case __NR_getxattr:
    case __NR_lgetxattr: case __NR_listxattr: case __NR_llistxattr: case __NR_removexattr:
    case __NR_lremovexattr: case __NR_bind: case __NR_connect:
    // Connections, see connections.cpp.
    case __NR_listen: case __NR_accept4:
    // New programs.
    case __NR_execve: case __NR_execveat:
    // clone3() can take the handler of the host away. C libraries go back to clone() without it.
    case __NR_clone3:
    // A filter of the program would catch the calls of the host as well.
    case __NR_seccomp:
    // See calls.cpp.
    case __NR_ptrace:
    // SIGSYS has to stay open in every mask.
    case __NR_rt_sigsuspend:
      return kTrap;
    case __NR_rt_sigprocmask: return kTrapMask;
    case __NR_rt_sigaction: return kTrapSignal;
    case __NR_ppoll: return kTrapFourth;
    case __NR_epoll_pwait: return kTrapFifth;
    case __NR_pselect6: return kTrapSixth;
    case __NR_prctl: return kTrapSeccomp;
    // Android sends what it forbids to the handler on its own: calls.cpp has the answers.
    default: return kPass;
  }
}

struct Code {
  sock_filter data[640];
  uint16_t size = 0;
  void add(uint16_t code, uint32_t k, uint8_t yes = 0, uint8_t no = 0) { data[size++] = {code, yes, no, k}; }
};

constexpr uint16_t kLoad = BPF_LD | BPF_W | BPF_ABS, kEqual = BPF_JMP | BPF_JEQ | BPF_K, kGreater = BPF_JMP | BPF_JGE | BPF_K,
                   kJump = BPF_JMP | BPF_JA, kReturn = BPF_RET | BPF_K;
constexpr uint32_t kToTrap = 0xffffff;  // a jump whose way is not known yet

uint32_t argument(int i) { return static_cast<uint32_t>(offsetof(seccomp_data, args) + 8ul * static_cast<unsigned>(i)); }

void leaf(Code& code, Rule rule) {
  auto trapIfSet = [&](int i) {
    code.add(kLoad, argument(i));
    code.add(kEqual, 0, 0, 2);
    code.add(kLoad, argument(i) + 4);
    code.add(kEqual, 0, 1, 0);
    code.add(kJump, kToTrap);
    code.add(kReturn, SECCOMP_RET_ALLOW);
  };
  switch (rule) {
    case kPass: return code.add(kReturn, SECCOMP_RET_ALLOW);
    case kTrap: return code.add(kJump, kToTrap);
    case kTrapFourth: return trapIfSet(3);
    case kTrapFifth: return trapIfSet(4);
    case kTrapSixth: return trapIfSet(5);
    case kTrapMask:
      code.add(kLoad, argument(0));
      code.add(kEqual, SIG_UNBLOCK, 0, 1);
      code.add(kReturn, SECCOMP_RET_ALLOW);
      return trapIfSet(1);
    case kTrapSignal:
      code.add(kLoad, argument(0));
      code.add(kEqual, SIGSYS, 0, 1);
      code.add(kJump, kToTrap);
      return trapIfSet(1);
    case kTrapSeccomp:
      code.add(kLoad, argument(0));
      code.add(kEqual, PR_SET_SECCOMP, 0, 1);
      code.add(kJump, kToTrap);
      return code.add(kReturn, SECCOMP_RET_ALLOW);
  }
}

// A binary search over the ranges of numbers with the same rule.
struct Range { int start; Rule rule; };
void search(Code& code, const Range* ranges, int n) {
  if (n == 1) return leaf(code, ranges[0].rule);
  const int half = n / 2;
  code.add(kGreater, static_cast<uint32_t>(ranges[half].start), 0, 1);
  const uint16_t jump = code.size;
  code.add(kJump, 0);
  search(code, ranges, half);
  code.data[jump].k = static_cast<uint32_t>(code.size - jump - 1);
  search(code, ranges + half, n - half);
}

}  // namespace

long installFilter() {
  Range ranges[128];
  int n = 0;
  for (int i = 0; i < kCalls; ++i)
    if (const Rule rule = ruleOf(i); n == 0 || ranges[n - 1].rule != rule) ranges[n++] = {i, rule};
  Code code;
  code.add(kLoad, offsetof(seccomp_data, nr));
  search(code, ranges, n);
  // The kernel gives the address behind the svc.
  const uint64_t own = reinterpret_cast<uint64_t>(monarchHostCallEnd);
  const uint16_t trap = code.size;
  code.add(kLoad, offsetof(seccomp_data, instruction_pointer));
  code.add(kEqual, static_cast<uint32_t>(own), 0, 3);
  code.add(kLoad, offsetof(seccomp_data, instruction_pointer) + 4);
  code.add(kEqual, static_cast<uint32_t>(own >> 32), 0, 1);
  code.add(kReturn, SECCOMP_RET_ALLOW);
  code.add(kReturn, SECCOMP_RET_TRAP);
  for (uint16_t i = 0; i < trap; ++i)
    if (code.data[i].code == kJump && code.data[i].k == kToTrap) code.data[i].k = static_cast<uint32_t>(trap - i - 1);

  if (const long error = call(__NR_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0); failed(error)) return error;
  const sock_fprog program{code.size, code.data};
  return call(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &program);
}

}  // namespace host
