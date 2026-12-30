// Every process of the root writes its connections into one file that all of them map. Nobody tells the
// file about the end of a connection. Such lines do no harm: lsof looks for a program that has the
// socket open, and finds none.
#include "connections.h"
#include "paths.h"

#include <asm/stat.h>
#include <asm/unistd.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/mman.h>
#include <linux/net.h>
#include <linux/socket.h>

namespace host {
namespace {

constexpr int kInternet = 2, kInternet6 = 10;  // AF_INET, AF_INET6
constexpr int kStream = 1;                     // SOCK_STREAM
constexpr int kSocketLevel = 1, kType = 3, kAccepts = 30;  // SOL_SOCKET, SO_TYPE, SO_ACCEPTCONN
constexpr uint32_t kConnections = 4096;

struct End { uint32_t address[4]; uint16_t port; };  // the address as the network has it, the port not
struct Connection {
  uint32_t version;  // odd while it is being written
  int family;
  unsigned long node;  // the number of the socket, 0: nothing here
  unsigned user, state;
  End local, remote;
};
struct Table {
  uint32_t next;
  Connection connections[kConnections];
};
Table* g_table;

Table* table() {
  void* t = __atomic_load_n(&g_table, __ATOMIC_ACQUIRE);
  if (!t && (t = mapShared("/dev/shm/monarch-connections", sizeof(Table)))) __atomic_store_n(&g_table, static_cast<Table*>(t), __ATOMIC_RELEASE);
  return static_cast<Table*>(t);
}

union Address {
  uint16_t family;
  sockaddr_in four;
  sockaddr_in6 six;
  char room[128];
};

End endOf(const Address& a) {
  End e{};
  if (a.family == kInternet) {
    e.address[0] = a.four.sin_addr.s_addr;
    e.port = __builtin_bswap16(a.four.sin_port);
  } else if (a.family == kInternet6) {
    for (int i = 0; i < 4; ++i) e.address[i] = a.six.sin6_addr.s6_addr32[i];
    e.port = __builtin_bswap16(a.six.sin6_port);
  }
  return e;
}

// Hexadecimal digits as the kernel prints them there.
template <size_t N>
void hex(Text<N>& text, uint32_t value, int digits) {
  while (digits--) text.add(&"0123456789ABCDEF"[value >> 4 * digits & 15], 1);
}
template <size_t N>
void add(Text<N>& text, const End& e, int family) {
  for (int i = 0; i < (family == kInternet ? 1 : 4); ++i) hex(text, e.address[i], 8);
  text.add(":");
  hex(text, e.port, 4);
}

// The family of the table that `path` names, or 0.
int familyOf(const char* path) {
  if (!startsWith(path, "/proc/")) return 0;
  path += 6;
  if (!startsWith(path, "net/")) {  // /proc/self/net and /proc/<number>/net
    while (*path && *path != '/') ++path;
    if (*path) ++path;
  }
  return same(path, "net/tcp") ? kInternet : same(path, "net/tcp6") ? kInternet6 : 0;
}

}  // namespace

void rememberSocket(long socket) {
  Address local{}, remote{};
  int size = sizeof local;
  if (failed(call(__NR_getsockname, socket, &local, &size)) || (local.family != kInternet && local.family != kInternet6)) return;
  int type = 0, listens = 0;
  if (failed(call(__NR_getsockopt, socket, kSocketLevel, kType, &type, &(size = sizeof type))) || type != kStream) return;
  call(__NR_getsockopt, socket, kSocketLevel, kAccepts, &listens, &(size = sizeof listens));
  if (!listens) call(__NR_getpeername, socket, &remote, &(size = sizeof remote));
  struct stat info;
  Table* t = table();
  if (!t || failed(call(__NR_fstat, socket, &info))) return;
  Connection& c = t->connections[__atomic_fetch_add(&t->next, 1, __ATOMIC_RELAXED) % kConnections];
  const uint32_t version = __atomic_load_n(&c.version, __ATOMIC_RELAXED) | 1;
  __atomic_store_n(&c.version, version, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  c.family = local.family;
  c.node = info.st_ino;
  c.user = info.st_uid;
  c.state = listens ? 10 : 1;  // TCP_LISTEN, TCP_ESTABLISHED
  c.local = endOf(local);
  c.remote = endOf(remote);
  __atomic_store_n(&c.version, version + 1, __ATOMIC_RELEASE);
}

long openConnections(const char* path) {
  const int family = path ? familyOf(path) : 0;
  if (!family) return -ENOENT;
  Table* t = table();
  if (!t) return -EACCES;
  Text<64> own;
  own.add("/dev/shm/monarch-tcp-").number(static_cast<unsigned long>(call(__NR_gettid)));
  Text<kPath> name;
  const char* real = realPath(own.data, name);
  if (!real) return -ENAMETOOLONG;
  const long file = call(__NR_openat, AT_FDCWD, real, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (failed(file)) return file;
  call(__NR_unlinkat, AT_FDCWD, real, 0);
  Text<200> text;
  text.add(family == kInternet ? "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
                               : "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
  call(__NR_write, file, text.data, text.size);
  unsigned long line = 0;
  for (const Connection& c : t->connections) {
    const uint32_t version = __atomic_load_n(&c.version, __ATOMIC_ACQUIRE);
    if (version & 1 || !version || c.family != family) continue;
    text = {};
    text.add("   ").number(line).add(": ");
    add(text, c.local, family);
    text.add(" ");
    add(text, c.remote, family);
    text.add(" ");
    hex(text, c.state, 2);
    text.add(" 00000000:00000000 00:00000000 00000000 ").number(c.user).add(" 0 ").number(c.node).add(" 1 0000000000000000 20 4 30 10 -1\n");
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&c.version, __ATOMIC_RELAXED) != version || !text.good) continue;
    call(__NR_write, file, text.data, text.size);
    ++line;
  }
  call(__NR_lseek, file, 0, 0);
  return file;
}

}  // namespace host
