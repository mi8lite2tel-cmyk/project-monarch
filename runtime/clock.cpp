// The clock of the program, which stands still while nobody can see it (stopClock).
#include <errno.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <climits>

#include "internal.h"

namespace monarch_runtime {
namespace {

constexpr int64_t kSecond = 1000000000;
std::atomic<uint32_t> g_changes = 0;  // odd: it stands still
std::atomic<int64_t> g_missed = 0;    // how long it has stood still altogether
int64_t g_since;

// Those that count from the start of the system.
bool stops(clockid_t c) { return c == CLOCK_MONOTONIC || c == CLOCK_MONOTONIC_RAW || c == CLOCK_MONOTONIC_COARSE || c == CLOCK_BOOTTIME; }
timespec moved(const timespec& t, int64_t by) {
  const int64_t n = t.tv_nsec + by % kSecond, more = n >= kSecond ? 1 : n < 0 ? -1 : 0;
  return {time_t(t.tv_sec + by / kSecond + more), long(n - more * kSecond)};
}
int64_t now() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * kSecond + t.tv_nsec;
}

}  // namespace

void stopClock(bool stop) {
  const uint32_t changes = g_changes;
  if (stop == bool(changes & 1)) return;
  if (!stop) g_missed += now() - g_since;
  g_changes = changes + 1;
  if (stop) g_since = now();  // now nobody has seen a later time
  else syscall(SYS_futex, &g_changes, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

int64_t readClock(clockid_t clock, timespec* to) {
  if (!stops(clock)) return clock_gettime(clock, to) ? -errno : 0;
  for (;;) {
    const uint32_t changes = g_changes.load(std::memory_order_acquire);
    if (changes & 1) {
      syscall(SYS_futex, &g_changes, FUTEX_WAIT_PRIVATE, changes, nullptr, nullptr, 0);
      continue;
    }
    timespec t;
    if (clock_gettime(clock, &t)) return -errno;
    const int64_t missed = g_missed.load(std::memory_order_acquire);
    if (g_changes.load(std::memory_order_acquire) != changes) continue;
    return *to = missed ? moved(t, -missed) : t, 0;
  }
}

const timespec* systemTime(clockid_t clock, const timespec* at, timespec& place) {
  const int64_t missed = g_missed.load(std::memory_order_acquire);
  return !at || !missed || !stops(clock) ? at : &(place = moved(*at, missed));
}

}  // namespace monarch_runtime
