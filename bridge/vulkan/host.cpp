// The ARM64 half of the Vulkan bridge. Structures look the same on x86-64 and
// ARM64, so nearly every call goes straight to the driver. What differs: finding
// functions, functions of the program that the driver calls, and windows.
#include <dlfcn.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../runtime/internal.h"

using namespace monarch_runtime;

namespace {

template <class T> T take(uint64_t v) {
  // The driver would call the program for every piece of memory it needs. It may as well use its own.
  if constexpr (std::is_same_v<T, const VkAllocationCallbacks*>) return nullptr;
  T r;
  memcpy(&r, &v, sizeof r);
  return r;
}
template <class R, class... A, size_t... i> uint64_t callWith(R (*f)(A...), const uint64_t* a, std::index_sequence<i...>) {
  if constexpr (std::is_void_v<R>) return f(take<A>(a[i])...), 0;
  else return uint64_t(f(take<A>(a[i])...));
}
template <class R, class... A> uint64_t call(R (*f)(A...), const uint64_t* a) { return callWith(f, a, std::index_sequence_for<A...>{}); }

#include "commands.host.inc"

enum : uint32_t { kXlibSurface = kCommands, kXcbSurface, kXlibSupport, kXcbSupport, kNotFound = ~0u };  // as in guest.c

struct XcbConnection;
struct XcbSurface { VkStructureType type; const void* next; VkFlags flags; XcbConnection* connection; uint32_t window; };

struct Driver {
  PFN_vkGetInstanceProcAddr find = nullptr;
  std::atomic<PFN_vkVoidFunction> functions[kCommands] = {};
  std::atomic<VkResult (*)(VkInstance, const XcbSurface*, const VkAllocationCallbacks*, VkSurfaceKHR*)> createSurface = nullptr;
  std::atomic<VkBool32 (*)(VkPhysicalDevice, uint32_t, XcbConnection*, uint32_t)> canPresent = nullptr;
  std::unordered_map<std::string_view, uint32_t> numbers;

  Driver() {
    void* library = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!library) library = dlopen("libvulkan.so", RTLD_NOW);  // Android
    if (library) find = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
    if (!find) fail("no Vulkan driver", 0);
    for (uint32_t i = 0; i < kCommands; i++) numbers[kNames[i]] = i;
    learn(nullptr);
  }

  // The functions the loader gives for one instance work for all, but which exist depends on its extensions.
  void learn(VkInstance instance) {
    for (uint32_t i = 0; i < kCommands; i++) if (auto f = find(instance, kNames[i])) functions[i] = f;
    if (!instance) return;
    if (auto f = find(instance, "vkCreateXcbSurfaceKHR")) createSurface = reinterpret_cast<decltype(createSurface.load())>(f);
    if (auto f = find(instance, "vkGetPhysicalDeviceXcbPresentationSupportKHR")) canPresent = reinterpret_cast<decltype(canPresent.load())>(f);
  }

  uint32_t number(const char* name) const {
    auto at = numbers.find(name);
    return at == numbers.end() ? kNotFound : at->second;
  }
};

Driver& driver() { static Driver d; return d; }

// ---- functions of the program that the driver calls

thread_local const uint64_t* t_arguments;  // of the call the program is in: its stack is free below

struct Callback { uint64_t function; void* data; };

uint64_t callBack(const Callback* c, std::initializer_list<uint64_t> arguments) {
  if (!t_arguments || !t_thread) return 0;  // a thread of the driver: the program does not know it
  return callProgram(c->function, (reinterpret_cast<uint64_t>(t_arguments) - 256) & ~uint64_t(63), int(arguments.size()), std::data(arguments));
}
uint64_t number(const void* p) { return reinterpret_cast<uint64_t>(p); }

VkBool32 VKAPI_PTR onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
  auto* c = static_cast<Callback*>(user);
  return VkBool32(callBack(c, {severity, types, number(data), number(c->data)}));
}
VkBool32 VKAPI_PTR onReport(VkDebugReportFlagsEXT flags, VkDebugReportObjectTypeEXT type, uint64_t object, size_t location, int32_t code, const char* layer, const char* message, void* user) {
  auto* c = static_cast<Callback*>(user);
  return VkBool32(callBack(c, {flags, uint64_t(type), object, location, uint64_t(code), number(layer), number(message), number(c->data)}));
}

// The few callbacks a program registers stay allocated: the driver does not say when it has forgotten them.
void redirect(VkDebugUtilsMessengerCreateInfoEXT& i) {
  i.pUserData = new Callback{number(reinterpret_cast<void*>(i.pfnUserCallback)), i.pUserData};
  i.pfnUserCallback = onMessage;
}
void redirect(VkDebugReportCallbackCreateInfoEXT& i) {
  i.pUserData = new Callback{number(reinterpret_cast<void*>(i.pfnCallback)), i.pUserData};
  i.pfnCallback = onReport;
}

template <class Info> uint64_t createWithCallback(uint32_t function, const uint64_t* a) {
  Info info = *take<const Info*>(a[1]);
  redirect(info);
  const uint64_t changed[] = {a[0], number(&info), 0, a[3]};
  return callDriver(function, driver().functions[function], changed);
}

// ---- instances

uint64_t createInstance(const uint64_t* a) {
  VkInstanceCreateInfo info = *take<const VkInstanceCreateInfo*>(a[0]);
  std::vector<std::unique_ptr<uint64_t[]>> copies;
  auto* last = reinterpret_cast<VkBaseOutStructure*>(&info);
  for (auto* p = static_cast<const VkBaseInStructure*>(info.pNext); p; p = p->pNext) {
    size_t size = chainedSize(p->sType);
    if (!size) break;  // unknown to this bridge: the rest stays as it is
    auto* copy = reinterpret_cast<VkBaseOutStructure*>(copies.emplace_back(new uint64_t[(size + 7) / 8]).get());
    memcpy(copy, p, size);
    if (p->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT) redirect(*reinterpret_cast<VkDebugUtilsMessengerCreateInfoEXT*>(copy));
    if (p->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT) redirect(*reinterpret_cast<VkDebugReportCallbackCreateInfoEXT*>(copy));
    last->pNext = copy;
    last = copy;
  }
  // Windows of both X11 libraries are drawn through XCB.
  std::vector<const char*> extensions;
  bool xcb = false;
  for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
    std::string_view name = info.ppEnabledExtensionNames[i];
    if (name == "VK_KHR_xlib_surface" || name == "VK_KHR_xcb_surface") {
      if (std::exchange(xcb, true)) continue;
      name = "VK_KHR_xcb_surface";
    }
    extensions.push_back(name.data());
  }
  info.enabledExtensionCount = uint32_t(extensions.size());
  info.ppEnabledExtensionNames = extensions.data();
  const uint64_t changed[] = {number(&info), 0, a[2]};
  uint64_t result = callDriver(k_vkCreateInstance, driver().functions[k_vkCreateInstance], changed);
  if (int32_t(result) == VK_SUCCESS) driver().learn(*take<VkInstance*>(a[2]));
  return result;
}

uint64_t findFunction(uint32_t finder, const uint64_t* a) {
  if (a[2] != kCheckNumber) fail("libvulkan.so.1 of the program and monarch-run come from different builds", a[2]);
  Driver& d = driver();
  auto* name = take<const char*>(a[1]);
  if (finder == k_vkGetInstanceProcAddr && a[0]) {
    static constexpr std::pair<std::string_view, uint32_t> kWindows[] = {{"vkCreateXlibSurfaceKHR", kXlibSurface}, {"vkCreateXcbSurfaceKHR", kXcbSurface},
        {"vkGetPhysicalDeviceXlibPresentationSupportKHR", kXlibSupport}, {"vkGetPhysicalDeviceXcbPresentationSupportKHR", kXcbSupport}};
    for (auto& [window, number] : kWindows) if (window == name) return d.createSurface.load() ? number : kNotFound;
  }
  uint32_t n = d.number(name);
  if (n == kNotFound) return n;
  PFN_vkVoidFunction f;
  if (finder == k_vkGetInstanceProcAddr) f = d.find(take<VkInstance>(a[0]), name);
  else f = reinterpret_cast<PFN_vkGetDeviceProcAddr>(d.functions[k_vkGetDeviceProcAddr].load())(take<VkDevice>(a[0]), name);
  if (!f) return kNotFound;
  if (!d.functions[n].load()) d.functions[n] = f;
  return n;
}

// ---- windows: the number of a window means the same on every connection to the X server

XcbConnection* connection() {
  static XcbConnection* c = [] {
    void* library = dlopen("libxcb.so.1", RTLD_NOW);
    auto connect = library ? reinterpret_cast<XcbConnection* (*)(const char*, int*)>(dlsym(library, "xcb_connect")) : nullptr;
    if (!connect) fail("no libxcb.so.1 for a Vulkan window", 0);
    return connect(nullptr, nullptr);
  }();
  return c;
}

uint64_t createSurface(const uint64_t* a) {
  auto create = driver().createSurface.load();
  if (!create) return uint64_t(VK_ERROR_EXTENSION_NOT_PRESENT);
  XcbSurface info{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, nullptr, 0, connection(), uint32_t(a[1])};
  return uint64_t(create(take<VkInstance>(a[0]), &info, nullptr, take<VkSurfaceKHR*>(a[2])));
}
uint64_t canPresent(const uint64_t* a) {
  auto ask = driver().canPresent.load();
  return ask ? ask(take<VkPhysicalDevice>(a[0]), uint32_t(a[1]), connection(), uint32_t(a[2])) : VK_FALSE;
}

uint64_t onCall(uint32_t function, const uint64_t* a) {
  auto* outer = std::exchange(t_arguments, a);
  uint64_t result;
  switch (function) {
    case k_vkCreateInstance: result = createInstance(a); break;
    case k_vkGetInstanceProcAddr: case k_vkGetDeviceProcAddr: result = findFunction(function, a); break;
    case k_vkCreateDebugUtilsMessengerEXT: result = createWithCallback<VkDebugUtilsMessengerCreateInfoEXT>(function, a); break;
    case k_vkCreateDebugReportCallbackEXT: result = createWithCallback<VkDebugReportCallbackCreateInfoEXT>(function, a); break;
    case kXlibSurface: case kXcbSurface: result = createSurface(a); break;
    case kXlibSupport: case kXcbSupport: result = canPresent(a); break;
    default:
      PFN_vkVoidFunction f = function < kCommands ? driver().functions[function].load(std::memory_order_relaxed) : nullptr;
      if (!f) fail("the driver does not have Vulkan function", function);
      result = callDriver(function, f, a);
  }
  t_arguments = outer;
  return result;
}

const bool g_registered = (g_bridges[kVulkanBridge] = onCall, true);

}  // namespace
