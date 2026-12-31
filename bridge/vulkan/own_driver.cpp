#include "own_driver.h"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace monarch_vulkan {
namespace {

PFN_vkGetInstanceProcAddr g_driver;
MakeOutput g_makeOutput;
VkInstance g_instance;  // the last one; the functions of the driver work for all

template <class F> F next(const char* name) { return reinterpret_cast<F>(g_driver(g_instance, name)); }
#define NEXT(name) next<PFN_##name>(#name)

struct Device {
  VkPhysicalDevice physical;
  VkQueue queue = VK_NULL_HANDLE;  // for what the driver has no better way
  bool layouts = false;            // the driver takes pictures with a given distance of the lines
  bool syncFiles = false;          // it exchanges sync files with others
};
std::mutex g_busy;
std::unordered_map<VkDevice, Device> g_devices;

Device deviceOf(VkDevice d) {
  std::lock_guard lock(g_busy);
  return g_devices[d];
}

struct Picture {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkSemaphore drawn = VK_NULL_HANDLE;
  ScreenBuffer buffer;
  enum { Free, Taken, OnScreen } state = Free;
  uint64_t number = 0;  // when it was shown last
  int free = -1;        // the screen reads it until this sync file has happened
};

struct Swapchain;

// What the program and the threads of the screen share about one window.
struct Window {
  std::mutex busy;
  std::condition_variable changed;
  uint64_t given = 0, shown = 0;  // numbers of pictures
  std::vector<Swapchain*> swapchains;
  std::chrono::steady_clock::time_point nextLook = std::chrono::steady_clock::now() + std::chrono::seconds(20);
};
struct Surface {
  std::shared_ptr<Window> window = std::make_shared<Window>();
  std::unique_ptr<Output> output;
};
struct Swapchain {
  VkDevice device;
  Device info;
  Surface* surface;
  std::shared_ptr<Window> window;
  bool everyPicture;  // FIFO: none is left out
  uint32_t width, height;
  std::vector<Picture> pictures;
};

void closeFile(int& fd) { if (fd >= 0) close(std::exchange(fd, -1)); }

void onShown(Window& w, uint64_t number, int free) {
  std::lock_guard lock(w.busy);
  w.shown = std::max(w.shown, number);
  for (Swapchain* s : w.swapchains)
    for (Picture& p : s->pictures)
      if (p.state == Picture::OnScreen && p.number < number) {
        closeFile(p.free);
        p.free = free >= 0 ? dup(free) : -1;
        p.state = Picture::Free;
      }
  closeFile(free);
  w.changed.notify_all();
}

template <class T> const T* find(const void* chain, VkStructureType type) {
  for (auto* s = static_cast<const VkBaseInStructure*>(chain); s; s = s->pNext) if (s->sType == type) return reinterpret_cast<const T*>(s);
  return nullptr;
}

// ---- instances and devices: the driver must not hear of extensions that it does not know

constexpr const char* kSurfaceExtensions[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
constexpr char kSwapchain[] = "VK_KHR_swapchain";

VkResult list(std::vector<VkExtensionProperties> all, uint32_t* count, VkExtensionProperties* out) {
  if (!out) return *count = uint32_t(all.size()), VK_SUCCESS;
  *count = std::min(*count, uint32_t(all.size()));
  std::copy_n(all.begin(), *count, out);
  return *count < all.size() ? VK_INCOMPLETE : VK_SUCCESS;
}
template <class Ask> VkResult collect(Ask ask, std::vector<VkExtensionProperties>& all) {
  uint32_t n = 0;
  if (VkResult r = ask(&n, nullptr); r < 0) return r;
  all.resize(n);
  const VkResult r = ask(&n, all.data());
  all.resize(n);
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL enumerateInstanceExtensions(const char* layer, uint32_t* count, VkExtensionProperties* out) {
  if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
  auto ask = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(g_driver(nullptr, "vkEnumerateInstanceExtensionProperties"));
  std::vector<VkExtensionProperties> all;
  if (VkResult r = collect([&](uint32_t* n, VkExtensionProperties* to) { return ask(nullptr, n, to); }, all)) return r;
  std::erase_if(all, [](auto& e) { return strstr(e.extensionName, "surface") || !strcmp(e.extensionName, "VK_KHR_display"); });
  for (const char* name : kSurfaceExtensions) {
    VkExtensionProperties& e = all.emplace_back();
    strcpy(e.extensionName, name);
    e.specVersion = name == kSurfaceExtensions[0] ? 25 : 6;
  }
  return list(std::move(all), count, out);
}

std::vector<const char*> without(const char* const* names, uint32_t count, std::initializer_list<const char*> unknown) {
  std::vector<const char*> r;
  for (uint32_t i = 0; i < count; i++) if (std::none_of(unknown.begin(), unknown.end(), [&](auto* u) { return !strcmp(u, names[i]); })) r.push_back(names[i]);
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL createInstance(const VkInstanceCreateInfo* given, const VkAllocationCallbacks* a, VkInstance* out) {
  VkInstanceCreateInfo info = *given;
  const auto names = without(info.ppEnabledExtensionNames, info.enabledExtensionCount, {kSurfaceExtensions[0], kSurfaceExtensions[1]});
  info.enabledExtensionCount = uint32_t(names.size());
  info.ppEnabledExtensionNames = names.data();
  const VkResult r = reinterpret_cast<PFN_vkCreateInstance>(g_driver(nullptr, "vkCreateInstance"))(&info, a, out);
  if (!r) g_instance = *out;
  return r;
}

VKAPI_ATTR VkResult VKAPI_CALL enumerateDeviceExtensions(VkPhysicalDevice d, const char* layer, uint32_t* count, VkExtensionProperties* out) {
  if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
  std::vector<VkExtensionProperties> all;
  if (VkResult r = collect([&](uint32_t* n, VkExtensionProperties* to) { return NEXT(vkEnumerateDeviceExtensionProperties)(d, nullptr, n, to); }, all)) return r;
  std::erase_if(all, [](auto& e) { return strstr(e.extensionName, "swapchain") || strstr(e.extensionName, "_present") || strstr(e.extensionName, "ANDROID"); });
  VkExtensionProperties& e = all.emplace_back();
  strcpy(e.extensionName, kSwapchain);
  e.specVersion = 70;
  return list(std::move(all), count, out);
}

VKAPI_ATTR VkResult VKAPI_CALL createDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* given, const VkAllocationCallbacks* a, VkDevice* out) {
  VkDeviceCreateInfo info = *given;
  auto names = without(info.ppEnabledExtensionNames, info.enabledExtensionCount, {kSwapchain});
  std::vector<VkExtensionProperties> all;
  if (VkResult r = collect([&](uint32_t* n, VkExtensionProperties* to) { return NEXT(vkEnumerateDeviceExtensionProperties)(physical, nullptr, n, to); }, all)) return r;
  auto want = [&](const char* name) {
    if (std::none_of(all.begin(), all.end(), [&](auto& e) { return !strcmp(e.extensionName, name); })) return false;
    if (std::none_of(names.begin(), names.end(), [&](auto* n) { return !strcmp(n, name); })) names.push_back(name);
    return true;
  };
  Device d{physical};
  if (!want("VK_KHR_external_memory_fd")) return VK_ERROR_EXTENSION_NOT_PRESENT;
  want("VK_EXT_external_memory_dma_buf");
  want("VK_KHR_image_format_list");
  d.layouts = want("VK_EXT_image_drm_format_modifier");
  d.syncFiles = want("VK_KHR_external_semaphore_fd") && want("VK_KHR_external_fence_fd");
  info.enabledExtensionCount = uint32_t(names.size());
  info.ppEnabledExtensionNames = names.data();
  const VkResult r = NEXT(vkCreateDevice)(physical, &info, a, out);
  if (r) return r;
  if (info.queueCreateInfoCount) NEXT(vkGetDeviceQueue)(*out, info.pQueueCreateInfos[0].queueFamilyIndex, 0, &d.queue);
  std::lock_guard lock(g_busy);
  g_devices[*out] = d;
  return r;
}

VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice d, const VkAllocationCallbacks* a) {
  if (d) {
    std::lock_guard lock(g_busy);
    g_devices.erase(d);
  }
  NEXT(vkDestroyDevice)(d, a);
}

// ---- surfaces

struct AndroidSurfaceInfo { VkStructureType type; const void* next; VkFlags flags; void* window; };  // VkAndroidSurfaceCreateInfoKHR

VKAPI_ATTR VkResult VKAPI_CALL createSurface(VkInstance, const AndroidSurfaceInfo* info, const VkAllocationCallbacks*, VkSurfaceKHR* out) {
  auto s = std::make_unique<Surface>();
  s->output = g_makeOutput(info->window, [w = s->window](uint64_t number, int free) { onShown(*w, number, free); });
  if (!s->output) return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
  *out = reinterpret_cast<VkSurfaceKHR>(s.release());
  return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroySurface(VkInstance, VkSurfaceKHR s, const VkAllocationCallbacks*) { delete reinterpret_cast<Surface*>(s); }

VKAPI_ATTR VkResult VKAPI_CALL surfaceSupport(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* out) { return *out = VK_TRUE, VK_SUCCESS; }

VKAPI_ATTR VkResult VKAPI_CALL surfaceCapabilities(VkPhysicalDevice, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR* c) {
  int width = 0, height = 0;
  reinterpret_cast<Surface*>(s)->output->size(width, height);
  *c = {};
  c->minImageCount = 3;  // one on the screen, one that waits for it, one to draw
  c->maxImageCount = 8;
  c->currentExtent = {uint32_t(width), uint32_t(height)};
  c->minImageExtent = {1, 1};
  c->maxImageExtent = {8192, 8192};
  c->maxImageArrayLayers = 1;
  c->supportedTransforms = c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
  c->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
  return VK_SUCCESS;
}

constexpr VkFormat kFormats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A2B10G10R10_UNORM_PACK32};
constexpr VkPresentModeKHR kModes[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR};

template <class T, class Put> VkResult some(size_t all, uint32_t* count, T* out, Put put) {
  if (!out) return *count = uint32_t(all), VK_SUCCESS;
  *count = std::min(*count, uint32_t(all));
  for (uint32_t i = 0; i < *count; i++) put(out[i], i);
  return *count < all ? VK_INCOMPLETE : VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL surfaceFormats(VkPhysicalDevice, VkSurfaceKHR, uint32_t* count, VkSurfaceFormatKHR* out) {
  return some(std::size(kFormats), count, out, [](auto& f, uint32_t i) { f = {kFormats[i], VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}; });
}
VKAPI_ATTR VkResult VKAPI_CALL surfaceModes(VkPhysicalDevice, VkSurfaceKHR, uint32_t* count, VkPresentModeKHR* out) {
  return some(std::size(kModes), count, out, [](auto& m, uint32_t i) { m = kModes[i]; });
}
VKAPI_ATTR VkResult VKAPI_CALL presentRectangles(VkPhysicalDevice d, VkSurfaceKHR s, uint32_t* count, VkRect2D* out) {
  VkSurfaceCapabilitiesKHR c;
  surfaceCapabilities(d, s, &c);
  return some(1, count, out, [&](auto& r, uint32_t) { r = {{0, 0}, c.currentExtent}; });
}
VKAPI_ATTR VkResult VKAPI_CALL groupCapabilities(VkDevice, VkDeviceGroupPresentCapabilitiesKHR* c) {
  std::fill(std::begin(c->presentMask), std::end(c->presentMask), 0u);
  c->presentMask[0] = 1;
  c->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
  return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL groupModes(VkDevice, VkSurfaceKHR, VkDeviceGroupPresentModeFlagsKHR* m) { return *m = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR, VK_SUCCESS; }

// ---- swapchains

// An image in the memory of the screen.
VkResult makePicture(Swapchain& s, const VkSwapchainCreateInfoKHR& info, Picture& p) {
  if (!s.surface->output->allocate(info.imageFormat, s.width, s.height, p.buffer)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
  const VkSubresourceLayout lines{0, 0, p.buffer.pitch, 0, 0};
  const VkImageDrmFormatModifierExplicitCreateInfoEXT layout{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, nullptr, 0 /* line after line */, 1, &lines};
  const VkExternalMemoryHandleTypeFlagBits kind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, s.info.layouts ? &layout : nullptr, VkExternalMemoryHandleTypeFlags(kind)};
  VkImageFormatListCreateInfo formats;
  VkImageCreateInfo image{};
  image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image.pNext = &external;
  if (auto* given = find<VkImageFormatListCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)) {
    formats = *given;
    formats.pNext = &external;
    image.pNext = &formats;
  }
  if (info.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
  image.imageType = VK_IMAGE_TYPE_2D;
  image.format = info.imageFormat;
  image.extent = {s.width, s.height, 1};
  image.mipLevels = image.arrayLayers = 1;
  image.samples = VK_SAMPLE_COUNT_1_BIT;
  image.tiling = s.info.layouts ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR;
  image.usage = info.imageUsage;
  image.sharingMode = info.imageSharingMode;
  image.queueFamilyIndexCount = info.queueFamilyIndexCount;
  image.pQueueFamilyIndices = info.pQueueFamilyIndices;
  if (VkResult r = NEXT(vkCreateImage)(s.device, &image, nullptr, &p.image)) return r;
  if (!s.info.layouts) {
    const VkImageSubresource part{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout has;
    NEXT(vkGetImageSubresourceLayout)(s.device, p.image, &part, &has);
    if (has.rowPitch != p.buffer.pitch) return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkMemoryRequirements need;
  NEXT(vkGetImageMemoryRequirements)(s.device, p.image, &need);
  VkMemoryFdPropertiesKHR has{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
  if (NEXT(vkGetMemoryFdPropertiesKHR)(s.device, kind, p.buffer.memory, &has) || !(has.memoryTypeBits & need.memoryTypeBits)) has.memoryTypeBits = need.memoryTypeBits;
  if (need.size > p.buffer.size) return VK_ERROR_INITIALIZATION_FAILED;
  const VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, p.image, VK_NULL_HANDLE};
  const VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &dedicated, kind, p.buffer.memory};
  const VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, p.buffer.size, uint32_t(__builtin_ctz(has.memoryTypeBits & need.memoryTypeBits))};
  if (VkResult r = NEXT(vkAllocateMemory)(s.device, &memory, nullptr, &p.memory)) return r;
  p.buffer.memory = -1;  // now it belongs to the driver
  if (VkResult r = NEXT(vkBindImageMemory)(s.device, p.image, p.memory, 0)) return r;
  const VkExportSemaphoreCreateInfo exported{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
  const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, s.info.syncFiles ? &exported : nullptr, 0};
  return NEXT(vkCreateSemaphore)(s.device, &semaphore, nullptr, &p.drawn);
}

VKAPI_ATTR void VKAPI_CALL destroySwapchain(VkDevice d, VkSwapchainKHR handle, const VkAllocationCallbacks*) {
  std::unique_ptr<Swapchain> s(reinterpret_cast<Swapchain*>(handle));
  if (!s) return;
  {
    std::lock_guard lock(s->window->busy);
    std::erase(s->window->swapchains, s.get());
  }
  for (Picture& p : s->pictures) {
    NEXT(vkDestroySemaphore)(d, p.drawn, nullptr);
    NEXT(vkDestroyImage)(d, p.image, nullptr);
    NEXT(vkFreeMemory)(d, p.memory, nullptr);
    closeFile(p.buffer.memory);
    closeFile(p.free);
    if (p.buffer.native) s->surface->output->free(p.buffer.native);  // the screen holds it as long as it shows it
  }
}

VKAPI_ATTR VkResult VKAPI_CALL createSwapchain(VkDevice d, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks*, VkSwapchainKHR* out) {
  auto* surface = reinterpret_cast<Surface*>(info->surface);
  if (surface->output->gone()) return VK_ERROR_SURFACE_LOST_KHR;
  auto s = std::make_unique<Swapchain>(Swapchain{d, deviceOf(d), surface, surface->window, info->presentMode != VK_PRESENT_MODE_MAILBOX_KHR && info->presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR, info->imageExtent.width, info->imageExtent.height, {}});
  s->pictures.resize(std::clamp(info->minImageCount, 3u, 8u));
  VkResult r = VK_SUCCESS;
  for (Picture& p : s->pictures) if (!r) r = makePicture(*s, *info, p);
  if (r) {
    fprintf(stderr, "monarch: no pictures of %ux%u for the screen: %d\n", s->width, s->height, int(r));
    return destroySwapchain(d, reinterpret_cast<VkSwapchainKHR>(s.release()), nullptr), r;
  }
  std::lock_guard lock(s->window->busy);
  s->window->swapchains.push_back(s.get());
  *out = reinterpret_cast<VkSwapchainKHR>(s.release());
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL swapchainImages(VkDevice, VkSwapchainKHR handle, uint32_t* count, VkImage* out) {
  auto& all = reinterpret_cast<Swapchain*>(handle)->pictures;
  return some(all.size(), count, out, [&](auto& image, uint32_t i) { image = all[i].image; });
}

VKAPI_ATTR VkResult VKAPI_CALL acquire(VkDevice d, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) {
  auto& s = *reinterpret_cast<Swapchain*>(handle);
  using Clock = std::chrono::steady_clock;
  const auto until = timeout > uint64_t(INT64_MAX) / 2 ? Clock::time_point::max() : Clock::now() + std::chrono::nanoseconds(timeout);
  int free = -1;
  Picture* seen = nullptr;  // is to be looked at
  {
    std::unique_lock lock(s.window->busy);
    for (;;) {
      Picture* best = nullptr;
      for (Picture& p : s.pictures) if (p.state == Picture::Free && (!best || p.number < best->number)) best = &p;
      if (best) {
        best->state = Picture::Taken;
        free = std::exchange(best->free, -1);
        *index = uint32_t(best - s.pictures.data());
        if (best->number && Clock::now() >= s.window->nextLook) seen = best, s.window->nextLook = Clock::now() + std::chrono::seconds(30);
        break;
      }
      if (Clock::now() >= until) return timeout ? VK_TIMEOUT : VK_NOT_READY;
      // Without the window nobody gives a picture back.
      s.window->changed.wait_until(lock, std::min(until, Clock::now() + std::chrono::milliseconds(50)));
      if (s.surface->output->gone()) return VK_ERROR_SURFACE_LOST_KHR;
    }
  }
  if (seen)
    if (const int black = s.surface->output->black(seen->buffer.native, s.width, s.height); black >= 0) fprintf(stderr, "monarch: %d of 100 points of the picture are black\n", black);
  if (!s.info.syncFiles) {
    closeFile(free);
    const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 0, nullptr, semaphore ? 1u : 0u, &semaphore};
    return NEXT(vkQueueSubmit)(s.info.queue, 1, &submit, fence);
  }
  // Each gets a file of its own; -1 means that it has happened.
  VkResult r = VK_SUCCESS;
  if (semaphore) {
    int own = free >= 0 ? dup(free) : -1;
    const VkImportSemaphoreFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR, nullptr, semaphore, VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, own};
    if ((r = NEXT(vkImportSemaphoreFdKHR)(d, &import))) closeFile(own);
  }
  if (fence && !r) {
    int own = free >= 0 ? dup(free) : -1;
    const VkImportFenceFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR, nullptr, fence, VK_FENCE_IMPORT_TEMPORARY_BIT, VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT, own};
    if ((r = NEXT(vkImportFenceFdKHR)(d, &import))) closeFile(own);
  }
  closeFile(free);
  return r;
}
VKAPI_ATTR VkResult VKAPI_CALL acquire2(VkDevice d, const VkAcquireNextImageInfoKHR* info, uint32_t* index) { return acquire(d, info->swapchain, info->timeout, info->semaphore, info->fence, index); }

VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue queue, const VkPresentInfoKHR* info) {
  // The pictures are drawn when all that the program names has happened.
  const std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  std::vector<VkSemaphore> drawn;
  bool files = true;
  for (uint32_t i = 0; i < info->swapchainCount; i++) {
    auto& s = *reinterpret_cast<Swapchain*>(info->pSwapchains[i]);
    files &= s.info.syncFiles;
    drawn.push_back(s.pictures[info->pImageIndices[i]].drawn);
  }
  const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, info->waitSemaphoreCount, info->pWaitSemaphores, stages.data(), 0, nullptr, files ? uint32_t(drawn.size()) : 0, drawn.data()};
  VkResult all = NEXT(vkQueueSubmit)(queue, 1, &submit, VK_NULL_HANDLE);
  if (!all && !files) all = NEXT(vkQueueWaitIdle)(queue);
  for (uint32_t i = 0; i < info->swapchainCount; i++) {
    auto& s = *reinterpret_cast<Swapchain*>(info->pSwapchains[i]);
    Picture& p = s.pictures[info->pImageIndices[i]];
    VkResult r = all;
    int file = -1;
    if (!r && files) {
      const VkSemaphoreGetFdInfoKHR get{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, p.drawn, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
      r = NEXT(vkGetSemaphoreFdKHR)(s.device, &get, &file);
    }
    if (s.surface->output->gone()) r = VK_ERROR_SURFACE_LOST_KHR;
    std::unique_lock lock(s.window->busy);
    // Android shows the newest picture there is. For a program that wants to see all of them the next one waits
    // until the last one is there; not for ever, the screen may be off.
    if (!r && s.everyPicture) s.window->changed.wait_for(lock, std::chrono::milliseconds(100), [&] { return s.window->shown >= s.window->given; });
    if (r) {
      p.state = Picture::Free;
      closeFile(file);
    } else {
      p.state = Picture::OnScreen;
      const uint64_t number = p.number = ++s.window->given;
      lock.unlock();
      s.surface->output->show(p.buffer.native, s.width, s.height, file, number);
    }
    if (info->pResults) info->pResults[i] = r;
    if (r) all = all ? all : r;
  }
  return all;
}

// ---- which function is where

PFN_vkVoidFunction own(std::string_view name) {
  static const std::unordered_map<std::string_view, PFN_vkVoidFunction> all = {
#define OWN(name, function) {name, reinterpret_cast<PFN_vkVoidFunction>(function)}
      OWN("vkEnumerateInstanceExtensionProperties", enumerateInstanceExtensions), OWN("vkCreateInstance", createInstance), OWN("vkEnumerateDeviceExtensionProperties", enumerateDeviceExtensions),
      OWN("vkCreateDevice", createDevice), OWN("vkDestroyDevice", destroyDevice), OWN("vkCreateAndroidSurfaceKHR", createSurface), OWN("vkDestroySurfaceKHR", destroySurface),
      OWN("vkGetPhysicalDeviceSurfaceSupportKHR", surfaceSupport), OWN("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", surfaceCapabilities), OWN("vkGetPhysicalDeviceSurfaceFormatsKHR", surfaceFormats),
      OWN("vkGetPhysicalDeviceSurfacePresentModesKHR", surfaceModes), OWN("vkGetPhysicalDevicePresentRectanglesKHR", presentRectangles), OWN("vkGetDeviceGroupPresentCapabilitiesKHR", groupCapabilities),
      OWN("vkGetDeviceGroupSurfacePresentModesKHR", groupModes), OWN("vkCreateSwapchainKHR", createSwapchain), OWN("vkDestroySwapchainKHR", destroySwapchain), OWN("vkGetSwapchainImagesKHR", swapchainImages),
      OWN("vkAcquireNextImageKHR", acquire), OWN("vkAcquireNextImage2KHR", acquire2), OWN("vkQueuePresentKHR", present)};
#undef OWN
  const auto at = all.find(name);
  return at == all.end() ? nullptr : at->second;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceFunction(VkDevice d, const char* name) {
  if (!strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(deviceFunction);
  if (auto f = own(name)) return f;
  return NEXT(vkGetDeviceProcAddr)(d, name);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instanceFunction(VkInstance i, const char* name) {
  if (!strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(instanceFunction);
  if (!strcmp(name, "vkGetDeviceProcAddr")) return i ? reinterpret_cast<PFN_vkVoidFunction>(deviceFunction) : nullptr;
  if (auto f = own(name)) return f;
  return g_driver(i, name);
}

}  // namespace

PFN_vkGetInstanceProcAddr withWindows(PFN_vkGetInstanceProcAddr driver, MakeOutput make) {
  g_driver = driver;
  g_makeOutput = make;
  return instanceFunction;
}

static void remember(const std::string& file, int way, const char* result, const std::string& version) {
  const std::string next = file + ".new";
  std::ofstream(next) << way << ' ' << result << ' ' << version << '\n';
  rename(next.c_str(), file.c_str());
}
static bool remembered(const std::string& file, int& way, std::string& result, std::string& version) {
  std::ifstream in(file);
  return in >> way >> result && std::getline(in >> std::ws, version) && way >= 0 && way < kWayCount;
}

Choice::Choice(std::string file, std::string version) : file_(std::move(file)), version_(std::move(version)) {
  int way;
  std::string result, of;
  const bool known = remembered(file_, way, result, of) && of == version_, good = known && (result == "works" || result == "good");
  if (known) way_ = good ? way : (way + 1) % kWayCount;
  shown_ = good;
  if (!good) write("began");
}
void Choice::shown() { if (!shown_.exchange(true)) write("works"); }
void Choice::notOwn() {
  way_ = kFirstOther;
  shown_ = false;
  write("began");
}
void Choice::lost() { shown_ = true, write("lost"); }
void Choice::write(const char* result) const { remember(file_, way_, result, version_); }

bool anotherWayMayHelp(const std::string& file, bool broke) {
  int way;
  std::string result, version;
  if (!remembered(file, way, result, version)) return false;
  if (!broke) {
    if (result == "works") remember(file, way, "good", version);
    return false;
  }
  if (result == "good" || result == "failed" || way + 1 == kWayCount) return false;
  remember(file, way, "failed", version);
  return true;
}

}  // namespace monarch_vulkan
