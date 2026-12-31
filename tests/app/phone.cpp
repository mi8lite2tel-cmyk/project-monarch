// Stands in for the parts of Android that android/main.cpp uses, so that the app
// runs on Linux under QEMU: the files of an APK are a folder, the screen is a
// file and fingers come from a pipe (tests/common/screen.py knows both).
// Usage: phone <folder with assets> <folder for the app> <width> <height> <text at the end of the log>
#include <android/asset_manager.h>
#include <android/hardware_buffer.h>
#include <android/input.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// ---- signals
//
// Java code leaves it to the processor to find null pointers: its handler of SIGSEGV knows
// such places. Android keeps that handler in front of those that an app sets with functions
// of the C library. A system call would go past it. SIGQUIT belongs to a thread that writes
// down what the app is doing; everybody else has it blocked.

static struct sigaction g_ofApp;  // for SIGSEGV
extern "C" char java_null_check[];

static void onSegv(int sig, siginfo_t* info, void* context) {
  auto& pc = static_cast<ucontext_t*>(context)->uc_mcontext.pc;
  if (pc == reinterpret_cast<uintptr_t>(java_null_check)) pc += 4;
  else if (g_ofApp.sa_flags & SA_SIGINFO) g_ofApp.sa_sigaction(sig, info, context);
  else if (g_ofApp.sa_handler == SIG_DFL) _exit(128 + sig);
  else g_ofApp.sa_handler(sig);
}

extern "C" int sigaction(int sig, const struct sigaction* in, struct sigaction* out) noexcept {
  static auto* const real = reinterpret_cast<decltype(&sigaction)>(dlsym(RTLD_NEXT, "sigaction"));
  if (sig != SIGSEGV) return real(sig, in, out);
  static const int installed = [] {
    struct sigaction s = {};
    s.sa_sigaction = onSegv;
    s.sa_flags = SA_SIGINFO | SA_ONSTACK;
    return real(SIGSEGV, &s, nullptr);
  }();
  if (out) *out = g_ofApp;
  if (in) g_ofApp = *in;
  return installed;
}

extern "C" sighandler_t signal(int sig, sighandler_t handler) noexcept {
  struct sigaction s = {}, old = {};
  s.sa_handler = handler;
  s.sa_flags = SA_RESTART;
  return sigaction(sig, &s, &old) ? SIG_ERR : old.sa_handler;
}

// Every thread has a small stack for signals. The handlers of the app run there too.
static void setSignalStack() {
  static thread_local char stack[16 << 10];
  stack_t s = {};
  s.ss_sp = stack;
  s.ss_size = sizeof stack;
  sigaltstack(&s, nullptr);
}

extern "C" int pthread_create(pthread_t* id, const pthread_attr_t* attributes, void* (*run)(void*), void* argument) noexcept {
  static auto* const real = reinterpret_cast<decltype(&pthread_create)>(dlsym(RTLD_NEXT, "pthread_create"));
  struct Start { void* (*run)(void*); void* argument; };
  return real(id, attributes, [](void* p) {
    const Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    setSignalStack();
    return s.run(s.argument);
  }, new Start{run, argument});
}

static void runSomeJava() {
  __asm__ volatile("mov x9, #0\n.global java_null_check\njava_null_check: ldr w9, [x9]" ::: "x9", "memory");
}

static void startSignalCatcher() {
  sigset_t quit;
  sigemptyset(&quit);
  sigaddset(&quit, SIGQUIT);
  pthread_sigmask(SIG_BLOCK, &quit, nullptr);
  std::thread([quit] {
    for (int sig; !sigwait(&quit, &sig);) fputs("Java: here is what the app is doing\n", stderr);
  }).detach();
}

// ---- the screen: the phone scales the picture, the file keeps the size that the app gave it

struct ANativeWindow { int width, height; int bufferWidth, bufferHeight; std::vector<uint32_t> buffer; uint32_t* file; bool locked; };
static ANativeWindow g_window;

void ANativeWindow_acquire(ANativeWindow*) {}
void ANativeWindow_release(ANativeWindow*) {}
int32_t ANativeWindow_getWidth(ANativeWindow* w) { return w->bufferWidth ? w->bufferWidth : w->width; }
int32_t ANativeWindow_getHeight(ANativeWindow* w) { return w->bufferHeight ? w->bufferHeight : w->height; }
int32_t ANativeWindow_setBuffersGeometry(ANativeWindow* w, int32_t width, int32_t height, int32_t) { return w->bufferWidth = width, w->bufferHeight = height, 0; }
int32_t ANativeWindow_lock(ANativeWindow* w, ANativeWindow_Buffer* b, ARect*) {
  if (w->locked) abort();
  w->locked = true;
  const int stride = w->bufferWidth + 32;  // on a phone it is not the width either
  w->buffer.assign(size_t(stride) * size_t(w->bufferHeight), 0xffff00ff);
  *b = {w->bufferWidth, w->bufferHeight, stride, WINDOW_FORMAT_RGBX_8888, w->buffer.data(), {}};
  return 0;
}
int32_t ANativeWindow_unlockAndPost(ANativeWindow* w) {
  if (!w->locked) abort();
  __atomic_fetch_add(&w->file[2], 1, __ATOMIC_SEQ_CST);
  w->file[0] = uint32_t(w->bufferWidth);
  w->file[1] = uint32_t(w->bufferHeight);
  for (int y = 0; y < w->bufferHeight; y++) for (int x = 0; x < w->bufferWidth; x++) {
    const uint32_t c = w->buffer[size_t(y) * size_t(w->bufferWidth + 32) + size_t(x)];
    w->file[4 + y * w->bufferWidth + x] = (c & 0xff) << 16 | (c & 0xff00) | (c >> 16 & 0xff);
  }
  __atomic_fetch_add(&w->file[2], 1, __ATOMIC_SEQ_CST);
  w->locked = false;
  return 0;
}

// ---- layers over the window: what is on them is told, not shown

struct AHardwareBuffer { AHardwareBuffer_Desc is; std::vector<uint32_t> pixels; bool locked; };
int AHardwareBuffer_allocate(const AHardwareBuffer_Desc* want, AHardwareBuffer** b) {
  *b = new AHardwareBuffer{*want, {}, false};
  (*b)->is.stride = want->width + 16;  // as on the phone: a line is longer than the picture is wide
  (*b)->pixels.resize(size_t((*b)->is.stride) * want->height);
  return 0;
}
void AHardwareBuffer_release(AHardwareBuffer* b) { delete b; }
void AHardwareBuffer_describe(const AHardwareBuffer* b, AHardwareBuffer_Desc* is) { *is = b->is; }
int AHardwareBuffer_lock(AHardwareBuffer* b, uint64_t, int32_t, const ARect*, void** at) {
  if (std::exchange(b->locked, true)) abort();
  return *at = b->pixels.data(), 0;
}
int AHardwareBuffer_unlock(AHardwareBuffer* b, int32_t* done) {
  if (!std::exchange(b->locked, false)) abort();
  return *done = -1, 0;
}
struct ASurfaceControl { std::string name; int painted; bool shown; ARect at; };
struct ASurfaceTransaction { std::map<ASurfaceControl*, ASurfaceControl> next; };
static ASurfaceControl& next(ASurfaceTransaction* t, ASurfaceControl* c) { return t->next.try_emplace(c, *c).first->second; }
ASurfaceControl* ASurfaceControl_createFromWindow(ANativeWindow*, const char* name) { return new ASurfaceControl{name, 0, false, {}}; }
void ASurfaceControl_release(ASurfaceControl* c) { delete c; }
ASurfaceTransaction* ASurfaceTransaction_create() { return new ASurfaceTransaction; }
void ASurfaceTransaction_delete(ASurfaceTransaction* t) { delete t; }
void ASurfaceTransaction_reparent(ASurfaceTransaction* t, ASurfaceControl* c, ASurfaceControl* parent) { if (!parent) next(t, c).shown = false; }
void ASurfaceTransaction_setBuffer(ASurfaceTransaction* t, ASurfaceControl* c, AHardwareBuffer* b, int) {
  int& painted = next(t, c).painted = 0;
  for (uint32_t y = 0; y < b->is.height; y++) for (uint32_t x = 0; x < b->is.width; x++) painted += b->pixels[y * b->is.stride + x] >> 24 != 0;
}
void ASurfaceTransaction_setBufferTransparency(ASurfaceTransaction*, ASurfaceControl*, ASurfaceTransactionTransparency) {}
void ASurfaceTransaction_setGeometry(ASurfaceTransaction* t, ASurfaceControl* c, const ARect&, const ARect& to, int32_t) { next(t, c).at = to; }
void ASurfaceTransaction_setZOrder(ASurfaceTransaction*, ASurfaceControl*, int32_t) {}
void ASurfaceTransaction_setVisibility(ASurfaceTransaction* t, ASurfaceControl* c, ASurfaceTransactionVisibility v) { next(t, c).shown = v == ASURFACE_TRANSACTION_VISIBILITY_SHOW; }
void ASurfaceTransaction_apply(ASurfaceTransaction* t) {
  for (auto& [c, n] : t->next) {
    *c = n;
    fprintf(stderr, "layer %s: %s, %s, from %d %d to %d %d\n", n.name.c_str(), n.shown ? "shown" : "hidden", n.painted ? "painted" : "empty", n.at.left, n.at.top, n.at.right, n.at.bottom);
  }
}

// ---- files of the app

struct AAssetManager { std::string folder; };
struct AAsset { FILE* f; };
AAsset* AAssetManager_open(AAssetManager* m, const char* name, int) {
  FILE* f = fopen((m->folder + "/" + name).c_str(), "rb");
  return f ? new AAsset{f} : nullptr;
}
int AAsset_read(AAsset* a, void* to, size_t size) { return int(fread(to, 1, size, a->f)); }
off64_t AAsset_getLength64(AAsset* a) {
  struct stat s;
  return fstat(fileno(a->f), &s) ? -1 : s.st_size;
}
void AAsset_close(AAsset* a) { fclose(a->f); delete a; }

// ---- the loop of the main thread

struct Watch { ALooper_callbackFunc call; void* data; };
static std::map<int, Watch> g_watches;
ALooper* ALooper_forThread() { return reinterpret_cast<ALooper*>(&g_watches); }
int ALooper_addFd(ALooper*, int fd, int, int, ALooper_callbackFunc call, void* data) { return g_watches[fd] = {call, data}, 1; }

struct AInputEvent { int type, source, action, code, x, y; int64_t time; std::map<int, float> axes = {}; };
struct AInputQueue { std::deque<AInputEvent> events; ALooper_callbackFunc call; void* data; int finished; };
static AInputQueue g_queue;
void AInputQueue_attachLooper(AInputQueue* q, ALooper*, int, ALooper_callbackFunc call, void* data) { q->call = call; q->data = data; }
void AInputQueue_detachLooper(AInputQueue* q) { q->call = nullptr; }
int32_t AInputQueue_getEvent(AInputQueue* q, AInputEvent** e) {
  if (q->events.empty()) return -1;
  return *e = &q->events.front(), 0;
}
int32_t AInputQueue_preDispatchEvent(AInputQueue*, AInputEvent*) { return 0; }
void AInputQueue_finishEvent(AInputQueue* q, AInputEvent*, int) { q->events.pop_front(); q->finished++; }
int32_t AInputEvent_getType(const AInputEvent* e) { return e->type; }
int32_t AInputEvent_getSource(const AInputEvent* e) { return e->source; }
int32_t AKeyEvent_getAction(const AInputEvent* e) { return e->action; }
int32_t AKeyEvent_getScanCode(const AInputEvent* e) { return e->code; }
int32_t AKeyEvent_getKeyCode(const AInputEvent* e) { return e->source == AINPUT_SOURCE_GAMEPAD ? e->code : 0; }
int32_t AMotionEvent_getAction(const AInputEvent* e) { return e->action; }
int32_t AMotionEvent_getButtonState(const AInputEvent*) { return 0; }
size_t AMotionEvent_getPointerCount(const AInputEvent*) { return 1; }
int32_t AMotionEvent_getPointerId(const AInputEvent*, size_t) { return 0; }
float AMotionEvent_getX(const AInputEvent* e, size_t) { return float(e->x); }
float AMotionEvent_getY(const AInputEvent* e, size_t) { return float(e->y); }
float AMotionEvent_getAxisValue(const AInputEvent* e, int32_t axis, size_t) {
  auto a = e->axes.find(axis);
  return a == e->axes.end() ? 0 : a->second;
}
int64_t AMotionEvent_getEventTime(const AInputEvent* e) { return e->time; }

void ANativeActivity_setWindowFlags(ANativeActivity*, uint32_t, uint32_t) {}
int __android_log_print(int, const char*, const char* format, ...) {
  va_list v;
  va_start(v, format);
  int n = vfprintf(stderr, format, v);
  va_end(v);
  return n;
}

// ---- the few Java methods: every object and class is the same, methods go by their names

static jobject anything() { static int o; return reinterpret_cast<jobject>(&o); }
static bool g_recreate;  // the app wants its activity made anew
static JNINativeInterface javaFunctions() {
  JNINativeInterface f = {};
  f.GetObjectClass = [](JNIEnv*, jobject) { return static_cast<jclass>(anything()); };
  f.FindClass = [](JNIEnv*, const char*) { return static_cast<jclass>(anything()); };
  f.GetMethodID = [](JNIEnv*, jclass, const char* name, const char*) { return reinterpret_cast<jmethodID>(const_cast<char*>(name)); };
  f.GetStaticMethodID = f.GetMethodID;
  f.GetFieldID = [](JNIEnv*, jclass, const char*, const char*) { return reinterpret_cast<jfieldID>(anything()); };
  f.SetIntField = [](JNIEnv*, jobject, jfieldID, jint) {};
  f.CallObjectMethodV = [](JNIEnv*, jobject, jmethodID, va_list) { return anything(); };
  f.CallVoidMethodV = [](JNIEnv*, jobject, jmethodID m, va_list) { if (!strcmp(reinterpret_cast<const char*>(m), "recreate")) g_recreate = true; };
  f.CallStaticIntMethodV = [](JNIEnv*, jclass, jmethodID, va_list) { return jint(7); };
  f.CallIntMethodV = [](JNIEnv*, jobject, jmethodID m, va_list) {
    const char* name = reinterpret_cast<const char*>(m);
    return jint(!strcmp(name, "getWidth") ? g_window.width : !strcmp(name, "getHeight") ? g_window.height : 0);
  };
  f.NewStringUTF = [](JNIEnv*, const char* s) { fprintf(stderr, "text for Java: %.200s\n", s); return static_cast<jstring>(anything()); };
  f.GetStringUTFChars = [](JNIEnv*, jstring, jboolean*) { return "text from Java"; };
  f.ReleaseStringUTFChars = [](JNIEnv*, jstring, const char*) {};
  f.NewObjectV = [](JNIEnv*, jclass, jmethodID, va_list) { return anything(); };
  f.CallStaticObjectMethodV = [](JNIEnv*, jclass, jmethodID, va_list) { return anything(); };
  f.NewGlobalRef = [](JNIEnv*, jobject o) { return o; };
  f.DeleteGlobalRef = [](JNIEnv*, jobject) {};
  f.ExceptionCheck = [](JNIEnv*) { return jboolean(0); };
  f.ExceptionOccurred = [](JNIEnv*) { return jthrowable(nullptr); };
  f.ExceptionClear = [](JNIEnv*) {};
  f.PushLocalFrame = [](JNIEnv*, jint) { return jint(0); };
  f.PopLocalFrame = [](JNIEnv*, jobject) { return jobject(nullptr); };
  return f;
}

// "motion x y", "button 1 down", "key code down" in pixels of the picture become fingers and keys of the phone.
// "padkey code down" and "padaxis axis thousandths" are for a gamepad, with the numbers of Android.
static void act(const char* line) {
  static int x, y;
  static bool touched;
  static std::map<int, float> axes;
  char kind[16];
  int a, b;
  if (sscanf(line, "%15s %d %d", kind, &a, &b) != 3) return;
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  const int64_t now = int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  if (!strcmp(kind, "motion")) x = a * g_window.width / g_window.bufferWidth, y = b * g_window.height / g_window.bufferHeight;
  if (!strcmp(kind, "motion") && touched) g_queue.events.push_back({AINPUT_EVENT_TYPE_MOTION, AINPUT_SOURCE_TOUCHSCREEN, AMOTION_EVENT_ACTION_MOVE, 0, x, y, now});
  if (!strcmp(kind, "button")) touched = b, g_queue.events.push_back({AINPUT_EVENT_TYPE_MOTION, AINPUT_SOURCE_TOUCHSCREEN, b ? AMOTION_EVENT_ACTION_DOWN : AMOTION_EVENT_ACTION_UP, 0, x, y, now});
  if (!strcmp(kind, "key")) g_queue.events.push_back({AINPUT_EVENT_TYPE_KEY, AINPUT_SOURCE_KEYBOARD, b ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP, a, 0, 0, now});
  if (!strcmp(kind, "padkey")) g_queue.events.push_back({AINPUT_EVENT_TYPE_KEY, AINPUT_SOURCE_GAMEPAD, b ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP, a, 0, 0, now});
  if (!strcmp(kind, "padaxis")) axes[a] = float(b) / 1000, g_queue.events.push_back({AINPUT_EVENT_TYPE_MOTION, AINPUT_SOURCE_JOYSTICK, AMOTION_EVENT_ACTION_MOVE, 0, 0, 0, now, axes});
}

int main(int argc, char** argv) {
  // Java takes this place for its objects if it is free.
  mmap(reinterpret_cast<void*>(0x2000000), 512 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (argc < 5) return 2;  // more: the name of a second process like ":game", and a folder for its screen and input
  setSignalStack();
  signal(SIGSEGV, SIG_DFL);
  startSignalCatcher();
  const std::string folder = argv[2], window = argc > 6 ? argv[6] : folder;
  g_window.width = atoi(argv[3]);
  g_window.height = atoi(argv[4]);
  const size_t size = 16 + size_t(g_window.width) * size_t(g_window.height) * 4;
  int file = open((window + "/screen").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (file < 0 || ftruncate(file, off_t(size))) return 2;
  g_window.file = static_cast<uint32_t*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0));
  mkfifo((window + "/input").c_str(), 0600);
  int input = open((window + "/input").c_str(), O_RDWR | O_CLOEXEC);

  static AAssetManager assets{argv[1]};
  static ANativeActivityCallbacks callbacks = {};
  static JNINativeInterface java = javaFunctions();
  static JNIEnv env;
  env.functions = &java;
  static ANativeActivity activity = {};
  activity.callbacks = &callbacks;
  activity.env = &env;
  // Other threads get no Java, so there is no internet.
  static JNIInvokeInterface machine = {};
  machine.GetEnv = [](JavaVM*, void**, jint) { return jint(JNI_EDETACHED); };
  machine.AttachCurrentThread = [](JavaVM*, JNIEnv**, void*) { return jint(JNI_ERR); };
  static JavaVM vm;
  vm.functions = &machine;
  activity.vm = &vm;
  activity.clazz = anything();
  activity.assetManager = &assets;
  activity.internalDataPath = activity.externalDataPath = folder.c_str();
  auto tell = [&](auto callback, auto... v) { if (callback) callback(&activity, v...); };
  auto create = [&] {
    callbacks = {};
    ANativeActivity_onCreate(&activity, nullptr, 0);
    tell(callbacks.onResume);
    tell(callbacks.onInputQueueCreated, &g_queue);
    tell(callbacks.onNativeWindowCreated, &g_window);
    tell(callbacks.onWindowFocusChanged, 1);
  };
  create();

  for (std::string line;;) {
    std::vector<pollfd> wait{{input, POLLIN, 0}};
    for (auto& [fd, w] : g_watches) wait.push_back({fd, POLLIN, 0});
    if (poll(wait.data(), wait.size(), -1) < 0) continue;
    runSomeJava();
    for (size_t i = 1; i < wait.size(); i++) if (wait[i].revents) {
      const Watch w = g_watches[wait[i].fd];
      if (!w.call(wait[i].fd, ALOOPER_EVENT_INPUT, w.data)) g_watches.erase(wait[i].fd);
    }
    if (std::exchange(g_recreate, false)) {
      tell(callbacks.onPause), tell(callbacks.onNativeWindowDestroyed, &g_window), tell(callbacks.onInputQueueDestroyed, &g_queue), tell(callbacks.onDestroy);
      create();
    }
    for (char c; wait[0].revents && read(input, &c, 1) == 1;) {
      if (c != '\n') { line += c; continue; }
      if (line == "background 1 0") tell(callbacks.onPause), tell(callbacks.onNativeWindowDestroyed, &g_window);
      else if (line == "background 0 0") g_window.bufferWidth = g_window.bufferHeight = 0, tell(callbacks.onResume), tell(callbacks.onNativeWindowCreated, &g_window);
      else act(line.c_str());
      line.clear();
      if (!g_queue.events.empty() && g_queue.call) g_queue.call(0, ALOOPER_EVENT_INPUT, g_queue.data);
      break;
    }
  }
}
