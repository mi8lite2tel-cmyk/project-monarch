#include "steam.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>

#include "../bridge/x11/server.h"
#include "../runtime/internal.h"
#include "../steam/install.h"
#include "../steam/libraries.h"
#include "../steam/tool.h"
#include "progress.h"
#include "web.h"

namespace monarch_app {
namespace {

std::string g_root;
pid_t g_client = -1;

// Android lets an app run only the programs that came in its APK.
const std::string& host() {
  static const std::string path = [] {
    if (const char* folder = getenv("MONARCH_LIBRARIES")) return folder + std::string("/libmonarch-host.so");  // see start/start.cpp
    Dl_info info{};
    dladdr(reinterpret_cast<void*>(&prepareSteam), &info);
    const std::string own = info.dli_fname ? info.dli_fname : "";
    return own.substr(0, own.rfind('/') + 1) + "libmonarch-host.so";
  }();
  return path;
}

pid_t start(const std::vector<std::string>& program, const std::vector<std::string>& environment, const std::string& folder) {
  std::vector<char*> arguments, variables;
  const std::string first = host();
  arguments.push_back(const_cast<char*>(first.c_str()));
  arguments.push_back(const_cast<char*>(g_root.c_str()));
  for (auto& a : program) arguments.push_back(const_cast<char*>(a.c_str()));
  for (auto& v : environment) variables.push_back(const_cast<char*>(v.c_str()));
  arguments.push_back(nullptr);
  variables.push_back(nullptr);
  const pid_t child = fork();
  if (child < 0) throw std::runtime_error(std::string("Android starts no more programs: ") + strerror(errno));
  if (child) return child;
  // Only system calls from here on: the locks of other threads stay locked in this process.
  prctl(PR_SET_PDEATHSIG, SIGKILL);
  for (int s = 1; s < 32; s++) signal(s, SIG_DFL);  // Java has its own ideas about some of them
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, nullptr);
  const int nothing = open("/dev/null", O_RDONLY);
  dup2(nothing, 0);
  for (int fd = 3; fd < 1024; fd++) close(fd);
  if (!chdir(folder.c_str())) execve(arguments[0], arguments.data(), variables.data());
  _exit(127);
}

int waitFor(pid_t child) {
  int status = 0;
  while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// The number is one that monarch-host gave (host/systemv.cpp).
std::shared_ptr<uint8_t> sharedMemory(int id, size_t& size) {
  const int fd = open((g_root + "/dev/shm/monarch-" + std::to_string(id)).c_str(), O_RDWR | O_CLOEXEC);
  struct stat s;
  if (fd < 0) return nullptr;
  void* p = fstat(fd, &s) || !s.st_size ? MAP_FAILED : mmap(nullptr, size_t(s.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) return nullptr;
  size = size_t(s.st_size);
  return {static_cast<uint8_t*>(p), [size](uint8_t* p) { munmap(p, size); }};
}

void listenForWindows() {
  const std::string path = g_root + "/tmp/.X11-unix/X0";
  sockaddr_un at{AF_UNIX, {}};
  if (path.size() >= sizeof at.sun_path) throw std::runtime_error("the folder of the app has a name that is too long");
  memcpy(at.sun_path, path.c_str(), path.size());
  const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  unlink(path.c_str());
  if (s < 0 || bind(s, reinterpret_cast<sockaddr*>(&at), sizeof at) || listen(s, 32)) throw std::runtime_error("no socket for the windows: " + std::string(strerror(errno)));
  monarch_x11::accept(s, sharedMemory);
}

}  // namespace

void stopSteam() {
  // They are processes of this app, but not all of them its children. While one is still ending it
  // may start another one.
  for (int left = 1, tries = 0; left && tries < 100; tries++) {
    if (tries) usleep(10000);
    left = 0;
    DIR* all = opendir("/proc");
    if (!all) return;
    while (const dirent* e = readdir(all)) {
      const int pid = atoi(e->d_name);
      char path[512];
      const ssize_t n = pid > 0 && pid != getpid() ? readlink(("/proc/" + std::string(e->d_name) + "/exe").c_str(), path, sizeof path) : -1;
      if (n > 0 && host() == std::string(path, size_t(n))) kill(pid, SIGKILL), left++;
    }
    closedir(all);
  }
}

void prepareSteam(JavaVM* vm, const std::string& files, std::vector<std::string> nameServers) {
  g_root = files + "/steam/root";
  std::string made;
  for (const char* part : {"/steam", "/root"}) mkdir((files + (made += part)).c_str(), 0700);
  stopSteam();
  struct statvfs disk;
  const bool have = monarch_steam::installed(g_root);
  constexpr uint64_t kNeeded = uint64_t(2700) << 20;
  if (!have && !statvfs(files.c_str(), &disk) && uint64_t(disk.f_bavail) * disk.f_frsize < kNeeded)
    throw std::runtime_error("Steam needs " + std::to_string(kNeeded >> 20) + " MB, and the phone has only " + std::to_string(uint64_t(disk.f_bavail) * disk.f_frsize >> 20) + " MB free.");
  beginProgress("Preparing Steam");
  tellProgress("Asking Valve's server for news.", -1);
  install(g_root, monarch_steam::Tools{
      [&](const std::string& url, uint64_t from, const std::function<void(const void*, size_t)>& take) { load(vm, url, from, take); },
      [&](const std::vector<std::string>& program) { return waitFor(start(program, {"PATH=/usr/bin:/bin"}, g_root)); },
      [&](double done) { tellProgress(have ? "Loading an update of Steam from Valve." : "Loading Steam from Valve, 580 MB. This is done only once.", done); }});
  endProgress();
  if (nameServers.empty()) nameServers = {"8.8.8.8", "1.1.1.1"};
  monarch_steam::describeComputer(g_root, {getuid(), nameServers});
  monarch_steam::offerMonarch(g_root);
}

std::string completeGame(JavaVM* vm, const std::string& files, const std::vector<std::string>& programs) {
  g_root = files + "/steam/root";
  const std::string game = files + "/game";
  static const std::string missed = game + "/looked-for";
  std::set<std::string> wanted;
  std::ifstream before(missed);
  for (std::string name; before >> name;) wanted.insert(name);
  static std::set<std::string> noted;
  noted = wanted;
  monarch_runtime::g_onMissingLibrary = [](const char* name) {
    static std::mutex one;
    std::lock_guard lock(one);
    if (!noted.insert(name).second) return;
    fprintf(stderr, "monarch: the game looked for %s, which is not there\n", name);
    std::ofstream(missed, std::ios::app) << name << '\n';
  };
  monarch_steam::LibraryPlaces places{{}, {game + "/root/lib/x86_64-linux-gnu", game + "/root/lib64", game + "/modules/bridge"}, game + "/root/usr/lib/x86_64-linux-gnu", g_root};
  std::ifstream list(game + "/libraries.txt", std::ios::binary);
  places.list.assign(std::istreambuf_iterator<char>(list), {});
  bool visible = false;
  const auto report = loadLibraries(programs, wanted, places, monarch_steam::Tools{
      [&](const std::string& url, uint64_t from, const std::function<void(const void*, size_t)>& take) {
        if (!std::exchange(visible, true)) beginProgress("Preparing the game");
        load(vm, url, from, take);
      },
      [&](const std::vector<std::string>& program) { return waitFor(start(program, {"PATH=/usr/bin:/bin"}, g_root)); },
      [&](double done) { tellProgress("Loading libraries from Ubuntu that this game needs.", done); }});
  if (visible) endProgress();
  for (auto& name : report.unknown) fprintf(stderr, "monarch: the game needs %s, and Monarch does not know where to get it\n", name.c_str());
  std::set<std::string> have;
  std::error_code none;
  for (auto& e : std::filesystem::directory_iterator(places.to, none)) have.insert(e.path().filename());
  std::string all;
  for (auto& name : have) all += name + " ";
  return all;
}

void startSteam() {
  if (g_client < 0) listenForWindows();
  g_client = start(monarch_steam::startArguments(), monarch_steam::environment(), g_root + monarch_steam::kClient);
}

int waitForSteam() {
  constexpr int kAgain = 42;  // what the client tells its start script when it wants a new start
  int code;
  while ((code = waitFor(g_client)) == kAgain) {
    fprintf(stderr, "monarch: Steam starts again\n");
    stopSteam();
    monarch_steam::forgetSharedMemory(g_root);
    startSteam();
  }
  return code;
}

}  // namespace monarch_app
