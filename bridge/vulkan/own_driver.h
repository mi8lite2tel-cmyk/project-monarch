// A video driver that the app brings along: Mesa's Turnip for the Adreno, instead of the one of the phone.
// Then the same driver runs on every phone, it knows what games for PCs want, and their shaders can be
// tried on a PC. It draws, but it knows no windows. On a phone the loader of Android adds these to the
// driver of the manufacturer; for this one own_driver.cpp does it, with public functions of Android only.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace monarch_vulkan {

// Memory for one picture that the screen can show as it is.
struct ScreenBuffer {
  void* native = nullptr;
  int memory = -1;      // a dma-buf that the receiver closes
  uint64_t size = 0;    // of the memory
  uint32_t pitch = 0;   // bytes from line to line
};

// A place on the screen. In one thread at a time.
class Output {
 public:
  virtual ~Output() = default;
  virtual void size(int& width, int& height) = 0;
  virtual bool gone() = 0;  // the window: nothing will be shown any more
  virtual bool allocate(VkFormat, uint32_t width, uint32_t height, ScreenBuffer&) = 0;
  virtual void free(void* native) = 0;
  // Shows the picture once `drawn`, a sync file, has happened; -1: it has. Numbers grow by one.
  virtual void show(void* native, uint32_t width, uint32_t height, int drawn, uint64_t number) = 0;
  // How many of 100 points of a picture that is finished are black, or -1. For the log: whether there is a scene.
  virtual int black(void* /*native*/, uint32_t /*width*/, uint32_t /*height*/) { return -1; }
};
// The picture of this number is on the screen. All before it are free once the sync file has happened. The receiver closes it.
using Shown = std::function<void(uint64_t number, int free)>;
using MakeOutput = std::unique_ptr<Output> (*)(void* window, Shown);

// The functions of `driver` and those for windows. Surfaces are made by vkCreateAndroidSurfaceKHR.
PFN_vkGetInstanceProcAddr withWindows(PFN_vkGetInstanceProcAddr driver, MakeOutput);

// Which driver, and how. If the game breaks off with one way, the next start takes the next one, and the app starts
// it at once (anotherWayMayHelp). A way with which the game has ended well stays until there is a new version
// of the app. A file remembers all that. Whether a picture is right nobody can tell: a black one counts too.
struct Way {
  bool own;           // the driver that the app brings along
  const char* debug;  // for TU_DEBUG of Turnip, or null
  bool layers;        // whether geometry shaders that the driver refuses are written anew
  const char* name;
};
constexpr Way kWays[] = {
    {true, "sysmem", true, "without tiles"},
    {true, "sysmem,nolrz,noubwc,flushall,syncdraw", true, "without tiles, step by step"},
    {false, nullptr, true, "with layers"},
    {false, nullptr, false, "without layers"},
};
constexpr int kFirstOther = 2, kWayCount = 4;

class Choice {
 public:
  Choice(std::string file, std::string version);
  int number() const { return way_; }
  const Way& way() const { return kWays[way_]; }
  void shown();   // a picture is on the screen
  void notOwn();  // the driver of the app did not even start
  void lost();    // the graphics processor stopped, pictures or not

 private:
  void write(const char* result) const;
  const std::string file_, version_;
  int way_ = 0;
  std::atomic<bool> shown_ = false;
};

// After the end of a program: whether it is worth to start it again, because it broke off and there is a way that has not been tried.
bool anotherWayMayHelp(const std::string& file, bool broke);

#ifdef __ANDROID__
// Null if there is no such driver or it finds no Adreno that it knows. Calls `shown` for its first picture on the screen.
PFN_vkGetInstanceProcAddr openOwnDriver(const char* path, std::function<void()> shown);
#endif

}  // namespace monarch_vulkan
