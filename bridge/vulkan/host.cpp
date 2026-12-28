// The ARM64 half of the Vulkan bridge. Structures look the same on x86-64 and
// ARM64, so nearly every call goes straight to the driver. What differs: finding
// functions, functions of the program that the driver calls, and windows.
#include <dlfcn.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../runtime/internal.h"
#include "../x11/server.h"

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
#ifdef __ANDROID__
constexpr char kNativeSurface[] = "VK_KHR_android_surface", kCreateSurface[] = "vkCreateAndroidSurfaceKHR";
struct NativeSurface { VkStructureType type; const void* next; VkFlags flags; void* window; };
#else
constexpr char kNativeSurface[] = "VK_KHR_xcb_surface", kCreateSurface[] = "vkCreateXcbSurfaceKHR";
struct NativeSurface { VkStructureType type; const void* next; VkFlags flags; XcbConnection* connection; uint32_t window; };
#endif
bool isX11Surface(std::string_view extension) { return extension == "VK_KHR_xlib_surface" || extension == "VK_KHR_xcb_surface"; }

struct Driver {
  PFN_vkGetInstanceProcAddr find = nullptr;
  std::atomic<PFN_vkVoidFunction> functions[kCommands] = {};
  std::atomic<VkResult (*)(VkInstance, const NativeSurface*, const VkAllocationCallbacks*, VkSurfaceKHR*)> createSurface = nullptr;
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
    if (auto f = find(instance, kCreateSurface)) createSurface = reinterpret_cast<decltype(createSurface.load())>(f);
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
  std::vector<const char*> extensions;
  bool windows = false;
  for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
    std::string_view name = info.ppEnabledExtensionNames[i];
    if (isX11Surface(name)) {
      if (std::exchange(windows, true)) continue;
      name = kNativeSurface;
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

// ---- windows
// With an X server of the system: the number of a window means the same on every
// connection to it. With the one inside monarch-run (bridge/x11) the driver does
// not know the windows of the program. They are drawn to the native window of the screen.

bool ownScreen() { return g_connectToDisplay; }

#ifdef __ANDROID__
uint64_t createSurfaceFor(VkInstance instance, uint32_t, VkSurfaceKHR* out) {
  auto* window = ownScreen() ? monarch_x11::screen().nativeWindow() : nullptr;
  if (!window) return uint64_t(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR);
  NativeSurface info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, nullptr, 0, window};
  return uint64_t(driver().createSurface.load()(instance, &info, nullptr, out));
}
uint64_t canPresent(const uint64_t*) { return VK_TRUE; }
#else
struct Xcb {
  void* library = dlopen("libxcb.so.1", RTLD_NOW);
  XcbConnection* connection = nullptr;
  template <class F> F* get(const char* name) {
    auto* f = library ? reinterpret_cast<F*>(dlsym(library, name)) : nullptr;
    if (!f) fail("no libxcb.so.1 for a Vulkan window", 0);
    return f;
  }
  // A program on the X server inside monarch-run is a test: its picture goes to a window of this X server.
  Xcb() { connection = get<XcbConnection*(const char*, int*)>("xcb_connect")(ownScreen() ? getenv("MONARCH_SCREEN_DISPLAY") : nullptr, nullptr); }

  uint32_t createWindow(int width, int height) {
    struct Screens { const uint32_t* first; int left, index; };  // the number of the root window comes first
    struct Cookie { unsigned sequence; };
    const uint32_t root = *get<Screens(const void*)>("xcb_setup_roots_iterator")(get<const void*(XcbConnection*)>("xcb_get_setup")(connection)).first;
    const uint32_t window = get<uint32_t(XcbConnection*)>("xcb_generate_id")(connection);
    get<Cookie(XcbConnection*, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint32_t, uint32_t, const void*)>("xcb_create_window")(
        connection, 0, window, root, 0, 0, uint16_t(width), uint16_t(height), 0, 1, 0, 0, nullptr);
    get<Cookie(XcbConnection*, uint32_t)>("xcb_map_window")(connection, window);
    get<int(XcbConnection*)>("xcb_flush")(connection);
    return window;
  }
};
Xcb& xcb() { static Xcb x; return x; }

uint64_t createSurfaceFor(VkInstance instance, uint32_t window, VkSurfaceKHR* out) {
  int width, height;
  if (ownScreen()) {
    if (!monarch_x11::windowSize(window, width, height)) return uint64_t(VK_ERROR_SURFACE_LOST_KHR);
    window = xcb().createWindow(width, height);
  }
  NativeSurface info{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, nullptr, 0, xcb().connection, window};
  return uint64_t(driver().createSurface.load()(instance, &info, nullptr, out));
}
uint64_t canPresent(const uint64_t* a) {
  auto ask = driver().canPresent.load();
  if (ownScreen()) return VK_TRUE;
  return ask ? ask(take<VkPhysicalDevice>(a[0]), uint32_t(a[1]), xcb().connection, uint32_t(a[2])) : VK_FALSE;
}
#endif

// Which window of the program a surface belongs to.
std::mutex g_surfacesBusy;
std::unordered_map<uint64_t, uint32_t> g_surfaces;

uint64_t createSurface(const uint64_t* a) {
  if (!driver().createSurface.load()) return uint64_t(VK_ERROR_EXTENSION_NOT_PRESENT);
  auto* out = take<VkSurfaceKHR*>(a[2]);
  uint64_t result = createSurfaceFor(take<VkInstance>(a[0]), uint32_t(a[1]), out);
  if (int32_t(result) != VK_SUCCESS) return result;
  std::lock_guard lock(g_surfacesBusy);
  g_surfaces[reinterpret_cast<uint64_t>(*out)] = uint32_t(a[1]);
  return result;
}

// What the program has to see is its window, not the screen of the phone: the size
// it gave the window, and no rotation. Programs for a desktop take the rotation
// they find here for their own picture without turning it; so Android has to.
void describe(uint64_t surface, VkSurfaceCapabilitiesKHR& c) {
  int width, height;
  {
    std::lock_guard lock(g_surfacesBusy);
    auto s = g_surfaces.find(surface);
    if (s == g_surfaces.end() || !monarch_x11::windowSize(s->second, width, height)) return;
  }
  c.currentExtent = {uint32_t(width), uint32_t(height)};
  c.supportedTransforms = c.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  c.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}

uint64_t createSwapchain(const uint64_t* a) {
  VkSwapchainCreateInfoKHR info = *take<const VkSwapchainCreateInfoKHR*>(a[1]);
#ifdef __ANDROID__
  info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;  // not every version of Android knows the other one
#endif
  const uint64_t changed[] = {a[0], number(&info), 0, a[3]};
  return callDriver(k_vkCreateSwapchainKHR, driver().functions[k_vkCreateSwapchainKHR], changed);
}

// The program finds the extensions for X11 windows where the driver has one for its own kind.
uint64_t listExtensions(const uint64_t* a) {
  auto list = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(driver().functions[k_vkEnumerateInstanceExtensionProperties].load());
  auto* layer = take<const char*>(a[0]);
  auto* count = take<uint32_t*>(a[1]);
  auto* out = take<VkExtensionProperties*>(a[2]);
  if (layer) return uint64_t(list(layer, count, out));
  uint32_t n = 0;
  if (VkResult r = list(nullptr, &n, nullptr)) return uint64_t(r);
  std::vector<VkExtensionProperties> all(n);
  if (VkResult r = list(nullptr, &n, all.data()); r < 0) return uint64_t(r);
  all.resize(n);
  if (std::erase_if(all, [](auto& e) { return !strcmp(e.extensionName, kNativeSurface); })) {
    std::erase_if(all, [](auto& e) { return isX11Surface(e.extensionName); });
    all.push_back({"VK_KHR_xlib_surface", 6});
    all.push_back({"VK_KHR_xcb_surface", 6});
  }
  if (!out) return *count = uint32_t(all.size()), VK_SUCCESS;
  *count = std::min(*count, uint32_t(all.size()));
  std::copy_n(all.begin(), *count, out);
  return *count < all.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

uint64_t callForScreen(uint32_t function, PFN_vkVoidFunction f, const uint64_t* a) {
  if (function == k_vkCreateSwapchainKHR) return createSwapchain(a);
  uint64_t result = callDriver(function, f, a);
  switch (function) {
    case k_vkGetPhysicalDeviceSurfaceCapabilitiesKHR: if (!result) describe(a[1], *take<VkSurfaceCapabilitiesKHR*>(a[2])); break;
    case k_vkGetPhysicalDeviceSurfaceCapabilities2KHR:
      if (!result) describe(reinterpret_cast<uint64_t>(take<const VkPhysicalDeviceSurfaceInfo2KHR*>(a[1])->surface), take<VkSurfaceCapabilities2KHR*>(a[2])->surfaceCapabilities);
      break;
    // Android says so for every picture that it has to turn. Programs would start over each time.
    case k_vkAcquireNextImageKHR: case k_vkAcquireNextImage2KHR: case k_vkQueuePresentKHR: if (int32_t(result) == VK_SUBOPTIMAL_KHR) result = VK_SUCCESS; break;
  }
  return result;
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
    case k_vkEnumerateInstanceExtensionProperties: result = listExtensions(a); break;
    default:
      PFN_vkVoidFunction f = function < kCommands ? driver().functions[function].load(std::memory_order_relaxed) : nullptr;
      if (!f) fail("the driver does not have Vulkan function", function);
      result = ownScreen() ? callForScreen(function, f, a) : callDriver(function, f, a);
  }
  t_arguments = outer;
  return result;
}

const bool g_registered = (g_bridges[kVulkanBridge] = onCall, true);

}  // namespace
