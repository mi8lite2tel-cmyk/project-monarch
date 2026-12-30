// Everything lies in one file that every process of the app maps. A change of a set happens under its
// lock; who has to wait sleeps on a counter of the changes.
//
// The kernel takes back what a process did with SEM_UNDO when that process ends. Nothing tells the
// host about a killed process, so whoever has to wait looks from time to time if those that still
// owe something are alive.
#include "systemv.h"
#include "paths.h"

#include <asm/unistd.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/futex.h>
#include <linux/mman.h>
#include <linux/sem.h>
#include <linux/shm.h>
#include <linux/signal.h>
#include <linux/time.h>

namespace host {
namespace {

constexpr int kSets = 1024, kInSet = 16, kOwing = 6, kSegments = 4096;

struct Owed { int process, value; };
struct Semaphore {
  int value, process, waitUp, waitZero;
  Owed owed[kOwing];
};
struct Set {
  uint32_t lock;     // the thread that has it
  uint32_t changes;  // a futex
  int waiting;
  int used, key, count, generation;
  unsigned mode, user, group;
  long operated, changed;
  Semaphore semaphores[kInSet];
};
// Shared memory: the bytes are in a file of their own, "/dev/shm/monarch-<id>".
struct Segment {
  int used, key, generation, process;
  unsigned mode, user, group;
  long size, changed;
};
struct Table {
  uint32_t lock;  // for finding and making sets, and for the segments
  Set sets[kSets];
  Segment segments[kSegments];
};
Table* g_table;

Table* table() {
  if (Table* t = __atomic_load_n(&g_table, __ATOMIC_ACQUIRE)) return t;
  Text<kPath> name;
  const char* path = realPath("/dev/shm/monarch-systemv", name);
  const long file = call(__NR_openat, AT_FDCWD, path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (failed(file)) return nullptr;
  call(__NR_ftruncate, file, sizeof(Table));
  const long room = call(__NR_mmap, 0, sizeof(Table), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
  call(__NR_close, file);
  if (failed(room)) return nullptr;
  Table* expected = nullptr;
  if (!__atomic_compare_exchange_n(&g_table, &expected, reinterpret_cast<Table*>(room), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    call(__NR_munmap, room, sizeof(Table));
    return expected;
  }
  return g_table;
}

long now() {
  timespec t;
  call(__NR_clock_gettime, 0 /* CLOCK_REALTIME */, &t);
  return t.tv_sec;
}
bool alive(int process) { return call(__NR_kill, process, 0) != -ESRCH; }

// Holds a lock with all signals off: a handler that wants the same lock would wait for ever.
class Locked {
 public:
  explicit Locked(uint32_t& lock) : m_lock(lock) {
    const uint64_t all = ~0ull;
    call(__NR_rt_sigprocmask, SIG_BLOCK, &all, &m_mask, sizeof all);
    const auto self = static_cast<uint32_t>(call(__NR_gettid));
    for (int tries = 1;; ++tries) {
      uint32_t owner = 0;
      if (__atomic_compare_exchange_n(&m_lock, &owner, self, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
      // It is held for some hundred instructions only. An owner that is gone was killed there.
      if (tries % 64 == 0 && !alive(static_cast<int>(owner)) &&
          __atomic_compare_exchange_n(&m_lock, &owner, self, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
      if (tries > 16) {
        const timespec pause{0, 50000};
        call(__NR_nanosleep, &pause, 0);
      } else {
        call(__NR_sched_yield);
      }
    }
  }
  ~Locked() {
    __atomic_store_n(&m_lock, 0, __ATOMIC_RELEASE);
    call(__NR_rt_sigprocmask, SIG_SETMASK, &m_mask, 0, sizeof m_mask);
  }
  Locked(const Locked&) = delete;

 private:
  uint32_t& m_lock;
  uint64_t m_mask;
};

Set* find(int id) {
  Table* t = table();
  return t && id >= 0 ? &t->sets[id % kSets] : nullptr;
}
bool right(const Set& set, int id) { return set.used && set.generation == id / kSets; }

void changed(Set& set) {
  __atomic_add_fetch(&set.changes, 1, __ATOMIC_RELEASE);
  if (set.waiting > 0) call(__NR_futex, &set.changes, FUTEX_WAKE, 1 << 30);
}

void owe(Semaphore& s, int process, int value) {
  Owed* place = nullptr;
  for (Owed& o : s.owed)
    if (o.process == process) place = &o;
  for (Owed& o : s.owed)
    if (!place && !o.process) place = &o;
  if (!place) return;  // too many processes at once: this one's debt gets lost
  place->process = process;
  place->value -= value;
  if (!place->value) place->process = 0;
}

bool collect(Set& set) {
  bool any = false;
  for (int i = 0; i < set.count; ++i)
    for (Owed& o : set.semaphores[i].owed)
      if (o.process && !alive(o.process)) {
        int& value = set.semaphores[i].value;
        value = value + o.value < 0 ? 0 : value + o.value;
        o = {};
        any = true;
      }
  if (any) changed(set);
  return any;
}

// All or nothing. 1: some operation has to wait, `blocked` says which.
long attempt(Set& set, const sembuf* operations, size_t count, int process, size_t& blocked) {
  int before[kInSet];
  for (int i = 0; i < set.count; ++i) before[i] = set.semaphores[i].value;
  long result = 0;
  for (size_t i = 0; i < count && !result; ++i) {
    const sembuf& o = operations[i];
    if (o.sem_num >= set.count) { result = -EFBIG; break; }
    int& value = set.semaphores[o.sem_num].value;
    if (o.sem_op == 0 ? value != 0 : value + o.sem_op < 0) {
      result = o.sem_flg & IPC_NOWAIT ? -EAGAIN : 1;
      blocked = i;
    } else if (value + o.sem_op > 32767) {
      result = -ERANGE;
    } else {
      value += o.sem_op;
    }
  }
  if (result) {
    for (int i = 0; i < set.count; ++i) set.semaphores[i].value = before[i];
    return result;
  }
  bool any = false;
  for (size_t i = 0; i < count; ++i) {
    Semaphore& s = set.semaphores[operations[i].sem_num];
    s.process = process;
    any |= operations[i].sem_op != 0;
    if (operations[i].sem_flg & SEM_UNDO && operations[i].sem_op) owe(s, process, operations[i].sem_op);
  }
  set.operated = now();
  if (any) changed(set);
  return 0;
}

}  // namespace

long semaphoreGet(int key, int count, int flags) {
  Table* t = table();
  if (!t) return -ENOSYS;
  if (count < 0 || count > kInSet) return -EINVAL;
  Locked lock(t->lock);
  int place = -1;
  for (int i = 0; i < kSets; ++i) {
    Set& set = t->sets[i];
    if (!set.used) {
      if (place < 0) place = i;
    } else if (key != IPC_PRIVATE && set.key == key) {
      if (flags & IPC_CREAT && flags & IPC_EXCL) return -EEXIST;
      return count > set.count ? -EINVAL : set.generation * kSets + i;
    }
  }
  if (key != IPC_PRIVATE && !(flags & IPC_CREAT)) return -ENOENT;
  if (count == 0) return -EINVAL;
  if (place < 0) return -ENOSPC;
  Set& set = t->sets[place];
  Locked own(set.lock);
  for (Semaphore& s : set.semaphores) s = {};
  set.key = key;
  set.count = count;
  set.mode = static_cast<unsigned>(flags) & 0777;
  set.user = static_cast<unsigned>(call(__NR_getuid));
  set.group = static_cast<unsigned>(call(__NR_getgid));
  set.operated = 0;
  set.changed = now();
  set.used = 1;
  return set.generation * kSets + place;
}

long semaphoreOperate(int id, const sembuf* operations, size_t count, const timespec* timeout) {
  Set* set = find(id);
  if (!set || count == 0) return -EINVAL;
  if (count > 64) return -E2BIG;
  const int process = static_cast<int>(call(__NR_getpid));
  timespec end{};
  if (timeout) {
    if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000) return -EINVAL;
    call(__NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, &end);
    end.tv_sec += timeout->tv_sec;
    end.tv_nsec += timeout->tv_nsec;
    if (end.tv_nsec >= 1000000000) end.tv_nsec -= 1000000000, ++end.tv_sec;
  }
  size_t blocked = 0;
  auto wait = [&](int n) {
    const sembuf& o = operations[blocked];
    set->waiting += n;
    (o.sem_op ? set->semaphores[o.sem_num].waitUp : set->semaphores[o.sem_num].waitZero) += n;
  };
  bool waited = false;
  for (;;) {
    uint32_t seen;
    {
      Locked lock(set->lock);
      if (!right(*set, id)) return waited ? -EIDRM : -EINVAL;
      if (waited) wait(-1);
      long result = attempt(*set, operations, count, process, blocked);
      if (result == 1 && collect(*set)) result = attempt(*set, operations, count, process, blocked);
      if (result != 1) return result;
      wait(1);
      waited = true;
      seen = __atomic_load_n(&set->changes, __ATOMIC_ACQUIRE);
    }
    timespec pause{1, 0}, t;
    bool last = false;
    if (timeout) {
      call(__NR_clock_gettime, 1, &t);
      long left = (end.tv_sec - t.tv_sec) * 1000000000 + end.tv_nsec - t.tv_nsec;
      if (left < 1000000000) {
        last = true;
        pause = {0, left > 0 ? left : 0};
      }
    }
    const long result = call(__NR_futex, &set->changes, FUTEX_WAIT, seen, &pause);
    if (result == -EINTR || (last && result == -ETIMEDOUT)) {
      Locked lock(set->lock);
      if (!right(*set, id)) return -EIDRM;
      wait(-1);
      return result == -EINTR ? -EINTR : -EAGAIN;
    }
  }
}

long semaphoreControl(int id, int number, int command, unsigned long argument) {
  Set* set = find(id);
  if (!set) return -EINVAL;
  Locked lock(set->lock);
  if (!right(*set, id)) return -EINVAL;
  if (command == GETVAL || command == GETPID || command == GETNCNT || command == GETZCNT || command == SETVAL)
    if (number < 0 || number >= set->count) return -EINVAL;
  switch (command) {
    case IPC_RMID:
      set->used = 0;
      set->generation = (set->generation + 1) % 0x100000;
      // Those that wait see that the set is gone.
      changed(*set);
      set->waiting = 0;
      return 0;
    case IPC_SET: return 0;
    case IPC_STAT: {
      auto* out = reinterpret_cast<semid64_ds*>(argument);
      *out = {};
      out->sem_perm.key = set->key;
      out->sem_perm.uid = out->sem_perm.cuid = set->user;
      out->sem_perm.gid = out->sem_perm.cgid = set->group;
      out->sem_perm.mode = static_cast<decltype(out->sem_perm.mode)>(set->mode);
      out->sem_otime = set->operated;
      out->sem_ctime = set->changed;
      out->sem_nsems = static_cast<unsigned long>(set->count);
      return 0;
    }
    case GETVAL: collect(*set); return set->semaphores[number].value;
    case GETPID: return set->semaphores[number].process;
    case GETNCNT: return set->semaphores[number].waitUp;
    case GETZCNT: return set->semaphores[number].waitZero;
    case GETALL:
      for (int i = 0; i < set->count; ++i) reinterpret_cast<unsigned short*>(argument)[i] = static_cast<unsigned short>(set->semaphores[i].value);
      return 0;
    case SETVAL: case SETALL:
      for (int i = 0; i < set->count; ++i) {
        if (command == SETVAL && i != number) continue;
        const int value = command == SETVAL ? static_cast<int>(argument) : reinterpret_cast<const unsigned short*>(argument)[i];
        if (value < 0 || value > 32767) return -ERANGE;
        set->semaphores[i].value = value;
        for (Owed& o : set->semaphores[i].owed) o = {};
      }
      set->changed = now();
      changed(*set);
      return 0;
    default: return -EINVAL;
  }
}

namespace {

const char* fileOf(int id, Text<kPath>& buffer) {
  Text<64> name;
  return realPath(name.add("/dev/shm/monarch-").number(static_cast<unsigned long>(id)).data, buffer);
}
Segment* segment(int id) {
  Table* t = table();
  if (!t || id < 0) return nullptr;
  Segment& s = t->segments[id % kSegments];
  return s.used && s.generation == id / kSegments ? &s : nullptr;
}

// Where this process has segments: shmdt() gets only the address.
struct Attached { unsigned long address; size_t size; };
Attached g_attached[512];

}  // namespace

long memoryGet(int key, size_t size, int flags) {
  Table* t = table();
  if (!t) return -ENOSYS;
  Locked lock(t->lock);
  int place = -1;
  for (int i = 0; i < kSegments; ++i) {
    const Segment& s = t->segments[i];
    if (!s.used) {
      if (place < 0) place = i;
    } else if (key != IPC_PRIVATE && s.key == key) {
      if (flags & IPC_CREAT && flags & IPC_EXCL) return -EEXIST;
      return size > static_cast<size_t>(s.size) ? -EINVAL : s.generation * kSegments + i;
    }
  }
  if (key != IPC_PRIVATE && !(flags & IPC_CREAT)) return -ENOENT;
  if (size == 0) return -EINVAL;
  if (place < 0) return -ENOSPC;
  Segment& s = t->segments[place];
  const int id = s.generation * kSegments + place;
  Text<kPath> name;
  const char* path = fileOf(id, name);
  const long file = call(__NR_openat, AT_FDCWD, path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (failed(file)) return file;
  const long error = call(__NR_ftruncate, file, size);
  call(__NR_close, file);
  if (failed(error)) return -ENOMEM;
  s = {1, key, s.generation, static_cast<int>(call(__NR_getpid)), static_cast<unsigned>(flags) & 0777,
       static_cast<unsigned>(call(__NR_getuid)), static_cast<unsigned>(call(__NR_getgid)), static_cast<long>(size), now()};
  return id;
}

long memoryAttach(int id, const void* address, int flags) {
  const Segment* s = segment(id);
  if (!s) return -EINVAL;
  const size_t size = static_cast<size_t>(s->size);
  unsigned long at = reinterpret_cast<unsigned long>(address);
  if (flags & SHM_RND) at &= ~0xffful;
  Text<kPath> name;
  const char* path = fileOf(id, name);
  const long file = call(__NR_openat, AT_FDCWD, path, (flags & SHM_RDONLY ? O_RDONLY : O_RDWR) | O_CLOEXEC, 0);
  if (failed(file)) return -EINVAL;
  const int access = PROT_READ | (flags & SHM_RDONLY ? 0 : PROT_WRITE) | (flags & SHM_EXEC ? PROT_EXEC : 0);
  const long room = call(__NR_mmap, at, size, access, MAP_SHARED | (!at ? 0 : flags & SHM_REMAP ? MAP_FIXED : MAP_FIXED_NOREPLACE), file, 0);
  call(__NR_close, file);
  if (failed(room)) return at ? -EINVAL : room;
  for (Attached& a : g_attached) {
    unsigned long none = 0;
    if (!__atomic_compare_exchange_n(&a.address, &none, static_cast<unsigned long>(room), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
    a.size = size;
    return room;
  }
  call(__NR_munmap, room, size);
  return -EMFILE;
}

long memoryDetach(const void* address) {
  if (!address) return -EINVAL;
  for (Attached& a : g_attached) {
    if (__atomic_load_n(&a.address, __ATOMIC_ACQUIRE) != reinterpret_cast<unsigned long>(address)) continue;
    const size_t size = a.size;
    __atomic_store_n(&a.address, 0, __ATOMIC_RELEASE);
    return call(__NR_munmap, address, size);
  }
  return -EINVAL;
}

long memoryControl(int id, int command, void* argument) {
  Table* t = table();
  if (!t) return -ENOSYS;
  Locked lock(t->lock);
  Segment* s = segment(id);
  if (!s) return -EINVAL;
  switch (command) {
    case IPC_RMID: {
      // Whoever has it in memory keeps it.
      Text<kPath> name;
      call(__NR_unlinkat, AT_FDCWD, fileOf(id, name), 0);
      s->used = 0;
      s->generation = (s->generation + 1) % 0x40000;
      return 0;
    }
    case IPC_STAT: {
      auto* out = static_cast<shmid64_ds*>(argument);
      *out = {};
      out->shm_perm.key = s->key;
      out->shm_perm.uid = out->shm_perm.cuid = s->user;
      out->shm_perm.gid = out->shm_perm.cgid = s->group;
      out->shm_perm.mode = static_cast<decltype(out->shm_perm.mode)>(s->mode);
      out->shm_segsz = static_cast<size_t>(s->size);
      out->shm_cpid = s->process;
      out->shm_ctime = s->changed;
      // Nobody counts the processes that have it. At least the one that made it, as a rule.
      out->shm_nattch = alive(s->process) ? 1 : 0;
      return 0;
    }
    case IPC_SET: case 11 /* SHM_LOCK */: case 12 /* SHM_UNLOCK */: return 0;
    default: return -EINVAL;
  }
}

}  // namespace host
