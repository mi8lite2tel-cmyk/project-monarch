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
};
// The picture of this number is on the screen. All before it are free once the sync file has happened. The receiver closes it.
using Shown = std::function<void(uint64_t number, int free)>;
using MakeOutput = std::unique_ptr<Output> (*)(void* window, Shown);

// The functions of `driver` and those for windows. Surfaces are made by vkCreateAndroidSurfaceKHR.
PFN_vkGetInstanceProcAddr withWindows(PFN_vkGetInstanceProcAddr driver, MakeOutput);

// Which driver is used. A driver that never got a picture on the screen in one run, for whatever reason, is not
// used in the next one; then it is the turn of the other. One that did stays, until `version` changes.
class Choice {
 public:
  Choice(std::string file, std::string version);
  bool own() const { return own_; }
  void shown();  // a picture is on the screen
  void notOwn();  // it did not even start
  void lost();    // the graphics processor stopped with it: pictures or not, the next time it is not used

 private:
  void write(const char* driver, const char* result) const;
  const std::string file_, version_;
  bool own_ = true;
  std::atomic<bool> shown_ = false;
};

// After the end of a program: whether the own driver was to blame and it is worth to start the program again, then
// with the other driver. True only once.
bool otherDriverMayHelp(const std::string& file, int code);

#ifdef __ANDROID__
// Null if there is no such driver or it finds no Adreno that it knows. Calls `shown` for its first picture on the screen.
PFN_vkGetInstanceProcAddr openOwnDriver(const char* path, std::function<void()> shown);
#endif

}  // namespace monarch_vulkan
