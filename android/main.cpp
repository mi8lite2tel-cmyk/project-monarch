// The Android app around monarch-run: unpacks the game from the APK, gives it a
// screen, fingers, keys and a mouse, and starts it. There is one game in one app;
// what to start stands in the file `game/start` (android/build.sh).
#include <android/asset_manager.h>
#include <android/fdsan.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../bridge/sound/ring.h"
#include "../bridge/gamepad/gamepad.h"
#include "../bridge/x11/server.h"
#include "../runtime/internal.h"
#include "games.h"
#include "java.h"
#include "keyboard.h"
#include "progress.h"
#include "screen.h"
#include "steam.h"
#include "touch.h"
#include "translate.h"
#include "web.h"

using monarch_x11::Input;

namespace {

int64_t now() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);  // the clock of input events
  return int64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

monarch_app::Surface g_surface;
std::atomic<bool> g_running = false;
std::string g_brokenLog;
std::function<void()> g_sendLog;  // for a key of the keyboard
bool g_isGame = false;  // the process for a game that Steam started (games.h)

// ---- input, all of it on the main thread

class Hands {
 public:
  void attach(ALooper* looper) {
    timer_ = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    ALooper_addFd(looper, timer_, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, [](int fd, int, void* self) {
      uint64_t n;
      if (read(fd, &n, sizeof n) < 0) return 1;
      static_cast<Hands*>(self)->touch_.tick(now());
      static_cast<Hands*>(self)->arm();
      return 1;
    }, this);
  }

  // For programs with text and pages.
  void offerKeyboard(std::vector<monarch_app::Key> keys) {
    keyboard_.set(std::move(keys));
    touch_.setPages(true);
    pages_ = true;
  }

  bool take(const AInputEvent* e) {
    if (!g_running) return false;
    const int32_t source = AInputEvent_getSource(e);
    auto from = [&](int32_t s) { return (source & s) == s; };
    bool taken;
    if (AInputEvent_getType(e) == AINPUT_EVENT_TYPE_KEY) taken = padButton(e) || key(e);
    else taken = from(AINPUT_SOURCE_JOYSTICK) ? padSticks(e) : from(AINPUT_SOURCE_MOUSE) ? mouse(e) : fingers(e);
    arm();
    return taken;
  }

 private:
  void arm() {
    const int64_t at = touch_.next();
    itimerspec t{};
    if (at >= 0) t.it_value = {time_t(at / 1000), long(at % 1000) * 1000000 + 1};
    timerfd_settime(timer_, TFD_TIMER_ABSTIME, &t, nullptr);
  }
  static auto place(const AInputEvent* e, size_t i) { return g_surface.place(AMotionEvent_getX(e, i), AMotionEvent_getY(e, i)); }
  static void place(const AInputEvent* e, size_t i, int& x, int& y) {
    const auto p = place(e, i);
    x = p.x;
    y = p.y;
  }
  // Fingers on the keyboard and its button never reach the picture.
  bool typed(int finger, const monarch_app::Surface::Place& p) {
    if (p.on == p.Picture) return false;
    if (p.on == p.Button) open_ = true, keyboard_.down(finger, -1, -1);
    else keyboard_.down(finger, p.keyX, p.keyY);
    if (keyboard_.takeClosed()) open_ = false;
    if (keyboard_.takeLogWanted() && g_sendLog) g_sendLog();
    showKeys();
    return true;
  }
  void showKeys() {
    g_surface.showKeys(open_, keyboard_.shifted(), keyboard_.pressed());
    monarch_x11::refresh();
  }

  bool key(const AInputEvent* e) {
    const int32_t action = AKeyEvent_getAction(e);
    if (pages_ && AKeyEvent_getKeyCode(e) == AKEYCODE_BACK) {  // closes the keyboard, or goes to another window
      if (action != AKEY_EVENT_ACTION_UP) return true;
      if (open_) open_ = false, showKeys();
      else monarch_x11::send({Input::Next});
      return true;
    }
    int code = AKeyEvent_getScanCode(e);  // a number of linux/input-event-codes.h already
    switch (AKeyEvent_getKeyCode(e)) {
      case AKEYCODE_VOLUME_UP: case AKEYCODE_VOLUME_DOWN: case AKEYCODE_VOLUME_MUTE: case AKEYCODE_POWER: return false;
      case AKEYCODE_BACK: code = 1; break;  // Escape
    }
    if (code <= 0 || action == AKEY_EVENT_ACTION_MULTIPLE) return false;
    monarch_x11::send({Input::Key, 0, 0, code, action == AKEY_EVENT_ACTION_DOWN});
    return true;
  }

  // Android has given the buttons of every gamepad the same names, so the game sees one kind.
  bool padButton(const AInputEvent* e) {
    const int32_t button = AKeyEvent_getKeyCode(e), action = AKeyEvent_getAction(e);
    if (action == AKEY_EVENT_ACTION_MULTIPLE) return false;
    const int down = action == AKEY_EVENT_ACTION_DOWN;
    if ((AInputEvent_getSource(e) & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD) {
      switch (button) {
        case AKEYCODE_DPAD_LEFT: return monarch_gamepad::send({{ABS_HAT0X, -down}}), true;
        case AKEYCODE_DPAD_RIGHT: return monarch_gamepad::send({{ABS_HAT0X, down}}), true;
        case AKEYCODE_DPAD_UP: return monarch_gamepad::send({{ABS_HAT0Y, -down}}), true;
        case AKEYCODE_DPAD_DOWN: return monarch_gamepad::send({{ABS_HAT0Y, down}}), true;
      }
    }
    static constexpr struct { int32_t android; int code, value; } kButtons[] = {
        {AKEYCODE_BUTTON_A, BTN_A, 1}, {AKEYCODE_BUTTON_B, BTN_B, 1}, {AKEYCODE_BUTTON_X, BTN_X, 1}, {AKEYCODE_BUTTON_Y, BTN_Y, 1},
        {AKEYCODE_BUTTON_L1, BTN_TL, 1}, {AKEYCODE_BUTTON_R1, BTN_TR, 1}, {AKEYCODE_BUTTON_L2, ABS_Z, 255}, {AKEYCODE_BUTTON_R2, ABS_RZ, 255},
        {AKEYCODE_BUTTON_THUMBL, BTN_THUMBL, 1}, {AKEYCODE_BUTTON_THUMBR, BTN_THUMBR, 1},
        {AKEYCODE_BUTTON_SELECT, BTN_SELECT, 1}, {AKEYCODE_BUTTON_START, BTN_START, 1}, {AKEYCODE_BUTTON_MODE, BTN_MODE, 1}};
    for (auto& b : kButtons) {
      if (b.android != button) continue;
      // The movement of a trigger comes as an axis too, and more exactly.
      if (b.value == 1 || !triggers_) monarch_gamepad::send({{b.code, down * b.value}});
      return true;
    }
    return false;
  }

  bool padSticks(const AInputEvent* e) {
    auto axis = [&](int32_t a) { return AMotionEvent_getAxisValue(e, a, 0); };
    auto stick = [&](int32_t a) { return int(axis(a) * 32767); };
    auto trigger = [&](int32_t a, int32_t other) { return int(std::max(axis(a), axis(other)) * 255); };
    const int left = trigger(AMOTION_EVENT_AXIS_LTRIGGER, AMOTION_EVENT_AXIS_BRAKE), right = trigger(AMOTION_EVENT_AXIS_RTRIGGER, AMOTION_EVENT_AXIS_GAS);
    monarch_gamepad::send({{ABS_X, stick(AMOTION_EVENT_AXIS_X)}, {ABS_Y, stick(AMOTION_EVENT_AXIS_Y)}, {ABS_RX, stick(AMOTION_EVENT_AXIS_Z)}, {ABS_RY, stick(AMOTION_EVENT_AXIS_RZ)},
                           {ABS_HAT0X, int(axis(AMOTION_EVENT_AXIS_HAT_X))}, {ABS_HAT0Y, int(axis(AMOTION_EVENT_AXIS_HAT_Y))}});
    if (left || right) triggers_ = true;
    if (triggers_) monarch_gamepad::send({{ABS_Z, left}, {ABS_RZ, right}});
    return true;
  }

  bool mouse(const AInputEvent* e) {
    int x, y;
    place(e, 0, x, y);
    monarch_x11::send({Input::Motion, x, y});
    static constexpr struct { int32_t android; int x11; } kButtons[] = {{AMOTION_EVENT_BUTTON_PRIMARY, 1}, {AMOTION_EVENT_BUTTON_TERTIARY, 2}, {AMOTION_EVENT_BUTTON_SECONDARY, 3}, {AMOTION_EVENT_BUTTON_BACK, 8}, {AMOTION_EVENT_BUTTON_FORWARD, 9}};
    const int32_t held = AMotionEvent_getButtonState(e);
    for (auto& b : kButtons) if ((held ^ buttons_) & b.android) monarch_x11::send({Input::Button, 0, 0, b.x11, (held & b.android) != 0});
    buttons_ = held;
    if ((AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK) == AMOTION_EVENT_ACTION_SCROLL) {
      const int wheel = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_VSCROLL, 0) > 0 ? 4 : 5;
      for (bool down : {true, false}) monarch_x11::send({Input::Button, 0, 0, wheel, down});
    }
    return true;
  }

  bool fingers(const AInputEvent* e) {
    const int32_t action = AMotionEvent_getAction(e);
    const size_t which = size_t(action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const int64_t at = AMotionEvent_getEventTime(e) / 1000000;
    int x, y;
    switch (action & AMOTION_EVENT_ACTION_MASK) {
      case AMOTION_EVENT_ACTION_DOWN: case AMOTION_EVENT_ACTION_POINTER_DOWN:
        if (typed(AMotionEvent_getPointerId(e, which), place(e, which))) break;
        place(e, which, x, y);
        touch_.down(AMotionEvent_getPointerId(e, which), x, y, at);
        break;
      case AMOTION_EVENT_ACTION_MOVE:
        for (size_t i = 0; i < AMotionEvent_getPointerCount(e); i++) {
          place(e, i, x, y);
          touch_.move(AMotionEvent_getPointerId(e, i), x, y, at);
        }
        break;
      case AMOTION_EVENT_ACTION_UP: case AMOTION_EVENT_ACTION_POINTER_UP:
        if (keyboard_.up(AMotionEvent_getPointerId(e, which))) showKeys();
        else touch_.up(AMotionEvent_getPointerId(e, which), at);
        break;
      case AMOTION_EVENT_ACTION_CANCEL:
        for (size_t i = 0; i < AMotionEvent_getPointerCount(e); i++) if (keyboard_.up(AMotionEvent_getPointerId(e, i))) showKeys();
        touch_.cancel(at);
        break;
    }
    return true;
  }

  Touch touch_{monarch_x11::send, 12, monarch_x11::looksAround};
  monarch_app::Keyboard keyboard_{monarch_x11::send};
  bool open_ = false;  // the keyboard
  bool pages_ = false;
  int timer_ = -1;
  int32_t buttons_ = 0;
  bool triggers_ = false;  // the gamepad tells how far they are pressed
};
Hands g_hands;

// ---- the game

// Lines of the log that tell whether the last run ended as it should.
constexpr char kEnded[] = "monarch: the game ended with code ", kHidden[] = "monarch: not visible\n", kVisible[] = "monarch: visible\n", kFailed[] = "monarch: cannot go on: ";

void makeDirectories(const std::string& path) {
  for (size_t at = path.find('/', 1); at != std::string::npos; at = path.find('/', at + 1)) mkdir(path.substr(0, at).c_str(), 0700);
}

std::string textOf(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}

std::string readAsset(AAssetManager* assets, const std::string& name) {
  if (const char* update = getenv("MONARCH_UPDATE"); update && *update)  // see start/start.cpp
    if (const std::string path = update + ("/" + name); !access(path.c_str(), F_OK)) return textOf(path);
  AAsset* a = AAssetManager_open(assets, name.c_str(), AASSET_MODE_BUFFER);
  if (!a) throw std::runtime_error("the app has no file " + name);
  std::string s(size_t(AAsset_getLength64(a)), 0);
  const int n = AAsset_read(a, s.data(), s.size());
  AAsset_close(a);
  if (n != int(s.size())) throw std::runtime_error("cannot read " + name + " in the app");
  return s;
}

// Android can only load libraries from files, and the game wants to open its own.
// `game/files` names all of them after one line that is another one in every build.
void unpack(AAssetManager* assets, const std::string& to) {
  std::istringstream list(readAsset(assets, "game/files"));
  std::string build, name;
  std::getline(list, build);
  const std::string stamp = to + "/.unpacked";
  char have[128] = {};
  if (int fd = open(stamp.c_str(), O_RDONLY | O_CLOEXEC); fd >= 0) {
    if (read(fd, have, sizeof have - 1) < 0) have[0] = 0;
    close(fd);
  }
  if (build == have) return;
  makeDirectories(stamp);
  std::vector<char> part(1 << 20);
  while (std::getline(list, name)) {
    const std::string path = to + "/" + name;
    makeDirectories(path);
    AAsset* a = AAssetManager_open(assets, ("game/" + name).c_str(), AASSET_MODE_STREAMING);
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
    if (!a || fd < 0) throw std::runtime_error("cannot unpack " + name);
    for (int n; (n = AAsset_read(a, part.data(), part.size())) != 0;)
      if (n < 0 || write(fd, part.data(), size_t(n)) != n) throw std::runtime_error("cannot unpack " + name + ": " + strerror(errno));
    close(fd);
    AAsset_close(a);
  }
  int fd = open(stamp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (write(fd, build.data(), build.size()) != ssize_t(build.size())) throw std::runtime_error("cannot write " + stamp);
  close(fd);
}

std::string replaced(std::string s, const std::vector<std::pair<std::string, std::string>>& values) {
  for (auto& [name, value] : values)
    for (size_t at; (at = s.find(name)) != std::string::npos;) s.replace(at, name.size(), value);
  return s;
}

struct Start { AAssetManager* assets; std::string files; JavaVM* java; std::vector<std::string> nameServers; };

// Lines of `game/start`: "height 720", "set NAME=value", "run <program>", "with <argument>",
// "once <file of the game> <place in the home folder>" for settings that a player may change later,
// "translate <program>" if modules/ does not come ready with the app, "steam" if the Steam client
// has to run. Without "run" there is only the client.
void startGame(const Start& s) {
  const std::string game = s.files + "/game", home = s.files + "/home";
  const int64_t began = now();
  unpack(s.assets, game);
  mkdir(home.c_str(), 0700);
  fprintf(stderr, "monarch: files are ready after %lld ms\n", static_cast<long long>(now() - began));

  const std::string client = s.files + "/steam/root";
  std::vector<std::string> lines, arguments, translated, environment{"HOME=" + home, "TMPDIR=" + home, "LANG=C", "DISPLAY=:0", "PATH=/usr/bin:/bin",
                                                             std::string("SDL_JOYSTICK_DEVICE=") + monarch_gamepad::kPath};
  std::istringstream text(readAsset(s.assets, "game/start"));
  for (std::string line; std::getline(text, line);) lines.push_back(line);
  for (auto& l : lines) if (l.starts_with("translate ")) translated.push_back(replaced(l.substr(10), {{"{game}", game}}));
  if (!translated.empty()) monarch_app::translate(translated, game, textOf(game + "/.unpacked"));
  std::string folder = home;
  const bool steam = !g_isGame && std::find(lines.begin(), lines.end(), "steam") != lines.end();
  if (steam) monarch_app::prepareSteam(s.java, s.files, s.nameServers);
  if (g_isGame) {
    // Steam has started it: the program, its arguments and most of its variables come from there.
    const monarch_app::Game played = monarch_app::takeGame([] {
      fprintf(stderr, "%s0\n", kEnded);
      _exit(0);
    });
    fprintf(stderr, "monarch: the game is %s\n", played.program.c_str());
    monarch_runtime::checkAddresses(client + played.program);
    const std::vector<std::string> programs = monarch_app::programsOf(played, client);
    std::string version = textOf(game + "/.unpacked");
    for (auto& p : programs) {
      struct stat info{};
      stat(p.c_str(), &info);
      version += "\n" + p + " " + std::to_string(info.st_size) + " " + std::to_string(info.st_mtime);
    }
    version += "\n" + monarch_app::completeGame(s.java, s.files, programs);
    monarch_app::translate(programs, game, version, "translated-" + std::to_string(std::hash<std::string>{}(programs[0])));
    for (auto& v : monarch_app::environmentOf(played)) if (!v.starts_with("HOME=") && !v.starts_with("LANG=")) environment.push_back(v);
    environment[0] = "HOME=/home/steam";
    environment[1] = "TMPDIR=/tmp";
    environment.push_back("SDL_VIDEODRIVER=x11");
    environment.push_back("SDL_AUDIODRIVER=alsa");
    setenv("MONARCH_STEAM", client.c_str(), 1);
    arguments = played.arguments;
    if (arguments.empty()) arguments.push_back(played.program);
    arguments[0] = client + played.program;
    folder = client + played.folder;
  }
  int width, height, wanted = 720;
  g_surface.size(width, height);
  for (auto& l : lines) if (l.starts_with("height ")) wanted = atoi(l.c_str() + 7);
  if (width < height) std::swap(width, height);  // the first window may come before the phone has turned
  width = width * wanted / height & ~1;
  height = wanted;
  const std::vector<std::pair<std::string, std::string>> values{{"{width}", std::to_string(width)}, {"{height}", std::to_string(height)}, {"{game}", game}, {"{home}", home}};
  for (auto& l : lines) {
    if (l.starts_with("set ")) environment.push_back(replaced(l.substr(4), values));
    if (l.starts_with("once ")) {
      const size_t space = l.find(' ', 5);
      const std::string to = home + "/" + l.substr(space + 1);
      makeDirectories(to);
      std::error_code ignored;
      std::filesystem::copy_file(game + "/" + l.substr(5, space - 5), to, std::filesystem::copy_options::skip_existing, ignored);
    }
    if (!g_isGame && (l.starts_with("run ") || l.starts_with("with "))) arguments.push_back(replaced(l.substr(l.find(' ') + 1), values));
  }
  if (arguments.empty() && !steam) throw std::runtime_error("game/start does not say what to run");

  monarch_x11::start(g_surface, width, height, monarch_runtime::sharedMemory);
  monarch_runtime::g_connectToDisplay = monarch_x11::connect;
  if (steam) {
    std::vector<monarch_app::Key> keys;
    if (!monarch_app::readKeys(readAsset(s.assets, "game/keyboard.keys"), keys)) throw std::runtime_error("the app has no keyboard");
    g_hands.offerKeyboard(std::move(keys));
    g_surface.offerKeyboard(readAsset(s.assets, "game/keyboard.gray"));
    monarch_app::acceptGames(client);
    monarch_app::startSteam();
    if (arguments.empty()) {
      g_running = true;
      fprintf(stderr, "monarch: starting Steam on a screen of %dx%d after %lld ms\n", width, height, static_cast<long long>(now() - began));
      const int code = monarch_app::waitForSteam();
      monarch_app::stopSteam();
      if (code) throw std::runtime_error("Steam ended with code " + std::to_string(code) + ".");
      fprintf(stderr, "%s0\n", kEnded);
      _exit(0);
    }
  }
  monarch_gamepad::plugIn();
  g_running = true;
  setenv("MONARCH_ROOT", (game + "/root").c_str(), 1);
  if (chdir(folder.c_str())) throw std::runtime_error("cannot enter " + folder);
  std::vector<char*> argv, envp;
  for (auto& a : arguments) argv.push_back(a.data());
  for (auto& e : environment) envp.push_back(e.data());
  envp.push_back(nullptr);
  argv.push_back(nullptr);
  monarch_runtime::setModuleDirectory(game + "/modules", game + "/ready");
  monarch_app::translateWhatIsMissing(game);
  monarch_runtime::loadProgram(arguments[0], int(arguments.size()), argv.data(), envp.data());
  fprintf(stderr, "monarch: starting %s on a screen of %dx%d after %lld ms\n", arguments[0].c_str(), width, height, static_cast<long long>(now() - began));
  monarch_runtime::runProgram();
}

void* gameThread(void* p) try {
  pthread_setname_np(pthread_self(), "game");
  startGame(*static_cast<Start*>(p));
  return nullptr;
} catch (std::exception& e) {
  fprintf(stderr, "%s%s\n", kFailed, e.what());
  __android_log_print(ANDROID_LOG_ERROR, "monarch", "%s", e.what());
  monarch_app::endProgress("Monarch cannot go on", std::string(e.what()) + "\nStart the app again to send its log.", "OK");
  if (g_isGame) _exit(1);  // Steam waits for the end of the game
  return nullptr;
}

// The end of a log without what nobody needs.
std::string forSending(std::string text) {
  std::erase_if(text, [](char c) { return c != '\n' && (c < 32 || c > 126); });  // what Java takes as it is
  // Steam looks for USB devices every second and never finds any: Android hides them. The others are from Monarch before build 74.
  std::string rest, line;
  for (std::istringstream lines(text); std::getline(lines, line);)
    if (!line.empty() && line.find("EnumerateUSBDevices") == line.npos && line.find("invalid vkGetInstanceProcAddr(VK_NULL_HANDLE") == line.npos) rest += line + '\n';
  // Logs get passed on: they shall not say whose they are.
  for (auto [start, digits] : {std::pair{std::string_view("7656119"), 10}, std::pair{std::string_view("[U:1:"), 1}})
    for (size_t at = 0; (at = rest.find(start, at)) != rest.npos; at++) {
      const size_t from = at + start.size(), end = std::min(rest.find_first_not_of("0123456789", from), rest.size());
      if (end - from >= size_t(digits)) rest.replace(at, end - at, "<Steam ID>");
    }
  return rest;
}

std::string lastOf(const std::string& text, size_t size) { return text.substr(text.size() - std::min(text.size(), size)); }

constexpr size_t kMost = 1 << 20;  // of one log in the file that is sent

#ifndef MONARCH_BUILD
#define MONARCH_BUILD "unknown"
#endif
constexpr char kBuild[] = "monarch: build " MONARCH_BUILD "\n";  // the first line of each log

// The end of the last log if the game could not go on, failed or broke off while it was visible, else nothing.
std::string brokenLog(const std::string& path) {
  const std::string text = textOf(path);
  if (!text.starts_with(kBuild)) return {};  // what an older version of the app did says nothing about this one
  const size_t visible = text.rfind(kVisible), hidden = text.rfind(kHidden), ended = text.find(kEnded);
  if (text.find(kFailed) == std::string::npos && (visible == std::string::npos || (ended != std::string::npos && text.compare(ended + strlen(kEnded), 2, "0\n") == 0) || (hidden != std::string::npos && hidden > visible))) return {};
  return kBuild + lastOf(forSending(text.substr(strlen(kBuild))), kMost);
}

// What the game prints goes to a file that a PC can fetch: adb pull <logs>/log.txt.
void redirectOutput(const std::string& logs) {
  rename((logs + "/log.txt").c_str(), (logs + "/log-before.txt").c_str());
  int fd = open((logs + "/log.txt").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) return;
  dup2(fd, 1);
  dup2(fd, 2);
  close(fd);
  setvbuf(stdout, nullptr, _IOLBF, 0);
  fputs(kBuild, stderr);
  if (const char* note = getenv("MONARCH_NOTE"); note && *note) fprintf(stderr, "monarch: updates: %s\n", note);
}

void measure(ANativeActivity* a) {
  JNIEnv* e = a->env;
  jobject view = call(e, call(e, a->clazz, "getWindow", "()Landroid/view/Window;"), "getDecorView", "()Landroid/view/View;");
  auto size = [&](const char* name) { return int(e->CallIntMethod(view, e->GetMethodID(e->GetObjectClass(view), name, "()I"))); };
  const int width = size("getWidth"), height = size("getHeight");
  if (width > 0 && height > 0) g_surface.measured(width, height);
}

// How the last processes of the app ended, in Android's words: no log of the app can say that itself.
std::string lastEnds(ANativeActivity* a) {
  JNIEnv* e = a->env;
  std::string text;
  jobject manager = call(e, a->clazz, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", e->NewStringUTF("activity"));
  if (jobject list = manager ? call(e, manager, "getHistoricalProcessExitReasons", "(Ljava/lang/String;II)Ljava/util/List;", jstring(nullptr), 0, 4) : nullptr) {
    auto all = static_cast<jstring>(call(e, list, "toString", "()Ljava/lang/String;"));
    if (const char* letters = all ? e->GetStringUTFChars(all, nullptr) : nullptr) {
      text = letters;
      e->ReleaseStringUTFChars(all, letters);
    }
  }
  forgetExceptions(e);
  std::erase_if(text, [](char c) { return c < 32 || c > 126; });
  return text;
}

// What Android and its libraries said about errors in this app, also in processes that have ended.
std::string systemLog() {
  std::string text;
  if (FILE* f = popen("logcat -d -v time -b main,crash '*:E' 2>&1", "r")) {
    char part[4096];
    for (size_t n; (n = fread(part, 1, sizeof part, f));) text.append(part, n);
    pclose(f);
  }
  return forSending(text);
}

struct sigaction g_android;  // what Android does after an abort()

// Android's own report goes to the system log only.
void reportAborts() {
  struct sigaction a{};
  a.sa_flags = SA_SIGINFO | SA_ONSTACK;
  a.sa_sigaction = [](int sig, siginfo_t* info, void* context) {
    monarch_runtime::reportFault(sig, info, context);
    sigaction(sig, &g_android, nullptr);
    if (g_android.sa_flags & SA_SIGINFO) g_android.sa_sigaction(sig, info, context);
    else raise(sig);
  };
  sigaction(SIGABRT, &a, &g_android);
}

// Lets the player send a log with another app: all of it as a file, and its end as text, because
// messengers cut a long text into pieces. android/java/org/projectmonarch/Log.java gives the file out.
void share(ANativeActivity* a, const char* title, const std::string& game, const std::string& rest) {
  std::string end, line;
  for (std::istringstream lines(lastOf(game, 20000)); std::getline(lines, line);) end += line.substr(0, 300) + '\n';
  const std::string text = kBuild + lastOf(end, 3000);

  JNIEnv* e = a->env;
  const std::string folder = a->internalDataPath + std::string("/log"), name = "monarch-log-" + std::to_string(time(nullptr)) + ".txt";
  std::error_code error;
  std::filesystem::remove_all(folder, error);
  std::filesystem::create_directory(folder, error);
  std::ofstream file(folder + "/" + name, std::ios::binary);
  const bool written = bool((file << game << rest).flush());

  jobject intent = create(e, "android/content/Intent", "(Ljava/lang/String;)V", e->NewStringUTF("android.intent.action.SEND"));
  call(e, intent, "setType", "(Ljava/lang/String;)Landroid/content/Intent;", e->NewStringUTF("text/plain"));
  call(e, intent, "putExtra", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;", e->NewStringUTF("android.intent.extra.TEXT"), e->NewStringUTF(text.c_str()));
  if (written) {
    auto package = static_cast<jstring>(call(e, a->clazz, "getPackageName", "()Ljava/lang/String;"));
    const char* letters = e->GetStringUTFChars(package, nullptr);
    const std::string address = "content://" + std::string(letters) + ".log/" + name;
    e->ReleaseStringUTFChars(package, letters);
    jclass type = e->FindClass("android/net/Uri");
    jobject uri = e->CallStaticObjectMethod(type, e->GetStaticMethodID(type, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"), e->NewStringUTF(address.c_str()));
    call(e, intent, "putExtra", "(Ljava/lang/String;Landroid/os/Parcelable;)Landroid/content/Intent;", e->NewStringUTF("android.intent.extra.STREAM"), uri);
    call(e, intent, "addFlags", "(I)Landroid/content/Intent;", 1);  // FLAG_GRANT_READ_URI_PERMISSION
  }
  jclass type = e->FindClass("android/content/Intent");
  jobject chooser = e->CallStaticObjectMethod(type, e->GetStaticMethodID(type, "createChooser", "(Landroid/content/Intent;Ljava/lang/CharSequence;)Landroid/content/Intent;"), intent, e->NewStringUTF(title));
  callVoid(e, a->clazz, "startActivity", "(Landroid/content/Intent;)V", chooser);
  forgetExceptions(e);
}

// Hides the bars of the system and uses the screen around the camera too.
void useWholeScreen(ANativeActivity* a) {
  JNIEnv* e = a->env;
  jobject window = call(e, a->clazz, "getWindow", "()Landroid/view/Window;");
  jobject attributes = call(e, window, "getAttributes", "()Landroid/view/WindowManager$LayoutParams;");
  e->SetIntField(attributes, e->GetFieldID(e->GetObjectClass(attributes), "layoutInDisplayCutoutMode", "I"), 1);  // LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
  callVoid(e, window, "setAttributes", "(Landroid/view/WindowManager$LayoutParams;)V", attributes);
  if (jobject bars = call(e, window, "getInsetsController", "()Landroid/view/WindowInsetsController;")) {
    jclass type = e->FindClass("android/view/WindowInsets$Type");
    callVoid(e, bars, "setSystemBarsBehavior", "(I)V", 2);  // BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
    callVoid(e, bars, "hide", "(I)V", e->CallStaticIntMethod(type, e->GetStaticMethodID(type, "systemBars", "()I")));
  }
  forgetExceptions(e);
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void ANativeActivity_onCreate(ANativeActivity* activity, void*, size_t) {
  ANativeActivityCallbacks& on = *activity->callbacks;
  on.onNativeWindowCreated = [](ANativeActivity* a, ANativeWindow* w) {
    g_surface.measured(ANativeWindow_getWidth(w), ANativeWindow_getHeight(w));
    measure(a);
    g_surface.set(w);
    monarch_x11::refresh();
  };
  on.onNativeWindowDestroyed = [](ANativeActivity*, ANativeWindow*) { g_surface.set(nullptr); };
  on.onPause = [](ANativeActivity*) {
    monarch_pause_sound(true);
    if (g_running) monarch_runtime::writeCounts();  // Android may end the app without another word
    fputs(kHidden, stderr);
  };
  on.onResume = [](ANativeActivity* a) {
    monarch_pause_sound(false);
    if (!g_brokenLog.empty()) {  // the game starts when the player comes back from this
      share(a, "The game broke off last time. Send its log?", std::exchange(g_brokenLog, {}), "monarch: how the app ended: " + lastEnds(a) + "\nmonarch: the system says:\n" + lastOf(systemLog(), kMost));
      return;
    }
    fputs(kVisible, stderr);
    static bool started = false;
    if (std::exchange(started, true)) return;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, size_t(64) << 20);  // recompiled functions keep their registers there
    pthread_t thread;
    if (pthread_create(&thread, &attributes, gameThread, new Start{a->assetManager, a->internalDataPath, a->vm, monarch_app::nameServers(a->env, a->clazz)})) _exit(1);
    pthread_detach(thread);
  };
  on.onContentRectChanged = [](ANativeActivity* a, const ARect*) { measure(a); };
  on.onNativeWindowResized = [](ANativeActivity* a, ANativeWindow*) { measure(a); };
  on.onInputQueueCreated = [](ANativeActivity*, AInputQueue* q) {
    AInputQueue_attachLooper(q, ALooper_forThread(), ALOOPER_POLL_CALLBACK, [](int, int, void* q) {
      auto* queue = static_cast<AInputQueue*>(q);
      for (AInputEvent* e; AInputQueue_getEvent(queue, &e) >= 0;)
        if (!AInputQueue_preDispatchEvent(queue, e)) AInputQueue_finishEvent(queue, e, g_hands.take(e));
      return 1;
    }, q);
  };
  on.onInputQueueDestroyed = [](ANativeActivity*, AInputQueue* q) { AInputQueue_detachLooper(q); };
  on.onWindowFocusChanged = [](ANativeActivity* a, int focused) { if (focused) useWholeScreen(a); };
  on.onDestroy = [](ANativeActivity*) {
    if (!g_isGame) monarch_app::stopSteam();
    _exit(0);
  };  // the game cannot go on without its screen
  ANativeActivity_setWindowFlags(activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);

  static bool started = false;
  if (std::exchange(started, true)) return;
  g_isGame = monarch_app::isGameProcess();
  if (g_isGame) monarch_app::meetSteam(activity->internalDataPath + std::string("/steam/root"));  // before any question to the player
  std::string logs = activity->externalDataPath ? activity->externalDataPath : activity->internalDataPath;
  if (g_isGame) mkdir((logs += "/game").c_str(), 0700);
  g_brokenLog = brokenLog(logs + "/log.txt");
  redirectOutput(logs);
  reportAborts();
  g_sendLog = [activity, logs] {
    share(activity, "Send the log?", kBuild + ("monarch: the last game:\n" + lastOf(forSending(textOf(logs + "/game/log.txt")), kMost)),
          "monarch: how the app ended before: " + lastEnds(activity) + "\nmonarch: Steam:\n" + lastOf(forSending(textOf(logs + "/log.txt")), kMost) + "monarch: the system says:\n" + lastOf(systemLog(), kMost));
  };
  static const pid_t self = getpid();
  monarch_runtime::g_onExit = [](int code) {
    if (getpid() != self) return;  // a child of the game, for example one that showed an error window
    fprintf(stderr, "%s%d\n", kEnded, code);
    if (code) monarch_runtime::showCallers();
    monarch_app::tellGameEnded(code);
  };
  if (g_isGame) {
    monarch_runtime::keepLowAddresses();
#ifdef __ANDROID__
    android_fdsan_set_error_level(ANDROID_FDSAN_ERROR_LEVEL_WARN_ALWAYS);  // a game may close what it likes
#endif
    setenv("MONARCH_VULKAN_REPORT", "1", 1);
  }
  g_hands.attach(ALooper_forThread());
  monarch_app::attachProgress(activity, ALooper_forThread());
  if (!g_isGame) monarch_app::attachGames(activity, ALooper_forThread());
}
