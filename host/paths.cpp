// Translates names only as text. Links need no walk through the folders: a link with an absolute
// target gets the real target when it is made (calls.cpp), so the kernel can follow it.
#include "paths.h"

#include <asm/unistd.h>
#include <linux/fcntl.h>
#include <linux/mman.h>

namespace host {

Settings g_settings;

namespace {

// If `path` is `folder` or lies in it, the rest of `path`.
const char* inside(const char* path, const char* folder) {
  while (*folder)
    if (*path++ != *folder++) return nullptr;
  return *path == 0 || *path == '/' ? path : nullptr;
}

// "/proc/self/exe" and "/proc/<number>/exe": the folder of the process ends at the result.
const char* linkToProgram(const char* path) {
  const char* p = inside(path, "/proc");
  if (!p || *p++ != '/') return nullptr;
  while (*p && *p != '/') ++p;
  return same(p, "/exe") ? p : nullptr;
}

// The program that a process runs. /proc shows this host for every one of them, but the variable
// that starts its environment has the name (start.cpp).
[[gnu::noinline]] bool programOf(const char* path, const char* end, Text<kPath>& name) {
  if (same(path, "/proc/self/exe") || same(path, "/proc/thread-self/exe")) return name.add(g_settings.program).good;
  char own[512], other[512];
  const long a = call(__NR_readlinkat, AT_FDCWD, "/proc/self/exe", own, sizeof own - 1);
  const long b = call(__NR_readlinkat, AT_FDCWD, path, other, sizeof other - 1);
  if (failed(a) || failed(b)) return false;
  own[a] = other[b] = 0;
  if (!same(own, other)) return false;
  Text<64> file;
  if (!file.add(path, static_cast<size_t>(end - path)).add("/environ").good) return false;
  const long f = call(__NR_openat, AT_FDCWD, file.data, O_RDONLY | O_CLOEXEC, 0);
  if (failed(f)) return false;
  char text[2048];
  const long n = call(__NR_read, f, text, sizeof text - 1);
  call(__NR_close, f);
  if (failed(n)) return false;
  text[n] = 0;
  if (!startsWith(text, "MONARCH_HOST=")) return false;
  const char* start = text;
  while (*start && *start != '\n') ++start;
  if (!*start++) return false;
  const char* stop = start;
  while (*stop && *stop != '\n') ++stop;
  return name.add(start, static_cast<size_t>(stop - start)).good;
}

}  // namespace

const char* realPath(const char* path, Text<kPath>& buffer) {
  if (!path || *path != '/') return path;
  while (path[1] == '/') ++path;
  if (const char* end = linkToProgram(path)) {
    Text<kPath> program;
    if (!programOf(path, end, program)) return path;
    if (inside(program.data, "/proc")) return path;
    buffer.add(g_settings.root, g_settings.rootLength).add(program.data);
    return buffer.good ? buffer.data : nullptr;
  }
  if (inside(path, "/proc") || inside(path, "/sys") || inside(path, g_settings.root)) return path;
  if (inside(path, "/dev") && !inside(path, "/dev/shm")) return path;
  buffer.add(g_settings.root, g_settings.rootLength);
  // ".." must not lead out of the root. That can only happen while the depth is 0.
  long depth = 0;
  for (const char* p = path; *p;) {
    const char* end = p + 1;
    while (*end && *end != '/') ++end;
    const size_t n = static_cast<size_t>(end - p);
    const bool up = n == 3 && p[1] == '.' && p[2] == '.', stay = n == 1 || (n == 2 && p[1] == '.');
    if (up && depth == 0) {
      p = end;
      continue;
    }
    depth += up ? -1 : stay ? 0 : 1;
    buffer.add(p, n);
    p = end;
  }
  return buffer.good ? buffer.data : nullptr;
}

const char* programPath(const char* path) {
  const char* rest = inside(path, g_settings.root);
  return !rest ? path : *rest ? rest : "/";
}

void* mapShared(const char* path, size_t size) {
  Text<kPath> name;
  const char* real = realPath(path, name);
  if (!real) return nullptr;
  const long file = call(__NR_openat, AT_FDCWD, real, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (failed(file)) return nullptr;
  call(__NR_ftruncate, file, size);
  const long room = call(__NR_mmap, 0, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
  call(__NR_close, file);
  return failed(room) ? nullptr : reinterpret_cast<void*>(room);
}

long readLink(int folder, const char* path, char* to, size_t size) {
  Text<kPath> name, target;
  const char* text = nullptr;
  const char* end = path ? linkToProgram(path) : nullptr;
  if (end && programOf(path, end, target)) {
    text = target.data;
  } else {
    const char* real = realPath(path, name);
    if (!real) return -36;  // ENAMETOOLONG
    const long n = call(__NR_readlinkat, folder, real, target.data, sizeof target.data - 1);
    if (failed(n)) return n;
    target.data[n] = 0;
    text = programPath(target.data);
  }
  const size_t n = length(text) < size ? length(text) : size;
  for (size_t i = 0; i < n; ++i) to[i] = text[i];
  return static_cast<long>(n);
}

}  // namespace host
