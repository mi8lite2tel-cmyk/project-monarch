// A game beside Steam's client (host/): both have to see the same files, semaphores, shared memory and
// connections. The client has them in a folder of the app, and the code of the host knows how.
#include <errno.h>
#include <linux/sem.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>

#include <cstdlib>
#include <cstring>
#include <string_view>

#include "../host/connections.h"
#include "../host/paths.h"
#include "../host/systemv.h"
#include "internal.h"

extern "C" long monarchHostCall(long a, long b, long c, long d, long e, long f, long number) {
  return long(monarch_runtime::hostCall(number, uint64_t(a), uint64_t(b), uint64_t(c), uint64_t(d), uint64_t(e), uint64_t(f)));
}

namespace monarch_runtime {
namespace {

bool haveSteam() {
  static const bool have = [] {
    const char* root = getenv("MONARCH_STEAM");
    if (!root || !*root || strlen(root) >= sizeof host::g_settings.root) return false;
    strcpy(host::g_settings.root, root);
    host::g_settings.rootLength = strlen(root);
    return true;
  }();
  return have;
}

// Folders that the game shares with the client. Everything else is from the system of the game.
bool isShared(std::string_view path) {
  for (std::string_view folder : {"/home/steam", "/dev/shm", "/tmp", "/run"})
    if (path.starts_with(folder) && (path.size() == folder.size() || path[folder.size()] == '/')) return true;
  return path == "/home" || path == "/home/";  // programs that make a folder go through all above it
}

}  // namespace

const char* pathInSteam(const char* path) {
  if (!haveSteam() || !path || !isShared(path)) return nullptr;
  static thread_local host::Text<host::kPath> name;
  name = {};
  return host::realPath(path, name);
}

int64_t steamCall(long nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  if (!haveSteam()) return nr == SYS_openat ? -EACCES : hostCall(nr, a, b, c, d);
  switch (nr) {
    case SYS_semget: return host::semaphoreGet(int(a), int(b), int(c));
    case SYS_semop: case SYS_semtimedop:
      return host::semaphoreOperate(int(a), reinterpret_cast<const sembuf*>(b), c, nr == SYS_semop ? nullptr : reinterpret_cast<const timespec*>(d));
    case SYS_semctl: return host::semaphoreControl(int(a), int(b), int(c), d);
    case SYS_shmget: return host::memoryGet(int(a), b, int(c));
    case SYS_shmat: return host::memoryAttach(int(a), reinterpret_cast<const void*>(b), int(c));
    case SYS_shmdt: return host::memoryDetach(reinterpret_cast<const void*>(a));
    case SYS_shmctl: return host::memoryControl(int(a), int(b), reinterpret_cast<void*>(c));
    case SYS_connect: case SYS_bind: {
      auto* given = reinterpret_cast<const sockaddr_un*>(b);
      constexpr size_t kHead = offsetof(sockaddr_un, sun_path);
      sockaddr_un own{};
      if (given && c > kHead && c <= sizeof own && given->sun_family == AF_UNIX && given->sun_path[0]) {
        char path[sizeof own.sun_path + 1] = {};
        memcpy(path, given->sun_path, c - kHead);
        if (const char* real = pathInSteam(path)) {
          if (strlen(real) >= sizeof own.sun_path) return -ENAMETOOLONG;
          own.sun_family = AF_UNIX;
          strcpy(own.sun_path, real);
          return hostCall(nr, a, reinterpret_cast<uint64_t>(&own), kHead + strlen(real) + 1);
        }
      }
      const int64_t result = hostCall(nr, a, b, c);
      if (nr == SYS_connect && (result == 0 || result == -EINPROGRESS)) host::rememberSocket(long(a));
      return result;
    }
    case SYS_listen: case SYS_accept4: {
      const int64_t result = hostCall(nr, a, b, c, d);
      if (result >= 0) host::rememberSocket(nr == SYS_listen ? long(a) : long(result));
      return result;
    }
    case SYS_openat: {  // the kernel has refused it
      const long made = host::openConnections(reinterpret_cast<const char*>(b));
      return made == -ENOENT ? -EACCES : made;
    }
  }
  return -ENOSYS;
}

}  // namespace monarch_runtime
