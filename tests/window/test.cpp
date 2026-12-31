// A window of Android belongs to one side at a time: the processor or the video driver.
// Games show a first picture without Vulkan, then Vulkan has to get the same window.
// The window here behaves like Android's and has its table (system/window.h).
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <vector>

#include "../../android/screen.h"

enum { kNobody = 0, kDriver = 1, kProcessor = 2, kConnect = 13, kDisconnect = 14 };

struct Base { int magic, version; void* reserved[4]; void (*incRef)(Base*); void (*decRef)(Base*); };
struct ANativeWindow {
  Base common;
  const uint32_t flags = 0;
  const int minSwapInterval = 0, maxSwapInterval = 1;
  const float xdpi = 0, ydpi = 0;
  intptr_t oem[4];
  int (*setSwapInterval)(ANativeWindow*, int);
  int (*dequeueBuffer_DEPRECATED)(ANativeWindow*, void**);
  int (*lockBuffer_DEPRECATED)(ANativeWindow*, void*);
  int (*queueBuffer_DEPRECATED)(ANativeWindow*, void*);
  int (*query)(const ANativeWindow*, int, int*);
  int (*perform)(ANativeWindow*, int, ...);
  int owner = kNobody, pictures = 0, references = 0;
  std::vector<uint32_t> bits;
};

static int perform(ANativeWindow* w, int operation, ...) {
  va_list rest;
  va_start(rest, operation);
  const int who = va_arg(rest, int);
  va_end(rest);
  if (operation == kConnect && w->owner == kNobody) return w->owner = who, 0;
  if (operation == kDisconnect && w->owner == who) return w->owner = kNobody, 0;
  return -22;
}
static void start(ANativeWindow& w) { w.common.magic = 0x5f776e64, w.perform = perform; }

void ANativeWindow_acquire(ANativeWindow* w) { w->references++; }
void ANativeWindow_release(ANativeWindow* w) { w->references--; }
int32_t ANativeWindow_getWidth(ANativeWindow*) { return 320; }
int32_t ANativeWindow_getHeight(ANativeWindow*) { return 144; }
int32_t ANativeWindow_setBuffersGeometry(ANativeWindow*, int32_t, int32_t, int32_t) { return 0; }
int32_t ANativeWindow_lock(ANativeWindow* w, ANativeWindow_Buffer* b, ARect*) {
  if (w->owner == kDriver) return -22;
  w->owner = kProcessor;  // and stays so after the picture
  w->bits.resize(320 * 144);
  *b = {320, 144, 320, WINDOW_FORMAT_RGBX_8888, w->bits.data(), {}};
  return 0;
}
int32_t ANativeWindow_unlockAndPost(ANativeWindow* w) { return w->pictures++, 0; }

void monarch_x11::pictureSize(int& width, int& height) { width = 320, height = 144; }

static int g_failed = 0;
static void expect(bool right, const char* what) { if (!right) printf("%s\n", what), g_failed = 1; }

int main() {
  static ANativeWindow first, second;
  start(first), start(second);
  const std::vector<uint32_t> picture(320 * 144);
  monarch_app::Surface s;
  s.measured(320, 144);
  s.set(&first);
  s.show(picture.data(), 320, 144, 320);
  expect(first.pictures == 1 && first.owner == kProcessor, "the first picture is not there");
  auto native = s.nativeWindow(std::chrono::seconds(1));
  expect(native.window == &first && !first.perform(&first, kConnect, kDriver), "Vulkan does not get the window");
  s.show(picture.data(), 320, 144, 320);
  expect(first.pictures == 1, "the processor draws over Vulkan");

  // Android gives a new window that nobody has drawn into. There is nothing to take back.
  s.set(&second);
  native = s.nativeWindow(std::chrono::seconds(1));
  expect(native.window == &second && !second.perform(&second, kConnect, kDriver), "Vulkan does not get the new window");
  s.nativeWindow(std::chrono::seconds(1));
  expect(second.owner == kDriver, "Vulkan has lost the window");
  if (!g_failed) puts("window: Vulkan gets it after the processor has drawn");
  return g_failed;
}
