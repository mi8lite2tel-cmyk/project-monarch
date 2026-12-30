#include "progress.h"

#include <android/looper.h>
#include <android/native_activity.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

#include "java.h"

namespace monarch_app {
namespace {

using Clock = std::chrono::steady_clock;

// The other threads only leave word here, and the main thread looks at it twice a second:
// windows are its business.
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
  void begin(const std::string& title) {
    std::lock_guard lock(busy_);
    word_ = {};
    word_.title = title;
    began_ = Clock::now();
    tick(500);
  }
  void tell(const std::string& text, double done) {
    std::lock_guard lock(busy_);
    word_.text = text;
    if (done < 0) return;
    if (word_.first < 0) word_.first = done;  // an earlier run may have done a part
    word_.done = std::max(word_.done, done);
  }
  void end(const std::string& title, const std::string& text, const std::string& button) {
    std::lock_guard lock(busy_);
    word_.ended = true;
    word_.title = title;
    word_.text = text;
    word_.button = button;
    tick(1);
  }

 private:
  struct Word {
    std::string title, text, button;
    double first = -1, done = 0;
    bool ended = false;
  };
  void tick(long ms) {
    const itimerspec t{{0, 500'000'000}, {0, ms * 1'000'000}};
    timerfd_settime(timer_, 0, &t, nullptr);
  }

  void show() {
    Word w;
    double seconds;
    {
      std::lock_guard lock(busy_);
      w = word_;
      seconds = std::chrono::duration<double>(Clock::now() - began_).count();
      if (w.ended) {
        const itimerspec never{};
        timerfd_settime(timer_, 0, &never, nullptr);
      }
    }
    JNIEnv* e = activity_->env;
    constexpr jint kTheme = 0x010302d1;  // android.R.style.Theme_DeviceDefault_Dialog_Alert
    if (w.ended) {
      if (window_) {
        callVoid(e, window_, "dismiss", "()V");
        e->DeleteGlobalRef(std::exchange(window_, nullptr));
      }
      if (w.text.empty()) return forgetExceptions(e);
      jobject b = create(e, "android/app/AlertDialog$Builder", "(Landroid/content/Context;I)V", activity_->clazz, kTheme);
      const char* const texts = "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;";
      call(e, b, "setTitle", texts, e->NewStringUTF(w.title.c_str()));
      call(e, b, "setMessage", texts, e->NewStringUTF(w.text.c_str()));
      call(e, b, "setPositiveButton", "(Ljava/lang/CharSequence;Landroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;", e->NewStringUTF(w.button.c_str()), jobject(nullptr));
      call(e, b, "show", "()Landroid/app/AlertDialog;");
      return forgetExceptions(e);
    }
    if (w.first >= 0 && w.done > w.first + 0.02) w.text += "\nAbout " + minutes(seconds * (1 - w.done) / (w.done - w.first)) + " left.";
    if (!window_) {
      window_ = e->NewGlobalRef(create(e, "android/app/ProgressDialog", "(Landroid/content/Context;I)V", activity_->clazz, kTheme));
      callVoid(e, window_, "setTitle", "(Ljava/lang/CharSequence;)V", e->NewStringUTF(w.title.c_str()));
      callVoid(e, window_, "setProgressStyle", "(I)V", jint(1));  // ProgressDialog.STYLE_HORIZONTAL
      callVoid(e, window_, "setMax", "(I)V", jint(1000));
      callVoid(e, window_, "setProgressNumberFormat", "(Ljava/lang/String;)V", jstring(nullptr));
      callVoid(e, window_, "setCancelable", "(Z)V", jboolean(false));
      callVoid(e, window_, "setMessage", "(Ljava/lang/CharSequence;)V", e->NewStringUTF(w.text.c_str()));
      callVoid(e, window_, "show", "()V");
    }
    callVoid(e, window_, "setMessage", "(Ljava/lang/CharSequence;)V", e->NewStringUTF(w.text.c_str()));
    callVoid(e, window_, "setProgress", "(I)V", jint(1000 * w.done));
    forgetExceptions(e);
  }

  ANativeActivity* activity_ = nullptr;
  jobject window_ = nullptr;
  int timer_ = -1;
  std::mutex busy_;  // guards the rest
  Clock::time_point began_;
  Word word_;
};
Progress g_progress;

}  // namespace

std::string minutes(double seconds) {
  const long s = std::max(1L, long(seconds + 0.5));
  return (s < 60 ? "" : std::to_string(s / 60) + " min ") + std::to_string(s % 60) + " s";
}

void attachProgress(ANativeActivity* a, ALooper* looper) { g_progress.attach(a, looper); }
void beginProgress(const std::string& title) { g_progress.begin(title); }
void tellProgress(const std::string& text, double done) { g_progress.tell(text, done); }
void endProgress(const std::string& title, const std::string& text, const std::string& button) { g_progress.end(title, text, button); }

}  // namespace monarch_app
