#include "logs.h"

#include <android/asset_manager.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "java.h"
#include "web.h"

namespace monarch_app {
namespace {

namespace fs = std::filesystem;

std::string textOf(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}

// ---- what is in a log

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
  // Nor how to write to them.
  auto partOfName = [](char c) { return isalnum(static_cast<unsigned char>(c)) || strchr("._%+-", c); };
  for (size_t at = 0; (at = rest.find('@', at)) != rest.npos; at++) {
    size_t from = at, end = at + 1;
    while (from && partOfName(rest[from - 1])) from--;
    while (end < rest.size() && (isalnum(static_cast<unsigned char>(rest[end])) || rest[end] == '.' || rest[end] == '-')) end++;
    const size_t dot = rest.substr(at, end - at).find('.');
    if (from < at && dot != rest.npos && at + dot + 1 < end && isalpha(static_cast<unsigned char>(rest[at + dot + 1]))) rest.replace(from, end - from, "<address>"), at = from;
  }
  return rest;
}

std::string lastOf(const std::string& text, size_t size) { return text.substr(text.size() - std::min(text.size(), size)); }

#ifndef MONARCH_SECONDS_AFTER_FAULT
#define MONARCH_SECONDS_AFTER_FAULT 45
#endif
constexpr int kSecondsAfterFault = MONARCH_SECONDS_AFTER_FAULT;  // then the log of a running game is sent
constexpr size_t kMost = 1 << 20;  // of one log in the file that is sent

#ifndef MONARCH_BUILD
#define MONARCH_BUILD "unknown"
#endif
constexpr char kBuild[] = "monarch: build " MONARCH_BUILD "\n";  // the first line of each log
constexpr char kSent[] = "monarch: this log is for the server\n";

// The end of the last log if the game could not go on, failed or broke off while it was visible, else nothing.
std::string brokenLog(const std::string& path) {
  const std::string text = textOf(path);
  if (!text.starts_with(kBuild)) return {};  // what an older version of the app did says nothing about this one
  const size_t visible = text.rfind(kVisible), hidden = text.rfind(kHidden), ended = text.find(kEnded);
  if (text.find(kSent) != std::string::npos) return {};
  if (text.find(kFailed) == std::string::npos && (visible == std::string::npos || (ended != std::string::npos && text.compare(ended + strlen(kEnded), 2, "0\n") == 0) || (hidden != std::string::npos && hidden > visible))) return {};
  return kBuild + lastOf(forSending(text.substr(strlen(kBuild))), kMost);
}

// Faults that a game may survive, or that say why it did not. With words: what the player reads about them.
struct Fault { const char* sign; const char* words; };
constexpr Fault kFaults[] = {
    {"monarch: the graphics processor is lost", "The graphics chip stopped. The next start draws in another way."},
    {"monarch: the own video driver does not start", "Monarch's own video driver does not start; the one of the phone is used."},
    {" draws nothing, the game goes on", "The video driver refuses some shaders: parts of the picture are missing."},
    {"monarch: the driver refuses pipeline", nullptr},  // another form of the shader may do
    {"monarch: the video driver says", nullptr},
    {" has not been recompiled", "The game asks for a library that Monarch has not translated."},
    {" has no native version", "The game asks for a function that Monarch does not have."},
    {", and Monarch does not know where to get it", "The game needs a library that Monarch cannot find."},
    {"monarch: it was not translated", "A part of the game could not be translated."},
    {"before, translating it now", nullptr},
    {"monarch: system call ", "The game asks Android for something that Monarch does not know."},
    {"monarch: X11 request ", "The game asks its window for something that Monarch does not know."},
    {"monarch: Android does not give a place on the screen", "Android does not give the game a place on the screen."},
    {"monarch: no pictures of ", "The video driver gives no pictures for the screen."},
    {"monarch: signal ", "The game crashed."},
    {kFailed, "Monarch could not go on."},
};
bool hasFaults(const std::string& log) {
  return std::any_of(std::begin(kFaults), std::end(kFaults), [&](const Fault& f) { return log.find(f.sign) != log.npos; });
}
std::string wordsAbout(const std::string& log) {
  std::string text;
  for (auto& f : kFaults) if (f.words && log.find(f.sign) != log.npos) text += std::string("\n- ") + f.words;
  return text;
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

// How the last processes of the app ended, in Android's words: no log of the app can say that itself.
std::string lastEnds(JNIEnv* e, jobject activity) {
  std::string text;
  jobject manager = call(e, activity, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", e->NewStringUTF("activity"));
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

// ---- the way to the server

struct {
  ANativeActivity* activity = nullptr;
  std::string server;  // empty: none
  std::string folder;  // of the logs
  std::string outbox, consent;
  std::string broken;  // without a server: the log to share
  bool isGame = false;
  std::atomic<char> always = '?';  // 'y', 'n': what the player has said about logs of games with errors
  std::atomic<bool> unasked = true;  // one question for each new log is enough
  std::atomic<int> run = 0;          // of games
  std::atomic<int> told = -1;        // the last run whose faults have been sent
} g;

// Windows are the business of the main thread.
class MainThread {
 public:
  void attach(ALooper* looper) {
    wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    ALooper_addFd(looper, wake_, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, [](int fd, int, void* self) {
      uint64_t n;
      if (read(fd, &n, sizeof n) > 0) static_cast<MainThread*>(self)->work();
      return 1;
    }, this);
  }
  void run(std::function<void(JNIEnv*)> what) {
    std::lock_guard lock(busy_);
    tasks_.push_back(std::move(what));
    const uint64_t one = 1;
    if (write(wake_, &one, sizeof one) < 0) fprintf(stderr, "monarch: the main thread does not listen\n");
  }

 private:
  void work() {
    std::vector<std::function<void(JNIEnv*)>> tasks;
    {
      std::lock_guard lock(busy_);
      tasks.swap(tasks_);
    }
    JNIEnv* e = g.activity->env;
    for (auto& t : tasks) {
      if (e->PushLocalFrame(64)) break;
      t(e);
      forgetExceptions(e);
      e->PopLocalFrame(nullptr);
    }
  }
  int wake_ = -1;
  std::mutex busy_;
  std::vector<std::function<void(JNIEnv*)>> tasks_;
} g_main;

// Lets the player send a log with another app: all of it as a file, and its end as text, because
// messengers cut a long text into pieces. android/java/org/projectmonarch/Log.java gives the file out.
void share(const char* title, const std::string& game, const std::string& rest) {
  std::string end, line;
  for (std::istringstream lines(lastOf(game, 20000)); std::getline(lines, line);) end += line.substr(0, 300) + '\n';
  const std::string text = kBuild + lastOf(end, 3000);

  ANativeActivity* a = g.activity;
  JNIEnv* e = a->env;
  const std::string folder = a->internalDataPath + std::string("/log"), name = "monarch-log-" + std::to_string(time(nullptr)) + ".txt";
  std::error_code error;
  fs::remove_all(folder, error);
  fs::create_directory(folder, error);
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

// A line at the edge of the screen that goes away by itself.
void say(const std::string& text) {
  fprintf(stderr, "monarch: %s\n", text.c_str());
  g_main.run([text](JNIEnv* e) {
    jclass type = e->FindClass("android/widget/Toast");
    jobject toast = e->CallStaticObjectMethod(type, e->GetStaticMethodID(type, "makeText", "(Landroid/content/Context;Ljava/lang/CharSequence;I)Landroid/widget/Toast;"),
                                              g.activity->clazz, e->NewStringUTF(text.c_str()), jint(1));
    if (toast) callVoid(e, toast, "show", "()V");
  });
}

// Questions with buttons. Main thread.
class Questions {
 public:
  bool attach(JNIEnv* e, jobject activity) {
    // FindClass only knows the classes of Android here.
    jobject loader = call(e, activity, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject type = loader && !e->ExceptionCheck() ? call(e, loader, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", e->NewStringUTF("org.projectmonarch.Choice")) : nullptr;
    if (type && !e->ExceptionCheck()) {
      const JNINativeMethod chosen{const_cast<char*>("chosen"), const_cast<char*>("(II)V"), reinterpret_cast<void*>(&Questions::chosen)};
      if (!e->RegisterNatives(static_cast<jclass>(type), &chosen, 1)) type_ = static_cast<jclass>(e->NewGlobalRef(type));
    }
    forgetExceptions(e);
    return type_;
  }
  struct Button { const char* text; std::function<void()> pressed; };
  // The player may also go back without an answer.
  void ask(JNIEnv* e, const char* title, const std::string& text, std::vector<Button> buttons) {
    jobject b = create(e, "android/app/AlertDialog$Builder", "(Landroid/content/Context;I)V", g.activity->clazz, jint(0x010302d1));  // android.R.style.Theme_DeviceDefault_Dialog_Alert
    const char* const texts = "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;";
    call(e, b, "setTitle", texts, e->NewStringUTF(title));
    call(e, b, "setMessage", texts, e->NewStringUTF(text.c_str()));
    jobject listener = e->NewObject(type_, e->GetMethodID(type_, "<init>", "(I)V"), jint(++last_));
    const char* const places[] = {"setPositiveButton", "setNegativeButton", "setNeutralButton"};  // -1, -2, -3
    for (size_t i = 0; i < buttons.size(); i++)
      call(e, b, places[i], "(Ljava/lang/CharSequence;Landroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;", e->NewStringUTF(buttons[i].text), listener);
    call(e, b, "show", "()Landroid/app/AlertDialog;");
    buttons_ = std::move(buttons);
  }

 private:
  static void JNICALL chosen(JNIEnv*, jclass, jint question, jint button);
  jclass type_ = nullptr;
  jint last_ = 0;  // only the newest question counts
  std::vector<Button> buttons_;
} g_questions;

void Questions::chosen(JNIEnv*, jclass, jint question, jint button) {
  const size_t at = size_t(-1 - button);
  if (question != g_questions.last_ || at >= g_questions.buttons_.size()) return;
  const auto pressed = std::move(g_questions.buttons_[at].pressed);
  g_questions.buttons_.clear();
  pressed();
}

std::string packed(const std::string& text) {
  z_stream z{};
  if (deflateInit2(&z, 9, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) throw std::runtime_error("cannot pack a log");  // 16: as gzip
  std::string to(deflateBound(&z, text.size()), 0);
  z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(text.data()));
  z.avail_in = uInt(text.size());
  z.next_out = reinterpret_cast<Bytef*>(to.data());
  z.avail_out = uInt(to.size());
  const int result = deflate(&z, Z_FINISH);
  to.resize(z.total_out);
  deflateEnd(&z);
  if (result != Z_STREAM_END) throw std::runtime_error("cannot pack a log");
  return to;
}

// Logs wait in a folder until the server has them, also over the end of the app. One thread empties it.
class Outbox {
 public:
  void add(const char* kind, const std::string& text) {
    std::lock_guard lock(busy_);
    std::error_code error;
    fs::create_directory(g.outbox, error);
    std::vector<fs::path> all = waiting();
    for (size_t i = 0; i + kMostWaiting <= all.size(); i++) fs::remove(all[i], error);
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    char name[64];
    snprintf(name, sizeof name, "/%011lld%09ld-%s", static_cast<long long>(t.tv_sec), t.tv_nsec, kind);
    const std::string path = g.outbox + name;
    std::ofstream file(path + ".part", std::ios::binary);
    if (!(file << packed(text)).flush()) throw std::runtime_error("cannot keep a log");
    file.close();
    fs::rename(path + ".part", path + ".gz");
  }
  bool has(const char* kind) {
    std::lock_guard lock(busy_);
    const auto all = waiting();
    return std::any_of(all.begin(), all.end(), [&](const fs::path& p) { return p.stem().string().ends_with(kind); });
  }
  void drop(const char* kind) {
    std::lock_guard lock(busy_);
    std::error_code error;
    for (auto& p : waiting()) if (p.stem().string().ends_with(kind)) fs::remove(p, error);
  }
  // There is something to send, or the player has allowed it.
  void send() {
    std::lock_guard lock(busy_);
    word_ = true;
    if (!std::exchange(works_, true)) std::thread([this] { work(); }).detach();
    changed_.notify_one();
  }

 private:
  static constexpr size_t kMostWaiting = 10;

  static std::vector<fs::path> waiting() {  // the oldest first
    std::vector<fs::path> all;
    std::error_code error;
    for (auto& f : fs::directory_iterator(g.outbox, error)) if (f.path().extension() == ".gz") all.push_back(f.path());
    std::sort(all.begin(), all.end());
    return all;
  }

  void work() {
    constexpr int kPauses[] = {20, 180};  // seconds. After that the next log or the next start of the app tries again.
    size_t tries = 0;
    bool left = false;
    std::unique_lock lock(busy_);
    for (;;) {
      const auto word = [&] { return word_; };
      if (left && tries < std::size(kPauses)) changed_.wait_for(lock, std::chrono::seconds(kPauses[tries++]), word);
      else changed_.wait(lock, word);
      if (std::exchange(word_, false)) tries = 0;
      const auto all = waiting();
      lock.unlock();
      left = !deliver(all, tries == 0);
      lock.lock();
    }
  }

  // Whether nothing is left that the server may still take.
  static bool deliver(const std::vector<fs::path>& all, bool first) {
    int sent = 0;
    std::string problem;
    for (auto& path : all) {
      const std::string name = path.stem().string(), kind = name.substr(name.find('-') + 1);
      if (kind != "manual" && g.always != 'y') continue;
      const std::string body = textOf(path);
      if (body.empty()) continue;
      Answer answer{};
      try {
        answer = post(g.activity->vm, g.server + "/v1/logs", {{"Content-Type", "text/plain"}, {"Content-Encoding", "gzip"}, {"X-Monarch-Kind", kind}}, body);
      } catch (std::exception& e) {
        problem = e.what();
        break;
      }
      const bool refused = answer.code == 400 || answer.code == 413 || answer.code == 415;  // it will not change its mind
      if (answer.code != 201 && !refused) {
        problem = "the server answers " + std::to_string(answer.code);
        break;
      }
      std::error_code error;
      fs::remove(path, error);
      if (refused) say("The server does not take this log (" + std::to_string(answer.code) + ").");
      else sent++, fprintf(stderr, "monarch: the server has the log: %.100s\n", answer.text.c_str());
    }
    if (sent) say(sent == 1 ? "The log is with the developers of Monarch now." : std::to_string(sent) + " logs are with the developers of Monarch now.");
    if (problem.empty()) return true;
    size_t at;  // the address of the server is not for everyone who gets this log
    while ((at = problem.find(g.server.substr(g.server.find("//") + 2))) != problem.npos) problem.replace(at, g.server.size() - g.server.find("//") - 2, "<server>");
    fprintf(stderr, "monarch: the log waits: %s\n", problem.c_str());
    if (first) say("The log cannot be sent now. Monarch will try again.");
    return false;
  }

  std::mutex busy_;
  std::condition_variable changed_;
  bool word_ = false, works_ = false;
} g_outbox;

void decide(char always) {
  g.always = always;
  std::ofstream(g.consent) << always;
  if (always == 'n') g_outbox.drop("crash"), g_outbox.drop("problem");
  else g_outbox.send();
}

void askForConsent(JNIEnv* e) {
  g_questions.ask(e, "Send this log?",
                  "The game had errors:" + wordsAbout(textOf(g.folder + "/game/log.txt")) + "\n\nIts log tells the developers of Monarch why. It names the game, the graphics driver and the errors of Monarch and Android, "
                  "not your Steam ID or mail address.\n\nShall Monarch send such logs by itself, also while a game goes on in spite of errors? The key Log of the keyboard changes that later.",
                  {{"Always send", [] { decide('y'); }}, {"Never", [] { decide('n'); }}});
}

// Whether the player has pushed the app away, perhaps because nothing moved any more. For Android that ends all its
// processes. `ends` is what lastEnds() says, the newest first.
bool closedByHand(const std::string& ends, bool game) {
  for (size_t at = 0; (at = ends.find(" process=", at)) != ends.npos; at++) {
    const size_t name = ends.find(" reason=", at + 1);
    if (name == ends.npos || ends.substr(at, name - at).ends_with(":game") != game) continue;
    return ends.compare(name, 11, " reason=10 ") == 0;  // REASON_USER_REQUESTED
  }
  return false;
}

// What belongs to every log.
std::string surroundings(bool* byHand = nullptr, bool game = true) {
  std::string ends;
  try {
    const Attached attached(g.activity->vm);
    ends = lastEnds(attached.env, g.activity->clazz);
  } catch (std::exception& e) { ends = e.what(); }
  const bool closed = byHand && closedByHand(ends, game);
  if (byHand) *byHand = closed;
  return std::string(closed ? "monarch: closed by hand\n" : "") + "monarch: how the app ended: " + ends + "\nmonarch: the system says:\n" + lastOf(systemLog(), kMost);
}

void keep(const char* kind, const std::string& text) try {
  g_outbox.add(kind, text);
  if (strcmp(kind, "manual")) g.unasked = true;
} catch (std::exception& e) {
  fprintf(stderr, "monarch: %s\n", e.what());
}

// Sends what waits, or asks whether that may be.
void sendAll() {
  if (g.always == '?' && (g_outbox.has("crash") || g_outbox.has("problem")) && g.unasked.exchange(false)) g_main.run(askForConsent);
  if (g_outbox.has("")) g_outbox.send();
}

// The log of a game that goes on, or that has ended well, in spite of faults. Once for each run.
void sendIfFaulty(int run) {
  if (g.server.empty() || g.always == 'n' || g.told == run) return;
  const std::string text = textOf(g.folder + "/game/log.txt");
  if (!text.starts_with(kBuild) || !hasFaults(text) || text.find(kSent) != text.npos) return;
  g.told = run;
  keep("problem", kBuild + lastOf(forSending(text.substr(strlen(kBuild))), kMost) + surroundings());
}

void keepBroken(const std::string& text, bool game) {
  bool byHand;
  const std::string rest = surroundings(&byHand, game);
  keep(byHand ? "problem" : "crash", text + rest);
}

// Not the main thread.
void sendIfBroken(const std::string& path) {
  if (g.server.empty() || g.always == 'n') return;
  const std::string text = brokenLog(path);
  if (text.empty()) return;
  if (const int fd = open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC); fd >= 0) {  // once is enough
    if (write(fd, kSent, strlen(kSent)) < 0) fprintf(stderr, "monarch: cannot mark a log\n");
    close(fd);
  }
  keepBroken(text, path.ends_with("/game/log.txt"));
}

}  // namespace

void beginLog(ANativeActivity* activity, ALooper* looper, const std::string& folder, bool isGame) {
  g.activity = activity;
  g.folder = folder;
  g.isGame = isGame;
  const std::string inside = activity->internalDataPath;
  g.outbox = inside + "/unsent";
  g.consent = inside + "/send-logs";
  if (AAsset* a = AAssetManager_open(activity->assetManager, "logs", AASSET_MODE_BUFFER)) {
    g.server.resize(size_t(AAsset_getLength64(a)));
    if (AAsset_read(a, g.server.data(), g.server.size()) != int(g.server.size())) g.server.clear();
    AAsset_close(a);
    while (!g.server.empty() && (isspace(static_cast<unsigned char>(g.server.back())) || g.server.back() == '/')) g.server.pop_back();
  }
  if (g.server.find("//") == g.server.npos || !g_questions.attach(activity->env, activity->clazz)) g.server.clear();
  const std::string last = brokenLog(folder + "/log.txt");
  redirectOutput(folder);
  if (g.server.empty()) { g.broken = last; return; }
  if (isGame) return;  // the process of Steam sends its log
  g_main.attach(looper);
  if (const std::string said = textOf(g.consent); said == "y" || said == "n") g.always = said[0];
  std::thread([last, folder] {
    if (!last.empty() && g.always != 'n') keepBroken(last, false);
    sendIfBroken(folder + "/game/log.txt");  // if both ended at once
    sendAll();  // and what is left from before
  }).detach();
}

const char* build() { return MONARCH_BUILD; }
bool sendsLogs() { return !g.server.empty(); }

bool shareBrokenLog() {
  if (g.broken.empty()) return false;
  share("The game broke off last time. Send its log?", std::exchange(g.broken, {}), surroundings());
  return true;
}

void offerLog() {
  const std::string faults = wordsAbout(textOf(g.folder + "/game/log.txt"));
  auto game = [] { return kBuild + ("monarch: the last game:\n" + lastOf(forSending(textOf(g.folder + "/game/log.txt")), kMost)); };
  auto rest = [] { return "monarch: Steam:\n" + lastOf(forSending(textOf(g.folder + "/log.txt")), kMost) + surroundings(); };
  auto pass = [=] { share("Send the log?", game(), rest()); };
  if (g.server.empty()) return pass();
  const bool always = g.always == 'y';
  JNIEnv* e = g.activity->env;
  if (e->PushLocalFrame(64)) return;
  g_questions.ask(e, "The log of the last game", (faults.empty() ? "Monarch has not noticed errors." : "Errors of the last game:" + faults) + "\n\n" + (always ? "Monarch sends logs with errors to the developers by itself." : "Monarch does not send logs by itself."),
                  {{"Send now", [=] { std::thread([=] {
                     keep("manual", game() + rest());
                     g_outbox.send();
                   }).detach(); }},
                   {always ? "Stop sending by itself" : "Always send by itself", [=] { decide(always ? 'n' : 'y'); }},
                   {"Share as a file", pass}});
  forgetExceptions(e);
  e->PopLocalFrame(nullptr);
}

bool gameBroke() { return !brokenLog(g.folder + "/game/log.txt").empty(); }

void watchGameLog() {
  const std::string path = g.folder + "/game/log.txt";
  std::thread([path, run = ++g.run] {
    // Most errors come together. A game that runs may last for hours, and then Android may end it without a word.
    for (int seconds = 0; seconds < kSecondsAfterFault;) {
      sleep(1);
      if (g.run != run) return;
      std::error_code error;
      if (seconds || (fs::file_size(path, error) && !error && hasFaults(textOf(path)))) seconds++;
      else for (int i = 0; i < 9 && g.run == run; i++) sleep(1);
    }
    if (g.run != run) return;
    sendIfFaulty(run);
    if (g.always == 'y') g_outbox.send();  // the question waits until the game has ended
  }).detach();
}

void sendGameLog() {
  const int run = g.run++;  // the watch is over
  sleep(1);  // the last words of the process and what Android says about its end
  const std::string path = g.folder + "/game/log.txt", text = textOf(path);
  if (brokenLog(path).empty()) sendIfFaulty(run);
  else sendIfBroken(path);
  sendAll();
  if (g.always != '?' && !wordsAbout(text).empty()) say("The game had errors. The key Log shows them.");
}

void sendOwnLog() {
  sendIfBroken(g.folder + "/log.txt");
  sendAll();
}

}  // namespace monarch_app
