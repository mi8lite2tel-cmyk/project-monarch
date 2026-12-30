#include "translate.h"

#include <android/looper.h>
#include <android/native_activity.h>
#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "../compiler/busy.h"
#include "../compiler/shared.h"
#include "java.h"

namespace {

using Clock = std::chrono::steady_clock;

std::string minutes(double seconds) {
  const long s = std::max(1L, long(seconds + 0.5));
  return (s < 60 ? "" : std::to_string(s / 60) + " min ") + std::to_string(s % 60) + " s";
}

// Shows how far the translation is. The other threads only leave word here, and the main
// thread looks at it twice a second: windows are its business.
class Progress {
 public:
  void attach(ANativeActivity* a, ALooper* looper) {
    activity_ = a;
    timer_ = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    ALooper_addFd(looper, timer_, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, [](int fd, int, void* self) {
      uint64_t n;
      if (read(fd, &n, sizeof n) > 0) static_cast<Progress*>(self)->show();
      return 1;
    }, this);
  }
  void begin(bool again) {
    began_ = Clock::now();
    again_ = again;
    tick(500);
  }
  void tell(const char* file, double done) {
    std::lock_guard lock(busy_);
    file_ = file;
    if (first_ < 0) first_ = done;  // an earlier run may have done a part
    done_ = std::max(done_, done);
  }
  // Without a text the game goes on by itself.
  void end(const std::string& text) {
    std::lock_guard lock(busy_);
    ended_ = true;
    result_ = text;
    tick(1);
  }

 private:
  void tick(long ms) {
    const itimerspec t{{0, 500'000'000}, {0, ms * 1'000'000}};
    timerfd_settime(timer_, 0, &t, nullptr);
  }

  void show() {
    std::string text, result;
    double done;
    bool ended;
    {
      std::lock_guard lock(busy_);
      const double seconds = std::chrono::duration<double>(Clock::now() - began_).count();
      done = done_;
      ended = ended_;
      result = result_;
      text = again_ ? "Making the parts of the game faster that it uses most." : "Translating " + file_ + " for this phone. This is done only once.";
      if (done > first_ + 0.02) text += "\nAbout " + minutes(seconds * (1 - done) / (done - first_)) + " left.";
    }
    JNIEnv* e = activity_->env;
    constexpr jint kTheme = 0x010302d1;  // android.R.style.Theme_DeviceDefault_Dialog_Alert
    if (ended) {
      const itimerspec never{};
      timerfd_settime(timer_, 0, &never, nullptr);
      if (window_) {
        callVoid(e, window_, "dismiss", "()V");
        e->DeleteGlobalRef(std::exchange(window_, nullptr));
      }
      if (result.empty()) return forgetExceptions(e);
      jobject b = create(e, "android/app/AlertDialog$Builder", "(Landroid/content/Context;I)V", activity_->clazz, kTheme);
      const char* const texts = "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;";
      call(e, b, "setTitle", texts, e->NewStringUTF("The game is ready"));
      call(e, b, "setMessage", texts, e->NewStringUTF(result.c_str()));
      call(e, b, "setPositiveButton", "(Ljava/lang/CharSequence;Landroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;", e->NewStringUTF("Play"), jobject(nullptr));
      call(e, b, "show", "()Landroid/app/AlertDialog;");
    } else {
      if (!window_) {
        window_ = e->NewGlobalRef(create(e, "android/app/ProgressDialog", "(Landroid/content/Context;I)V", activity_->clazz, kTheme));
        callVoid(e, window_, "setTitle", "(Ljava/lang/CharSequence;)V", e->NewStringUTF("Preparing the game"));
        callVoid(e, window_, "setProgressStyle", "(I)V", jint(1));  // ProgressDialog.STYLE_HORIZONTAL
        callVoid(e, window_, "setMax", "(I)V", jint(1000));
        callVoid(e, window_, "setProgressNumberFormat", "(Ljava/lang/String;)V", jstring(nullptr));
        callVoid(e, window_, "setCancelable", "(Z)V", jboolean(false));
        callVoid(e, window_, "setMessage", "(Ljava/lang/CharSequence;)V", e->NewStringUTF(text.c_str()));
        callVoid(e, window_, "show", "()V");
      }
      callVoid(e, window_, "setMessage", "(Ljava/lang/CharSequence;)V", e->NewStringUTF(text.c_str()));
      callVoid(e, window_, "setProgress", "(I)V", jint(1000 * done));
    }
    forgetExceptions(e);
  }

  ANativeActivity* activity_ = nullptr;
  jobject window_ = nullptr;
  int timer_ = -1;
  std::mutex busy_;  // guards the rest
  Clock::time_point began_;
  std::string file_ = "the game", result_;
  double first_ = -1, done_ = 0;
  bool again_ = false, ended_ = false;
};
Progress g_progress;

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace

void monarch_app::attach(ANativeActivity* a, ALooper* looper) { g_progress.attach(a, looper); }

void monarch_app::translate(const std::vector<std::string>& programs, const std::string& game) {
  // Looking whether every file is still the same would take a second of each start.
  const std::string ready = game + "/modules/translated", version = readFile(game + "/.unpacked");
  const bool again = readFile(ready) == version;
  if (again && !monarch::hasBusyFunctions(game + "/modules")) return;
  g_progress.begin(again);
  void* library = dlopen("libmonarchc.so", RTLD_NOW | RTLD_LOCAL);
  auto* run = library ? reinterpret_cast<decltype(&monarch_translate)>(dlsym(library, "monarch_translate")) : nullptr;
  if (!run) throw std::runtime_error(dlerror());
  const std::string root = game + "/root", modules = game + "/modules", libraries = game + "/ready", builtins = game + "/builtins.a";
  std::vector<const char*> names;
  for (auto& p : programs) names.push_back(p.c_str());
  monarch_translation t{names.data(), names.size(), root.c_str(), modules.c_str(), libraries.c_str(), builtins.c_str(),
                        [](void*, const char* file, double done) { g_progress.tell(file, done); }, nullptr, {}};
  const auto began = Clock::now();
  const bool good = run(&t);
  rusage used{};
  getrusage(RUSAGE_SELF, &used);
  const std::string memory = std::to_string(used.ru_maxrss >> 10) + " MB of memory";
  fprintf(stderr, "monarch: %s, %u cores, %s\n", t.result, unsigned(sysconf(_SC_NPROCESSORS_CONF)), memory.c_str());
  if (!good && !again) throw std::runtime_error("the game could not be translated");  // otherwise it still runs as before
  const std::string time = minutes(std::chrono::duration<double>(Clock::now() - began).count());
  g_progress.end(again ? "" : "Translated in " + time + " with " + memory + ".\nPlay for a while, then start the game again: it will be faster.");
  std::ofstream(ready, std::ios::binary) << version;
}
