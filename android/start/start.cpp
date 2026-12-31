// The first library of Monarch that Android starts. It looks for an update (update/), which is loaded
// while a window shows how far it is, and hands the app over to the newest version that works: the one
// in the APK or an update of it. It has to stay small: a new version of it needs another APK.
//
// The version that starts finds in its environment
//   MONARCH_LIBRARIES  the folder with the libraries and programs of the APK
//   MONARCH_UPDATE     the folder of the update, with lib/ and game/ as in the APK, but only what differs
//   MONARCH_NOTE       what was found, for the log
#include <android/asset_manager.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <dlfcn.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "../../steam/sha256.h"
#include "../../update/update.h"
#include "../java.h"
#include "../progress.h"
#include "../web.h"

#ifndef MONARCH_BUILD
#define MONARCH_BUILD "0"
#endif

namespace {

using monarch_app::load;
using Seconds = std::chrono::seconds;

constexpr Seconds kPatience{2};  // for the first answer of the server: the screen is black that long
constexpr Seconds kWorks{8};     // a version that lived this long is good

std::string g_libraries, g_note;
bool g_isGame;  // the second process of the app (games.h)
AAssetManager* g_assets;

std::string textOf(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}

// What the APK has under assets/; empty if there is no such file.
std::string assetOf(const std::string& name) {
  AAsset* a = AAssetManager_open(g_assets, name.c_str(), AASSET_MODE_BUFFER);
  if (!a) return {};
  std::string s(size_t(AAsset_getLength64(a)), 0);
  const int n = AAsset_read(a, s.data(), s.size());
  AAsset_close(a);
  return n == int(s.size()) ? s : "";
}

std::string sumOf(const std::string& s) {
  if (s.empty()) return {};
  monarch_steam::Sha256 sum;
  sum.add(s.data(), s.size());
  return sum.finish();
}

// The search for an update in its own thread. The main thread waits for it only until the server answered.
class Search {
 public:
  enum class Found { kNothing, kUpdate };

  void start(monarch_update::App app, JavaVM* vm, std::string from) {
    std::thread([this, app = std::move(app), vm, from = std::move(from)] {
      std::string note;
      try {
        const bool loaded = look(app, [&](const std::string& name, auto& take) { load(vm, from + name, 0, take); }, [&](uint64_t done, uint64_t all) {
          if (!done) begin();
          if (all) monarch_app::tellProgress("Loading a newer version, " + std::to_string((all + 999'999) / 1'000'000) + " MB. Your games stay as they are.", double(done) / double(all));
        });
        note = loaded ? "a newer version was loaded" : "there is no newer version";
      } catch (std::exception& e) {
        note = e.what();
      }
      end(note);
    }).detach();
  }
  Found wait() {
    std::unique_lock lock(busy_);
    changed_.wait_for(lock, kPatience, [&] { return began_ || ended_; });
    if (!began_ && !ended_) late_ = true, g_note = "the server did not answer in time";
    return began_ ? Found::kUpdate : Found::kNothing;
  }
  int ended = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);  // for the looper, after an update

 private:
  void begin() {
    std::lock_guard lock(busy_);
    if (late_) throw std::runtime_error("too late");  // the app runs already, and its files stay as they are
    if (std::exchange(began_, true)) return;
    monarch_app::beginProgress("Updating Monarch");
    changed_.notify_all();
  }
  void end(const std::string& note) {
    std::lock_guard lock(busy_);
    if (late_) return;
    g_note = note;
    ended_ = true;
    changed_.notify_all();
    if (!began_) return;
    monarch_app::endProgress();
    const uint64_t one = 1;
    if (write(ended, &one, sizeof one) < 0) _exit(1);
  }

  std::mutex busy_;
  std::condition_variable changed_;
  bool began_ = false, ended_ = false, late_ = false;
};

void* openVersion(const std::string& update) {
  std::string path = update + "/lib/libmonarch.so";
  if (update.empty() || access(path.c_str(), R_OK)) path = g_libraries + "/libmonarch.so";
  void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (!library) g_note += std::string(g_note.empty() ? "" : "; ") + dlerror();
  return library;
}

std::optional<monarch_update::App> g_app;
void (*g_onPause)(ANativeActivity*);

void handOver(ANativeActivity* activity, void* state, size_t size) {
  static void* library = nullptr;
  if (!library) {
    std::string update = g_app ? choose(*g_app, !g_isGame) : "";
    setenv("MONARCH_LIBRARIES", g_libraries.c_str(), 1);
    setenv("MONARCH_UPDATE", update.c_str(), 1);
    library = openVersion(update);
    if (!library && !update.empty()) setenv("MONARCH_UPDATE", "", 1), library = openVersion("");
    setenv("MONARCH_NOTE", g_note.c_str(), 1);
    if (g_app && !g_isGame) std::thread([] { std::this_thread::sleep_for(kWorks); works(*g_app); }).detach();
  }
  auto* create = library ? reinterpret_cast<ANativeActivity_createFunc*>(dlsym(library, "ANativeActivity_onCreate")) : nullptr;
  if (!create) {
    __android_log_print(ANDROID_LOG_FATAL, "monarch", "%s", g_note.c_str());
    _exit(1);
  }
  create(activity, state, size);
  if (!g_app) return;
  g_onPause = activity->callbacks->onPause;
  activity->callbacks->onPause = [](ANativeActivity* a) {  // the player leaves it: it has not crashed
    works(*g_app);
    if (g_onPause) g_onPause(a);
  };
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void ANativeActivity_onCreate(ANativeActivity* activity, void* state, size_t size) {
  static bool looked = false;
  if (std::exchange(looked, true)) return handOver(activity, state, size);
  Dl_info own{};
  dladdr(reinterpret_cast<void*>(&handOver), &own);
  g_libraries = own.dli_fname ? own.dli_fname : "";
  g_libraries.resize(g_libraries.rfind('/') == std::string::npos ? 0 : g_libraries.rfind('/'));
  g_assets = activity->assetManager;

  // Two lines: the address of the server and the key of those who may make updates. Without them there are none.
  const std::string source = assetOf("update");
  const size_t line = source.find('\n');
  if (line == std::string::npos) return handOver(activity, state, size);
  const std::string process = textOf("/proc/self/cmdline");  // the package, with ":game" behind it
  g_isGame = process.find(std::string(":game") + '\0') != std::string::npos;
  const std::string package = process.substr(0, process.find_first_of(std::string(":") + '\0')), folder = activity->internalDataPath + std::string("/update");
  mkdir(folder.c_str(), 0700);
  g_app = monarch_update::App{folder, package, source.substr(line + 1, source.find('\n', line + 1) - line - 1), atoi(MONARCH_BUILD), [](const std::string& path) {
    return sumOf(path.starts_with("lib/") ? textOf(g_libraries + path.substr(3)) : assetOf(path));
  }};
  if (g_isGame) return handOver(activity, state, size);  // the game's process takes what the app has chosen

  static Search search;
  ALooper* looper = ALooper_forThread();
  monarch_app::attachProgress(activity, looper);
  search.start(*g_app, activity->vm, source.substr(0, line));
  if (search.wait() == Search::Found::kNothing) return handOver(activity, state, size);

  // Until the update is here the activity has nothing but the window. Then Android makes it anew, and this
  // function is called once more.
  static bool ready = false;
  ANativeActivity_setWindowFlags(activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
  activity->callbacks->onDestroy = [](ANativeActivity*) { if (!ready) _exit(0); };
  ALooper_addFd(looper, search.ended, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, [](int, int, void* a) {
    ready = true;
    auto* activity = static_cast<ANativeActivity*>(a);
    callVoid(activity->env, activity->clazz, "recreate", "()V");
    forgetExceptions(activity->env);
    return 0;  // the looper forgets it
  }, activity);
}
