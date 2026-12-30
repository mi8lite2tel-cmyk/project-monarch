// The X server alone, for programs in other processes. See startInDirectory() in server.h.
// Usage: x-server 1280x720:<directory> <path of a socket | port on this computer>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../bridge/gamepad/gamepad.h"
#include "../../bridge/x11/server.h"

namespace monarch_gamepad { void send(const Change*, int) {} }

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  sockaddr_un file{AF_UNIX, {}};
  sockaddr_in port{AF_INET, htons(uint16_t(atoi(argv[2]))), {htonl(INADDR_LOOPBACK)}, {}};
  const bool byName = argv[2][0] == '/';
  const int s = socket(byName ? AF_UNIX : AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  strncpy(file.sun_path, argv[2], sizeof file.sun_path - 1);
  if (byName) unlink(argv[2]);
  if (byName ? bind(s, reinterpret_cast<sockaddr*>(&file), sizeof file) : bind(s, reinterpret_cast<sockaddr*>(&port), sizeof port)) return perror("bind"), 1;
  if (listen(s, 16)) return perror("listen"), 1;
  monarch_x11::startInDirectory(argv[1]);
  monarch_x11::accept(s);
  pause();
}
