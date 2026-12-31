// The screen of a phone for own_driver.cpp, and how the driver is found. All of this is in the NDK: the memory
// of a picture is an AHardwareBuffer, its dma-buf comes over a socket as it would to another process, and
// ASurfaceTransaction gives it to the screen without a copy.
#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "../x11/server.h"
#include "own_driver.h"

namespace monarch_vulkan {
namespace {

std::atomic<bool> g_works = false;
std::function<void()> g_onFirst;

// The first file that comes with the buffer is the memory of its pixels.
int memoryOf(AHardwareBuffer* buffer) {
  int both[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, both)) return -1;
  int first = -1;
  if (!AHardwareBuffer_sendHandleToUnixSocket(buffer, both[0])) {
    char data[4096];
    alignas(cmsghdr) char files[CMSG_SPACE(64 * sizeof(int))];
    iovec part{data, sizeof data};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = files;
    message.msg_controllen = sizeof files;
    if (recvmsg(both[1], &message, MSG_CMSG_CLOEXEC) > 0)
      for (cmsghdr* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
          int fd;
          memcpy(&fd, CMSG_DATA(c) + i * sizeof fd, sizeof fd);
          if (first < 0) first = fd;
          else close(fd);
        }
      }
  }
  close(both[0]);
  close(both[1]);
  return first;
}

class Window final : public Output {
 public:
  Window(ANativeWindow* window, Shown shown) : number_(monarch_x11::screen().nativeNumber()), control_(std::make_shared<Control>(window, std::move(shown))) {}
  bool works() const { return control_->is; }

  void size(int& width, int& height) override { monarch_x11::screen().nativeSize(width, height); }
  bool gone() override { return monarch_x11::screen().nativeNumber() != number_; }

  bool allocate(VkFormat format, uint32_t width, uint32_t height, ScreenBuffer& out) override {
    AHardwareBuffer_Desc want{};
    want.width = width;
    want.height = height;
    want.layers = 1;
    want.format = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    // The processor hardly touches it. But with these two the pixels lie line after line, and not in an order that only the manufacturer knows.
    want.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    AHardwareBuffer* buffer = nullptr;
    if (int e = AHardwareBuffer_allocate(&want, &buffer)) return fprintf(stderr, "monarch: no memory of the screen (%d)\n", e), false;
    AHardwareBuffer_Desc has;
    AHardwareBuffer_describe(buffer, &has);
    out.native = buffer;
    out.pitch = has.stride * 4;
    out.memory = memoryOf(buffer);
    const off_t size = out.memory < 0 ? -1 : lseek(out.memory, 0, SEEK_END);
    out.size = size > 0 ? uint64_t(size) : 0;
    if (!out.size) fprintf(stderr, "monarch: the memory of the screen has no size\n");
    return out.size != 0;
  }
  void free(void* native) override { AHardwareBuffer_release(static_cast<AHardwareBuffer*>(native)); }

  int black(void* native, uint32_t width, uint32_t height) override {
    auto* buffer = static_cast<AHardwareBuffer*>(native);
    AHardwareBuffer_Desc has;
    AHardwareBuffer_describe(buffer, &has);
    void* at;
    if (has.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM || AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &at)) return -1;
    int count = 0;
    for (uint32_t i = 0; i < 1000; i++) {  // 40 by 25
      const uint32_t p = static_cast<const uint32_t*>(at)[(height * (2 * (i / 40) + 1) / 50) * has.stride + width * (2 * (i % 40) + 1) / 80];
      count += (p & 0xff) < 8 && (p >> 8 & 0xff) < 8 && (p >> 16 & 0xff) < 8;
    }
    AHardwareBuffer_unlock(buffer, nullptr);
    return count / 10;
  }

  void show(void* native, uint32_t width, uint32_t height, int drawn, uint64_t number) override {
    int wide = 0, high = 0;
    size(wide, high);
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    ASurfaceControl* c = control_->is;
    ASurfaceTransaction_setBuffer(t, c, static_cast<AHardwareBuffer*>(native), drawn);
    ASurfaceTransaction_setGeometry(t, c, {0, 0, int32_t(width), int32_t(height)}, {0, 0, wide, high}, ANATIVEWINDOW_TRANSFORM_IDENTITY);
    ASurfaceTransaction_setBufferTransparency(t, c, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ASurfaceTransaction_setVisibility(t, c, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_setZOrder(t, c, 1);
    ASurfaceTransaction_setOnComplete(t, new Waiting{control_, number}, [](void* data, ASurfaceTransactionStats* stats) {
      std::unique_ptr<Waiting> w(static_cast<Waiting*>(data));
      if (!g_works.exchange(true)) g_onFirst();
      w->control->shown(w->number, ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, w->control->is));
    });
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }

 private:
  // The threads of Android use it after the window has gone.
  struct Control {
    Control(ANativeWindow* window, Shown s) : is(ASurfaceControl_createFromWindow(window, "Monarch")), shown(std::move(s)) {}
    ~Control() { if (is) ASurfaceControl_release(is); }
    ASurfaceControl* const is;
    const Shown shown;
  };
  struct Waiting {
    std::shared_ptr<Control> control;
    uint64_t number;
  };
  const uint32_t number_;
  const std::shared_ptr<Control> control_;

 public:
  ~Window() override {
    if (!control_->is) return;
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    ASurfaceTransaction_reparent(t, control_->is, nullptr);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
};

std::unique_ptr<Output> makeWindow(void* window, Shown shown) {
  auto w = std::make_unique<Window>(static_cast<ANativeWindow*>(window), std::move(shown));
  if (!w->works()) return fprintf(stderr, "monarch: Android does not give a place on the screen\n"), nullptr;
  return w;
}

// Drivers for Android are modules: hardware/hardware.h and hwvulkan.h of the system. The NDK does not have these.
struct Module;
struct OpenDevice {
  uint32_t tag, version;
  Module* module;
  uint64_t reserved[12];
  int (*close)(OpenDevice*);
  void *listExtensions, *createInstance;
  PFN_vkGetInstanceProcAddr find;
};
struct Module {
  uint32_t tag;
  uint16_t version, system;
  const char *id, *name, *author;
  struct { int (*open)(const Module*, const char* id, OpenDevice**); }* methods;
};

}  // namespace

PFN_vkGetInstanceProcAddr openOwnDriver(const char* path, std::function<void()> shown) {
  auto fail = [](const char* why) { return fprintf(stderr, "monarch: the own video driver does not start: %s\n", why ? why : "?"), nullptr; };
  void* library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!library) return fail(dlerror());
  auto* module = static_cast<Module*>(dlsym(library, "HMI"));
  OpenDevice* device = nullptr;
  if (!module || module->methods->open(module, "vk0", &device) || !device) return fail("it is no driver");
  // Whether it knows this phone.
  const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, nullptr, 0, nullptr, 0, VK_API_VERSION_1_1};
  const VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
  VkInstance instance;
  if (reinterpret_cast<PFN_vkCreateInstance>(device->find(nullptr, "vkCreateInstance"))(&info, nullptr, &instance)) return fail("no instance");
  uint32_t count = 0;
  const VkResult r = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(device->find(instance, "vkEnumeratePhysicalDevices"))(instance, &count, nullptr);
  reinterpret_cast<PFN_vkDestroyInstance>(device->find(instance, "vkDestroyInstance"))(instance, nullptr);
  if (r < 0 || !count) return fail("it does not know the graphics processor of this phone");
  g_onFirst = std::move(shown);
  return withWindows(device->find, makeWindow);
}

}  // namespace monarch_vulkan
#endif
