// Shared memory of System V for programs that talk to the X server inside the runtime
// (bridge/x11). Programs pass pictures to an X server in it, and Android forbids the
// system calls. Both sides are one process here, so ordinary memory does.
#include <errno.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/syscall.h>

#include <cstring>
#include <map>
#include <mutex>

#include "internal.h"

namespace monarch_runtime {
namespace {

struct Segment {
  uint8_t* bytes = nullptr;
  size_t size = 0, attached = 0;
  bool removed = false;
  explicit Segment(size_t n) : size(n) {
    void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    bytes = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
  }
  ~Segment() { if (bytes) munmap(bytes, size); }
  Segment(const Segment&) = delete;
};

constexpr int kFirst = 0x4d000000;  // numbers that the system does not get to in practice
std::mutex g_busy;
std::map<int, std::shared_ptr<Segment>> g_segments;
int g_next = kFirst;

void forgetUnused(int id) {
  auto s = g_segments.find(id);
  if (s != g_segments.end() && s->second->removed && !s->second->attached) g_segments.erase(s);
}

}  // namespace

std::shared_ptr<uint8_t> sharedMemory(int id, size_t& size) {
  std::lock_guard lock(g_busy);
  auto s = g_segments.find(id);
  if (s == g_segments.end()) return nullptr;
  size = s->second->size;
  return {s->second, s->second->bytes};
}

int64_t sharedMemoryCall(long nr, uint64_t a, uint64_t b, uint64_t c) {
  std::lock_guard lock(g_busy);
  if (nr == SYS_shmget && g_connectToDisplay && a == IPC_PRIVATE) {
    if (!b) return -EINVAL;
    auto s = std::make_shared<Segment>((b + 4095) & ~uint64_t(4095));
    if (!s->bytes) return -ENOMEM;
    g_segments[g_next] = std::move(s);
    return g_next++;
  }
  auto s = g_segments.find(int(a));
  if (nr == SYS_shmat && s != g_segments.end()) {
    if (b) return -EINVAL;  // a place of its own choice; nothing asked for that yet
    s->second->attached++;
    return reinterpret_cast<int64_t>(s->second->bytes);  // every time the same place
  }
  if (nr == SYS_shmctl && s != g_segments.end()) {
    if (b == IPC_RMID) {
      s->second->removed = true;
      forgetUnused(int(a));
    } else if (b == IPC_STAT) {
      struct shmid_ds d = {};  // laid out alike on both sides
      d.shm_segsz = s->second->size;
      d.shm_nattch = s->second->attached;
      d.shm_perm.mode = 0600;
      memcpy(reinterpret_cast<void*>(c), &d, sizeof d);
    } else if (b != IPC_SET) return -EINVAL;
    return 0;
  }
  if (nr == SYS_shmdt)
    for (auto& [id, segment] : g_segments)
      if (reinterpret_cast<uint64_t>(segment->bytes) == a && segment->attached) {
        segment->attached--;
        forgetUnused(id);
        return 0;
      }
  return steamCall(nr, a, b, c, 0);
}

}  // namespace monarch_runtime
