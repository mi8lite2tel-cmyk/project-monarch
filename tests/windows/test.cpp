// Pictures of a driver that knows no windows get to a screen (bridge/vulkan/own_driver.cpp). The screen here is
// a thread that shows a picture every 5 ms and checks its colour. Usage: test <driver> [<no pixels>]
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "../../bridge/vulkan/own_driver.h"

using namespace monarch_vulkan;

namespace {

constexpr uint32_t kWidth = 128, kHeight = 60, kPitch = 512;
bool g_pixels = true;
int g_failed = 0;
void expect(bool good, const char* what) { if (!good) printf("failed: %s\n", what), g_failed = 1; }

class Screen final : public Output {
 public:
  explicit Screen(Shown shown) : shown_(std::move(shown)), thread_([this] { work(); }) {}
  ~Screen() override {
    {
      std::lock_guard lock(busy_);
      ended_ = true;
    }
    changed_.notify_all();
    thread_.join();
    expect(buffers_.empty(), "all memory is free at the end");
  }
  void size(int& width, int& height) override { width = 1600, height = 720; }
  bool gone() override { return isGone; }
  bool allocate(VkFormat, uint32_t width, uint32_t height, ScreenBuffer& b) override {
    expect(width == kWidth && height == kHeight, "the size of a picture");
    b.memory = memfd_create("picture", MFD_CLOEXEC);
    b.size = 65536;
    b.pitch = kPitch;
    if (ftruncate(b.memory, off_t(b.size))) return false;
    b.native = mmap(nullptr, b.size, PROT_READ, MAP_SHARED, b.memory, 0);
    std::lock_guard lock(busy_);
    buffers_.insert(b.native);
    return true;
  }
  void free(void* native) override {
    std::lock_guard lock(busy_);
    expect(buffers_.erase(native), "memory is freed once");
  }
  void show(void* native, uint32_t, uint32_t, int drawn, uint64_t number) override {
    if (drawn >= 0) files++, close(drawn);
    std::lock_guard lock(busy_);
    // As Android does: a picture that comes before the last one was seen takes its place.
    if (waiting_.number) left++;
    waiting_ = {native, number};
    changed_.notify_all();
  }
  std::atomic<bool> isGone = false;
  std::atomic<int> left = 0, seen = 0, files = 0;
  std::atomic<uint32_t> colour = 0;

 private:
  void work() {
    std::unique_lock lock(busy_);
    for (;;) {
      changed_.wait(lock, [&] { return ended_ || waiting_.number; });
      if (ended_) return;
      lock.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      lock.lock();
      const auto now = std::exchange(waiting_, {});
      const auto* p = static_cast<const uint8_t*>(now.native);
      const uint32_t first = *reinterpret_cast<const uint32_t*>(p), last = *reinterpret_cast<const uint32_t*>(p + (kHeight - 1) * kPitch + (kWidth - 1) * 4);
      expect(!g_pixels || first == last, "the whole picture has one colour");
      colour = first;
      seen++;
      lock.unlock();
      shown_(now.number, -1);
      lock.lock();
    }
  }
  struct Waiting { void* native = nullptr; uint64_t number = 0; };
  Shown shown_;
  std::mutex busy_;
  std::condition_variable changed_;
  bool ended_ = false;
  Waiting waiting_;
  std::set<void*> buffers_;
  std::thread thread_;
};
Screen* g_screen;

#define CHECK(call) do { if (VkResult r = call) { printf("%s: %d\n", #call, int(r)); _exit(1); } } while (0)

// Which driver runs, start after start.
void choices() {
  const char* file = "video-driver";
  unlink(file);
  auto start = [&](const char* version, bool picture) {
    Choice c(file, version);
    if (picture) c.shown();
    return c.own();
  };
  expect(start("1 (a)", false), "the own driver first");
  expect(!start("1 (a)", false), "it showed nothing: the other one");
  expect(start("1 (a)", true), "neither did that: the own one again");
  expect(start("1 (a)", false), "it stays if it has worked once");
  expect(start("2 (b)", false) && !start("2 (b)", true) && !start("2 (b)", false), "the other one stays too");
  expect(start("3 (c)", true), "a new version is a new chance");
  {
    Choice c(file, "4 (d)");
    c.notOwn();
    expect(!c.own(), "the own one does not start");
    c.shown();
  }
  expect(!start("4 (d)", false), "so the other one stays");
  expect(!otherDriverMayHelp(file, 139), "the other one was it already");
  {
    Choice c(file, "5 (e)");
    c.shown();
    expect(!otherDriverMayHelp(file, 139), "pictures came: the driver is not to blame");
    c.lost();
    c.shown();
  }
  expect(otherDriverMayHelp(file, 139) && !otherDriverMayHelp(file, 139), "the graphics processor was lost: once more, but only once");
  expect(!start("5 (e)", true) && !start("5 (e)", false), "with the other one, from now on");
  expect(start("6 (f)", false) && !otherDriverMayHelp(file, 0) && otherDriverMayHelp(file, 139), "it broke off without a picture");
  expect(!start("6 (f)", false), "then the other one as well");
}

}  // namespace

int main(int argc, char** argv) {
  choices();
  void* library = dlopen(argv[1], RTLD_NOW);
  g_pixels = argc < 3;
  auto driver = library ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vk_icdGetInstanceProcAddr")) : nullptr;
  if (!driver) return printf("no driver: %s\n", dlerror()), 1;
  auto find = withWindows(driver, [](void*, Shown shown) -> std::unique_ptr<Output> { auto s = std::make_unique<Screen>(std::move(shown)); g_screen = s.get(); return s; });
  VkInstance instance = VK_NULL_HANDLE;
#define VK(name) reinterpret_cast<PFN_##name>(find(instance, #name))
  uint32_t n = 0;
  CHECK(VK(vkEnumerateInstanceExtensionProperties)(nullptr, &n, nullptr));
  std::vector<VkExtensionProperties> extensions(n);
  CHECK(VK(vkEnumerateInstanceExtensionProperties)(nullptr, &n, extensions.data()));
  int surfaces = 0;
  for (auto& e : extensions) surfaces += strstr(e.extensionName, "surface") != nullptr;
  expect(surfaces == 2, "the extensions for windows");
  const char* windows[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
  const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, nullptr, 0, nullptr, 0, VK_API_VERSION_1_1};
  const VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 2, windows};
  CHECK(VK(vkCreateInstance)(&instanceInfo, nullptr, &instance));
  VkPhysicalDevice gpu;
  n = 1;
  VK(vkEnumeratePhysicalDevices)(instance, &n, &gpu);
  const float priority = 1;
  const VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
  const char* swapchains[] = {"VK_KHR_swapchain"};
  const VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &queueInfo, 0, nullptr, 1, swapchains, nullptr};
  VkDevice device;
  CHECK(VK(vkCreateDevice)(gpu, &deviceInfo, nullptr, &device));
  VkQueue queue;
  VK(vkGetDeviceQueue)(device, 0, 0, &queue);
  const struct { VkStructureType type; const void* next; VkFlags flags; void* window; } surfaceInfo{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, nullptr, 0, nullptr};
  VkSurfaceKHR surface;
  CHECK(reinterpret_cast<VkResult (*)(VkInstance, const void*, const void*, VkSurfaceKHR*)>(find(instance, "vkCreateAndroidSurfaceKHR"))(instance, &surfaceInfo, nullptr, &surface));

  const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
  VkCommandPool pool;
  CHECK(VK(vkCreateCommandPool)(device, &poolInfo, nullptr, &pool));
  const VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  VkCommandBuffer c;
  CHECK(VK(vkAllocateCommandBuffers)(device, &commandInfo, &c));
  const VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
  const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
  VkSemaphore ready, drawn;
  VkFence done, acquired;
  CHECK(VK(vkCreateSemaphore)(device, &semaphoreInfo, nullptr, &ready));
  CHECK(VK(vkCreateSemaphore)(device, &semaphoreInfo, nullptr, &drawn));
  CHECK(VK(vkCreateFence)(device, &fenceInfo, nullptr, &done));
  CHECK(VK(vkCreateFence)(device, &fenceInfo, nullptr, &acquired));

  for (VkPresentModeKHR mode : {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) {
    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = surface;
    info.minImageCount = 3;
    info.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    info.imageExtent = {kWidth, kHeight};
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    info.presentMode = mode;
    VkSwapchainKHR swapchain;
    CHECK(VK(vkCreateSwapchainKHR)(device, &info, nullptr, &swapchain));
    n = 8;
    VkImage images[8];
    CHECK(VK(vkGetSwapchainImagesKHR)(device, swapchain, &n, images));
    expect(n == 3, "three pictures");
    const int before = g_screen->seen, leftBefore = g_screen->left;
    constexpr int kPictures = 40;
    for (int i = 0; i < kPictures; i++) {
      uint32_t index = 99;
      CHECK(VK(vkAcquireNextImageKHR)(device, swapchain, UINT64_MAX, ready, i % 2 ? acquired : VK_NULL_HANDLE, &index));
      if (i % 2) {
        CHECK(VK(vkWaitForFences)(device, 1, &acquired, VK_TRUE, 5'000'000'000));
        CHECK(VK(vkResetFences)(device, 1, &acquired));
      }
      const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
      CHECK(VK(vkBeginCommandBuffer)(c, &begin));
      const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, images[index], all};
      VK(vkCmdPipelineBarrier)(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
      const VkClearColorValue colour{{float(i) / 255, 0, 1, 1}};
      VK(vkCmdClearColorImage)(c, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &all);
      barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0, 0, images[index], all};
      VK(vkCmdPipelineBarrier)(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
      CHECK(VK(vkEndCommandBuffer)(c));
      const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
      const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &ready, &stage, 1, &c, 1, &drawn};
      CHECK(VK(vkQueueSubmit)(queue, 1, &submit, done));
      const VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &drawn, 1, &swapchain, &index, nullptr};
      CHECK(VK(vkQueuePresentKHR)(queue, &present));
      CHECK(VK(vkWaitForFences)(device, 1, &done, VK_TRUE, 5'000'000'000));
      CHECK(VK(vkResetFences)(device, 1, &done));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int seen = g_screen->seen - before, left = g_screen->left - leftBefore;
    expect(seen + left == kPictures, "every picture gets to the screen or is replaced by a newer one");
    if (mode == VK_PRESENT_MODE_FIFO_KHR) expect(left == 0, "with FIFO none is left out");
    expect(!g_pixels || g_screen->colour == (0xffff0000u | uint32_t(kPictures - 1)), "the last picture stays");
    printf("%s: %d pictures seen, %d replaced\n", mode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "mailbox", seen, left);
    // Two are free at most while one is on the screen: the program has to hear that and must not hang.
    uint32_t index;
    CHECK(VK(vkAcquireNextImageKHR)(device, swapchain, 0, VK_NULL_HANDLE, acquired, &index));
    CHECK(VK(vkWaitForFences)(device, 1, &acquired, VK_TRUE, 5'000'000'000));
    CHECK(VK(vkResetFences)(device, 1, &acquired));
    CHECK(VK(vkAcquireNextImageKHR)(device, swapchain, 0, ready, VK_NULL_HANDLE, &index));
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo use{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &ready, &stage, 0, nullptr, 0, nullptr};
    CHECK(VK(vkQueueSubmit)(queue, 1, &use, VK_NULL_HANDLE));
    expect(VK(vkAcquireNextImageKHR)(device, swapchain, 0, ready, VK_NULL_HANDLE, &index) == VK_NOT_READY, "no picture is free");
    expect(VK(vkAcquireNextImageKHR)(device, swapchain, 20'000'000, ready, VK_NULL_HANDLE, &index) == VK_TIMEOUT, "it waits as long as asked");
    if (mode == VK_PRESENT_MODE_MAILBOX_KHR) {
      std::thread away([] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); g_screen->isGone = true; });
      expect(VK(vkAcquireNextImageKHR)(device, swapchain, UINT64_MAX, ready, VK_NULL_HANDLE, &index) == VK_ERROR_SURFACE_LOST_KHR, "it does not wait for a window that is gone");
      away.join();
    }
    CHECK(VK(vkDeviceWaitIdle)(device));
    VK(vkDestroySwapchainKHR)(device, swapchain, nullptr);
  }
  const int files = g_screen->files;
  VK(vkDestroySurfaceKHR)(instance, surface, nullptr);
  VK(vkDestroyDevice)(device, nullptr);
  if (!g_failed) printf("windows: pictures of a driver without windows get to the screen%s\n", files ? ", each with its sync file" : "");
  fflush(stdout);
  _exit(g_failed);
}
