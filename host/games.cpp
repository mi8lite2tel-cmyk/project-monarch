#include "games.h"
#include "kernel.h"
#include "paths.h"

#include <asm/unistd.h>
#include <linux/errno.h>
#include <linux/net.h>
#include <linux/un.h>

namespace host {
namespace {

bool send(long socket, const void* data, size_t size) {
  auto* p = static_cast<const char*>(data);
  while (size) {
    const long n = call(__NR_sendto, socket, p, size, 0x4000 /* MSG_NOSIGNAL */, 0, 0);
    if (n == -EINTR) continue;
    if (failed(n)) return false;
    p += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}
bool sendText(long socket, const char* text) { return send(socket, text, length(text) + 1); }

long connectToApp() {
  Text<kPath> name;
  const char* real = realPath(kGameSocket, name);
  sockaddr_un address{};
  address.sun_family = 1;  // AF_UNIX
  if (!real || length(real) >= sizeof address.sun_path) return -ENAMETOOLONG;
  for (size_t i = 0; real[i]; ++i) address.sun_path[i] = real[i];
  const long socket = call(__NR_socket, 1, 1 | 02000000 /* SOCK_STREAM, SOCK_CLOEXEC */, 0);
  if (failed(socket)) return socket;
  const long result = call(__NR_connect, socket, &address, sizeof address);
  return failed(result) ? result : socket;
}

}  // namespace

void handOver(const char* program, char* const* arguments, char* const* environment) {
  char real[kPath];
  const long n = call(__NR_getcwd, real, sizeof real);
  const char* folder = failed(n) ? "/" : programPath(real);
  monarch_game_request request{kGameRequest, static_cast<int32_t>(call(__NR_getpid)), 0, 0, static_cast<uint32_t>(length(folder) + length(program) + 2)};
  for (; arguments[request.arguments]; ++request.arguments) request.bytes += static_cast<uint32_t>(length(arguments[request.arguments]) + 1);
  for (; environment[request.variables]; ++request.variables) request.bytes += static_cast<uint32_t>(length(environment[request.variables]) + 1);
  const long app = connectToApp();
  if (failed(app)) stop("this program is for x86-64, and nobody here runs such programs", program);
  bool good = send(app, &request, sizeof request) && sendText(app, folder) && sendText(app, program);
  for (uint32_t i = 0; good && i < request.arguments; ++i) good = sendText(app, arguments[i]);
  for (uint32_t i = 0; good && i < request.variables; ++i) good = sendText(app, environment[i]);
  int32_t code = 0;
  for (size_t got = 0; got < sizeof code;) {
    const long more = call(__NR_read, app, reinterpret_cast<char*>(&code) + got, sizeof code - got);
    if (more == -EINTR) continue;
    if (failed(more) || more == 0) stop("the app gave this program up", program);
    got += static_cast<size_t>(more);
  }
  call(__NR_exit_group, code);
  __builtin_trap();
}

}  // namespace host
