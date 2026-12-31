#include "games.h"

#include <android/looper.h>
#include <android/native_activity.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#define MONARCH_APP
#include "../host/games.h"
#include "java.h"

namespace monarch_app {
namespace {

namespace fs = std::filesystem;

constexpr uint32_t kPlayer = 0x3150474d;  // "MGP1": what the process of the game says first
constexpr char kSteamApps[] = "/steamapps/";

bool receive(int s, void* to, size_t size) {
  for (auto* p = static_cast<char*>(to); size;) {
    const ssize_t n = read(s, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= size_t(n);
  }
  return true;
}
bool give(int s, const void* from, size_t size) {
  for (auto* p = static_cast<const char*>(from); size;) {
    const ssize_t n = send(s, p, size, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= size_t(n);
  }
  return true;
}

int connection(const std::string& root, sockaddr_un& at) {
  const std::string path = root + kGameSocket;
  at = {AF_UNIX, {}};
  if (path.size() >= sizeof at.sun_path) throw std::runtime_error("the folder of the app has a name that is too long");
  memcpy(at.sun_path, path.c_str(), path.size());
  const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (s < 0) throw std::runtime_error("no socket for games");
  return s;
}

// ---- the process of Steam

std::mutex g_busy;
int g_waiting = -1;      // the connection of monarch-host, for the process of the game that will come
std::string g_request;   // what it said
bool g_playing = false;  // one game at a time
int g_open = -1;         // wakes the main thread
GameEvents g_events;

void answer(int host, int32_t code) {
  give(host, &code, sizeof code);
  close(host);
}

// Shows the window of the game that waits.
void openWindow(int host) {
  const uint64_t one = 1;
  if (write(g_open, &one, sizeof one) < 0) fprintf(stderr, "monarch: cannot open the game's window\n");
  // If Android does not open the window, Steam must not wait for ever.
  sleep(30);
  std::lock_guard lock(g_busy);
  if (g_waiting != host) return;
  fprintf(stderr, "monarch: the game's window did not open\n");
  answer(std::exchange(g_waiting, -1), 1);
  g_playing = false;
}

// A program that Steam wants to start.
void fromSteam(int host) {
  monarch_game_request r;
  std::string texts;
  r.magic = kGameRequest;
  if (!receive(host, reinterpret_cast<char*>(&r) + 4, sizeof r - 4) || r.bytes > 4 << 20) { close(host); return; }
  texts.resize(r.bytes);
  if (!receive(host, texts.data(), texts.size()) || texts.empty() || texts.back()) { close(host); return; }
  const std::string program = texts.substr(strlen(texts.c_str()) + 1).c_str();
  fprintf(stderr, "monarch: Steam starts %s\n", program.c_str());
  // Tools of the client for x86-64 have no use here.
  if (program.find(kSteamApps) == program.npos) return answer(host, 126);
  {
    std::lock_guard lock(g_busy);
    if (g_playing) return answer(host, 1);
    g_playing = true;
    g_waiting = host;
    g_request = std::string(reinterpret_cast<char*>(&r), sizeof r) + texts;
  }
  openWindow(host);
}

// The process for the game is there.
void fromGame(int game) {
  std::unique_lock lock(g_busy);
  const int host = std::exchange(g_waiting, -1);
  const std::string request = std::move(g_request);
  lock.unlock();
  if (host < 0) { close(game); return; }
  int32_t code = 139;  // as after a crash
  bool byItself = false;
  if (g_events.started) g_events.started();
  if (give(game, request.data(), request.size())) {
    pollfd both[] = {{game, POLLIN, 0}, {host, POLLIN, 0}};
    while (poll(both, 2, -1) < 0 && errno == EINTR) {}
    if (both[0].revents) receive(game, &code, sizeof code), byItself = !both[1].revents;
    // Otherwise Steam has ended the program that stands for the game. The end of this connection tells it.
  }
  close(game);
  fprintf(stderr, "monarch: the game ended with code %d\n", code);
  if (byItself && g_events.again && g_events.again(code)) {
    if (g_events.ended) g_events.ended();  // before the next process writes its log over this one
    fprintf(stderr, "monarch: the game starts once more\n");
    lock.lock();
    g_waiting = host;
    g_request = request;
    lock.unlock();
    return openWindow(host);
  }
  answer(host, code);
  lock.lock();
  g_playing = false;
  lock.unlock();
  if (g_events.ended) g_events.ended();
}

}  // namespace

void attachGames(ANativeActivity* activity, ALooper* looper, GameEvents events) {
  g_events = events;
  g_open = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  ALooper_addFd(looper, g_open, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, [](int fd, int, void* data) {
    uint64_t n;
    if (read(fd, &n, sizeof n) < 0) return 1;
    auto* a = static_cast<ANativeActivity*>(data);
    JNIEnv* e = a->env;
    jobject intent = create(e, "android/content/Intent", "()V");
    jobject package = call(e, a->clazz, "getPackageName", "()Ljava/lang/String;");
    call(e, intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;", package, e->NewStringUTF("org.projectmonarch.Game"));
    callVoid(e, a->clazz, "startActivity", "(Landroid/content/Intent;)V", intent);
    forgetExceptions(e);
    return 1;
  }, activity);
}

void acceptGames(const std::string& root) {
  sockaddr_un at;
  const int s = connection(root, at);
  mkdir((root + "/run").c_str(), 0700);
  unlink(at.sun_path);
  if (bind(s, reinterpret_cast<sockaddr*>(&at), sizeof at) || listen(s, 8)) throw std::runtime_error("no socket for games: " + std::string(strerror(errno)));
  std::thread([s] {
    for (;;) {
      const int c = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
      if (c < 0) continue;
      std::thread([c] {
        uint32_t who = 0;
        if (!receive(c, &who, sizeof who)) close(c);
        else if (who == kGameRequest) fromSteam(c);
        else if (who == kPlayer) fromGame(c);
        else close(c);
      }).detach();
    }
  }).detach();
}

// ---- the process of the game

namespace { int g_steam = -1; }

bool isGameProcess() {
  std::ifstream f("/proc/self/cmdline", std::ios::binary);
  const std::string line{std::istreambuf_iterator<char>(f), {}};
  return line.find(std::string(":game") + '\0') != line.npos;
}

void meetSteam(const std::string& root) {
  sockaddr_un at;
  const int s = connection(root, at);
  if (!connect(s, reinterpret_cast<sockaddr*>(&at), sizeof at) && give(s, &kPlayer, sizeof kPlayer)) g_steam = s;
  else close(s);
}

Game takeGame(void (*steamEndsIt)()) {
  const int s = g_steam;
  monarch_game_request r;
  std::string texts;
  if (s < 0 || !receive(s, &r, sizeof r)) throw std::runtime_error("Start the game in Steam.");
  texts.resize(r.bytes);
  if (!receive(s, texts.data(), texts.size())) throw std::runtime_error("Steam did not say which game to start.");
  size_t at_ = 0;
  auto next = [&] {
    const std::string t = at_ < texts.size() ? texts.c_str() + at_ : "";
    at_ += t.size() + 1;
    return t;
  };
  Game g;
  g.folder = next();
  g.program = next();
  for (uint32_t i = 0; i < r.arguments; i++) g.arguments.push_back(next());
  for (uint32_t i = 0; i < r.variables; i++) g.environment.push_back(next());
  std::thread([s, steamEndsIt] {
    // Nothing comes any more, only the end.
    pollfd p{s, POLLIN, 0};
    while (poll(&p, 1, -1) < 0 && errno == EINTR) {}
    steamEndsIt();
  }).detach();
  return g;
}

void tellGameEnded(int code) {
  const int32_t c = code;
  if (g_steam >= 0) give(g_steam, &c, sizeof c);
}

std::vector<std::string> programsOf(const Game& g, const std::string& root) {
  auto isForX86 = [](const fs::path& path) {
    Elf64_Ehdr h{};
    std::ifstream f(path, std::ios::binary);
    f.read(reinterpret_cast<char*>(&h), sizeof h);
    return f && !memcmp(h.e_ident, ELFMAG, SELFMAG) && h.e_ident[EI_CLASS] == ELFCLASS64 && h.e_machine == EM_X86_64 && (h.e_type == ET_DYN || h.e_type == ET_EXEC);
  };
  std::vector<std::string> all{root + g.program};
  // The game's folder is steamapps/common/<name>.
  const std::string common = "/common/";
  if (const size_t at = g.program.find(common); at != g.program.npos) {
    const size_t end = g.program.find('/', at + common.size());
    std::error_code none;
    for (auto& e : fs::recursive_directory_iterator(root + g.program.substr(0, end), fs::directory_options::skip_permission_denied, none))
      if (e.is_regular_file(none) && !e.is_symlink(none) && e.path().filename().string().find(".so") != std::string::npos && e.path() != all[0] && isForX86(e.path())) all.push_back(e.path());
  }
  std::sort(all.begin() + 1, all.end());
  if (const std::string client = root + "/home/steam/client/linux64/steamclient.so"; isForX86(client)) all.push_back(client);
  return all;
}

std::vector<std::string> environmentOf(const Game& g) {
  std::vector<std::string> all;
  for (auto& v : g.environment) {
    bool meant = true;
    for (const char* name : {"LD_", "LIBGL_", "MONARCH_", "PATH=", "DISPLAY=", "SDL_", "PULSE_", "STEAM_RUNTIME", "SYSTEM_LD_"}) if (v.starts_with(name)) meant = false;
    if (meant) all.push_back(v);
  }
  return all;
}

}  // namespace monarch_app
