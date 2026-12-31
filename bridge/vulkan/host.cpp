// The ARM64 half of the Vulkan bridge. Structures look the same on x86-64 and
// ARM64, so nearly every call goes straight to the driver. What differs: finding
// functions, functions of the program that the driver calls, and windows.
#include <dlfcn.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../runtime/internal.h"
#include "../x11/server.h"
#include "driver.h"
#include "own_driver.h"
#include "shaders.h"

using namespace monarch_runtime;
using namespace monarch_vulkan;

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

// Ways past the X server. With the one inside monarch-run every surface is made by this bridge.
bool isOtherSurface(std::string_view extension) { return extension == "VK_EXT_headless_surface" || extension == "VK_KHR_display" || extension == "VK_KHR_wayland_surface"; }

// The only functions there are before an instance. Android writes a line about an error for each other one.
bool isGlobal(std::string_view name) {
  return name == "vkCreateInstance" || name == "vkGetInstanceProcAddr" || name.starts_with("vkEnumerateInstance");
}

struct Driver {
  PFN_vkGetInstanceProcAddr find = nullptr;
  std::atomic<PFN_vkVoidFunction> functions[kCommands] = {};
  std::atomic<VkResult (*)(VkInstance, const NativeSurface*, const VkAllocationCallbacks*, VkSurfaceKHR*)> createSurface = nullptr;
  std::atomic<VkBool32 (*)(VkPhysicalDevice, uint32_t, XcbConnection*, uint32_t)> canPresent = nullptr;
  std::unordered_map<std::string_view, uint32_t> numbers;
  std::atomic<void (*)()> onFirstPicture = nullptr, onLost = nullptr;
  bool watched = getenv("MONARCH_VULKAN_WATCH");  // the driver that the app brings along: what it says goes to the log, and at which command it stops

  Driver() {
#ifdef __ANDROID__
    // The driver of the app, the file that remembers which of the two works, and what it has to be asked again for.
    const char *own = getenv("MONARCH_DRIVER"), *notes = getenv("MONARCH_DRIVER_NOTES"), *version = getenv("MONARCH_DRIVER_VERSION");
    if (own && !access(own, R_OK) && notes && version) {
      static Choice choice(notes, version);
      auto shown = [] {
        fprintf(stderr, "monarch: the first picture of %s video driver is on the screen\n", choice.way().own ? "the own" : "the phone's");
        choice.shown();
      };
      if (choice.way().debug) setenv("TU_DEBUG", choice.way().debug, 1);
      if (choice.way().own && !(find = openOwnDriver(own, shown))) choice.notOwn();
      if (!find) onFirstPicture = shown;
      onLost = [] { choice.lost(); };
      watched |= find != nullptr;
      setenv("MONARCH_VULKAN_LAYERS", choice.way().layers ? "1" : "0", 1);
      fprintf(stderr, "monarch: %s video driver\nmonarch: way %d of %d to draw: %s\n", find ? "the own" : "the phone's", choice.number() + 1, kWayCount, choice.way().name);
    }
#endif
    void* library = find ? nullptr : dlopen("libvulkan.so.1", RTLD_NOW);
    if (!library && !find) library = dlopen("libvulkan.so", RTLD_NOW);  // Android
    if (library) find = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
    if (!find) fail("no Vulkan driver", 0);
    for (uint32_t i = 0; i < kCommands; i++) numbers[kNames[i]] = i;
    learn(nullptr);
  }

  // The functions the loader gives for one instance work for all, but which exist depends on its extensions.
  void learn(VkInstance instance) {
    for (uint32_t i = 0; i < kCommands; i++) if (instance || isGlobal(kNames[i])) if (auto f = find(instance, kNames[i])) functions[i] = f;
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

constexpr uint32_t kNoFunction = ~0u;
thread_local uint32_t t_function = kNoFunction;  // that the program is in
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

// ---- for the log: what the driver can do and what it refuses

bool reports() {  // the app asks for it only after this library is there
  static const bool wanted = getenv("MONARCH_VULKAN_REPORT");
  return wanted;
}

// The formats that games for PCs take for granted, and what they do with them.
void reportFormats(VkPhysicalDevice device) {
#define FORMAT(name) {#name, VK_FORMAT_##name}
  struct Name { const char* name; VkFormat format; };
  static constexpr Name kPictures[] = {FORMAT(R8_UNORM), FORMAT(R8G8_UNORM), FORMAT(R8G8B8A8_UNORM), FORMAT(R8G8B8A8_SRGB), FORMAT(B8G8R8A8_UNORM), FORMAT(B8G8R8A8_SRGB), FORMAT(R16_UNORM), FORMAT(R16G16_UNORM),
      FORMAT(R16G16B16A16_UNORM), FORMAT(R16_SFLOAT), FORMAT(R16G16_SFLOAT), FORMAT(R16G16B16A16_SFLOAT), FORMAT(B10G11R11_UFLOAT_PACK32), FORMAT(A2B10G10R10_UNORM_PACK32)};
  static constexpr Name kWritten[] = {FORMAT(R8_UNORM), FORMAT(R8G8_UNORM), FORMAT(R8G8B8A8_UNORM), FORMAT(B8G8R8A8_UNORM), FORMAT(R16_SFLOAT), FORMAT(R16G16_SFLOAT), FORMAT(R16G16B16A16_SFLOAT), FORMAT(R32_SFLOAT),
      FORMAT(R32G32_SFLOAT), FORMAT(R32G32B32A32_SFLOAT), FORMAT(R16_UINT), FORMAT(R32_UINT), FORMAT(R32G32_UINT), FORMAT(R32G32B32A32_UINT), FORMAT(B10G11R11_UFLOAT_PACK32), FORMAT(A2B10G10R10_UNORM_PACK32)};
  static constexpr Name kDepth[] = {FORMAT(D16_UNORM), FORMAT(X8_D24_UNORM_PACK32), FORMAT(D32_SFLOAT), FORMAT(D24_UNORM_S8_UINT), FORMAT(D32_SFLOAT_S8_UINT)};
  static constexpr Name kPacked[] = {FORMAT(BC1_RGBA_UNORM_BLOCK), FORMAT(BC3_UNORM_BLOCK), FORMAT(BC4_UNORM_BLOCK), FORMAT(BC5_UNORM_BLOCK), FORMAT(BC6H_UFLOAT_BLOCK), FORMAT(BC7_UNORM_BLOCK), FORMAT(ETC2_R8G8B8_UNORM_BLOCK),
      FORMAT(EAC_R11G11_UNORM_BLOCK), FORMAT(ASTC_4x4_UNORM_BLOCK), FORMAT(ASTC_4x4_SFLOAT_BLOCK)};
#undef FORMAT
  auto without = [&](const char* what, auto& formats, VkFormatFeatureFlags needed) {
    fprintf(stderr, "monarch: formats not %s:", what);
    for (auto& f : formats) {
      VkFormatProperties p;
      reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(driverFunction(k_vkGetPhysicalDeviceFormatProperties))(device, f.format, &p);
      if ((p.optimalTilingFeatures & needed) != needed) fprintf(stderr, " %s", f.name);
    }
    fprintf(stderr, "\n");
  };
  without("read with a filter", kPictures, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
  without("drawn to", kPictures, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
  without("written by shaders", kWritten, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
  without("used for depth", kDepth, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT);
  without("read compressed", kPacked, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
}

void reportDevices(VkInstance instance) {
  auto get = [&](const char* name) { return driver().find(instance, name); };
  VkPhysicalDevice devices[4];
  uint32_t count = 4;
  reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get("vkEnumeratePhysicalDevices"))(instance, &count, devices);
  for (uint32_t i = 0; i < count; i++) {
    VkPhysicalDeviceProperties p;
    reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get("vkGetPhysicalDeviceProperties"))(devices[i], &p);
    fprintf(stderr, "monarch: Vulkan %u.%u.%u on %s, driver %x\nmonarch: it does not have:", VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), p.deviceName, p.driverVersion);
    VkPhysicalDeviceFeatures features;
    reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(get("vkGetPhysicalDeviceFeatures"))(devices[i], &features);
    static_assert(sizeof features == std::size(kFeatures) * sizeof(VkBool32));
    for (size_t f = 0; f < std::size(kFeatures); f++) if (!reinterpret_cast<const VkBool32*>(&features)[f]) fprintf(stderr, " %s", kFeatures[f]);
    auto list = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get("vkEnumerateDeviceExtensionProperties"));
    uint32_t n = 0;
    list(devices[i], nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> extensions(n);
    list(devices[i], nullptr, &n, extensions.data());
    fprintf(stderr, "\nmonarch: it has:");
    for (auto& e : extensions) fprintf(stderr, " %s", e.extensionName);
    const VkPhysicalDeviceLimits& l = p.limits;
    fprintf(stderr, "\nmonarch: its limits: %u sets, %u samplers, %u textures and %u images of a stage, %u resources, %u bytes of constants, uniform buffers of %u bytes, storage buffers from every %u bytes\n", l.maxBoundDescriptorSets,
            l.maxPerStageDescriptorSamplers, l.maxPerStageDescriptorSampledImages, l.maxPerStageDescriptorStorageImages, l.maxPerStageResources, l.maxPushConstantsSize, l.maxUniformBufferRange, unsigned(l.minStorageBufferOffsetAlignment));
    VkPhysicalDeviceMemoryProperties memory;
    reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get("vkGetPhysicalDeviceMemoryProperties"))(devices[i], &memory);
    fprintf(stderr, "monarch: its memory:");
    for (uint32_t h = 0; h < memory.memoryHeapCount; h++) fprintf(stderr, " %llu MB", static_cast<unsigned long long>(memory.memoryHeaps[h].size >> 20));
    for (uint32_t t = 0; t < memory.memoryTypeCount; t++) fprintf(stderr, " %u:%x", memory.memoryTypes[t].heapIndex, memory.memoryTypes[t].propertyFlags);
    fprintf(stderr, "\n");
    reportFormats(devices[i]);
  }
}

// Errors of functions that return a VkResult; each kind only the first few times.
void reportError(uint32_t function, uint64_t result) {
  static std::atomic<int> told[kCommands];
  if (function >= kCommands || int32_t(result) >= 0) return;
  const std::string_view name = kNames[function];
  for (std::string_view kind : {"vkCreate", "vkAllocate", "vkBind", "vkQueue", "vkWait", "vkBegin", "vkEnd", "vkMap", "vkAcquire", "vkGetPhysicalDeviceImageFormat"})
    if (name.starts_with(kind) && told[function]++ < 5) fprintf(stderr, "monarch: %s says %d\n", kNames[function], int32_t(result));
}

// ---- instances

// What the driver of the app says about its errors goes to the log: nobody else would hear it.
void listenToDriver(VkInstance instance) {
  auto make = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(driver().find(instance, "vkCreateDebugUtilsMessengerEXT"));
  if (!make) return;
  VkDebugUtilsMessengerCreateInfoEXT info{};
  info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
  info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
  info.pfnUserCallback = [](VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*) -> VkBool32 {
    static std::mutex busy;
    static std::unordered_map<std::string, int> told;
    std::lock_guard lock(busy);
    if (const std::string text = data->pMessage ? data->pMessage : ""; told.size() < 40 && ++told[text] <= 2) fprintf(stderr, "monarch: the video driver says: %.300s\n", text.c_str());
    return VK_FALSE;
  };
  VkDebugUtilsMessengerEXT messenger;  // as long as the process
  make(instance, &info, nullptr, &messenger);
}

uint64_t createInstance(const uint64_t* a) {
  VkInstanceCreateInfo info = *take<const VkInstanceCreateInfo*>(a[0]);
  Chain chain;
  info.pNext = chain.copy(info.pNext, [](VkBaseOutStructure* s) {
    if (s->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT) redirect(*reinterpret_cast<VkDebugUtilsMessengerCreateInfoEXT*>(s));
    if (s->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT) redirect(*reinterpret_cast<VkDebugReportCallbackCreateInfoEXT*>(s));
  });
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
  if (driver().watched && std::none_of(extensions.begin(), extensions.end(), [](auto* e) { return !strcmp(e, VK_EXT_DEBUG_UTILS_EXTENSION_NAME); })) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  info.enabledExtensionCount = uint32_t(extensions.size());
  info.ppEnabledExtensionNames = extensions.data();
  const uint64_t changed[] = {number(&info), 0, a[2]};
  uint64_t result = callDriver(k_vkCreateInstance, driver().functions[k_vkCreateInstance], changed);
  if (int32_t(result) == VK_SUCCESS) {
    const VkInstance made = *take<VkInstance*>(a[2]);
    driver().learn(made);
    static std::atomic<bool> told = false;
    if (reports() && !told.exchange(true)) reportDevices(made);
    lookForTextures(made);
    if (driver().watched) listenToDriver(made);
  }
  return result;
}

// ---- devices and their shaders

std::atomic<ShaderAbilities> g_abilities = ShaderAbilities{};

// The program gets what its shaders need, also where it did not ask for it.
uint64_t createDevice(const uint64_t* a) {
  auto device = take<VkPhysicalDevice>(a[0]);
  VkDeviceCreateInfo info = *take<const VkDeviceCreateInfo*>(a[1]);
  VkPhysicalDeviceFeatures has, features = {};
  VK(vkGetPhysicalDeviceFeatures)(device, &has);
  auto add = [&](VkPhysicalDeviceFeatures& f) {
    f.shaderStorageImageWriteWithoutFormat = has.shaderStorageImageWriteWithoutFormat;
    f.shaderStorageImageReadWithoutFormat = has.shaderStorageImageReadWithoutFormat;
  };
  bool chained = false;
  Chain chain;
  info.pNext = chain.copy(info.pNext, [&](VkBaseOutStructure* s) {
    if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) add(reinterpret_cast<VkPhysicalDeviceFeatures2*>(s)->features), chained = true;
  });
  for (auto* s = static_cast<const VkBaseInStructure*>(info.pNext); s; s = s->pNext) chained |= s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  if (!chained) {
    if (info.pEnabledFeatures) features = *info.pEnabledFeatures;
    add(features);
    info.pEnabledFeatures = &features;
  }

  constexpr char kLayers[] = "VK_EXT_shader_viewport_index_layer";
  uint32_t count = 0;
  VK(vkEnumerateDeviceExtensionProperties)(device, nullptr, &count, nullptr);
  std::vector<VkExtensionProperties> offered(count);
  VK(vkEnumerateDeviceExtensionProperties)(device, nullptr, &count, offered.data());
  const bool layer = std::any_of(offered.begin(), offered.end(), [&](auto& e) { return !strcmp(e.extensionName, kLayers); });
  std::vector<const char*> extensions(info.ppEnabledExtensionNames, info.ppEnabledExtensionNames + info.enabledExtensionCount);
  if (layer && std::none_of(extensions.begin(), extensions.end(), [&](auto* e) { return !strcmp(e, kLayers); })) extensions.push_back(kLayers);
  const bool markers = driver().watched && wantMarkers(offered, extensions);
  info.enabledExtensionCount = uint32_t(extensions.size());
  info.ppEnabledExtensionNames = extensions.data();

  const uint64_t changed[] = {a[0], number(&info), 0, a[3]};
  uint64_t result;
  if (!callForTextures(k_vkCreateDevice, changed, result)) result = callDriver(k_vkCreateDevice, driver().functions[k_vkCreateDevice], changed);
  if (reports() && !layer) fprintf(stderr, "monarch: the driver has no way to choose a layer in vertex shaders\n");
  if (result == VK_SUCCESS && markers) startMarkers(device, *take<VkDevice*>(a[3]));
  if (result == VK_SUCCESS) g_abilities = {bool(has.shaderStorageImageWriteWithoutFormat), bool(has.shaderStorageImageReadWithoutFormat), layer};
  return result;
}

uint64_t createShader(const uint64_t* a) {
  VkShaderModuleCreateInfo info = *take<const VkShaderModuleCreateInfo*>(a[1]);
  const uint32_t* const code = info.pCode;
  const size_t words = info.codeSize / 4;
  auto repaired = repairShader(code, words, g_abilities);
  if (!repaired.empty()) info.pCode = repaired.data(), info.codeSize = repaired.size() * 4;
  const uint64_t changed[] = {a[0], number(&info), 0, a[3]};
  const uint64_t result = callDriver(k_vkCreateShaderModule, driver().functions[k_vkCreateShaderModule], changed);
  if (!result) rememberShader(*take<VkShaderModule*>(a[3]), code, words, std::move(repaired));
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
  if (n == kNotFound || (finder == k_vkGetInstanceProcAddr && !a[0] && !isGlobal(name))) return kNotFound;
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
VkResult surfaceOf(VkInstance instance, void* window, VkSurfaceKHR* out) {
  NativeSurface info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, nullptr, 0, window};
  return driver().createSurface.load()(instance, &info, nullptr, out);
}
VkResult createSystemSurface(VkInstance, uint32_t, VkSurfaceKHR*) { return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR; }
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

  struct Cookie { unsigned sequence; };
  uint32_t createWindow(int width, int height) {
    struct Screens { const uint32_t* first; int left, index; };  // the number of the root window comes first
    const uint32_t root = *get<Screens(const void*)>("xcb_setup_roots_iterator")(get<const void*(XcbConnection*)>("xcb_get_setup")(connection)).first;
    const uint32_t window = get<uint32_t(XcbConnection*)>("xcb_generate_id")(connection);
    get<Cookie(XcbConnection*, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint32_t, uint32_t, const void*)>("xcb_create_window")(
        connection, 0, window, root, 0, 0, uint16_t(width), uint16_t(height), 0, 1, 0, 0, nullptr);
    get<Cookie(XcbConnection*, uint32_t)>("xcb_map_window")(connection, window);
    get<int(XcbConnection*)>("xcb_flush")(connection);
    return window;
  }
  void destroyWindow(uint32_t window) {
    get<Cookie(XcbConnection*, uint32_t)>("xcb_destroy_window")(connection, window);
    get<int(XcbConnection*)>("xcb_flush")(connection);
  }
};
Xcb& xcb() { static Xcb x; return x; }

VkResult createSystemSurface(VkInstance instance, uint32_t window, VkSurfaceKHR* out) {
  NativeSurface info{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, nullptr, 0, xcb().connection, window};
  return driver().createSurface.load()(instance, &info, nullptr, out);
}
uint64_t canPresent(const uint64_t* a) {
  auto ask = driver().canPresent.load();
  if (ownScreen()) return VK_TRUE;
  return ask ? ask(take<VkPhysicalDevice>(a[0]), uint32_t(a[1]), xcb().connection, uint32_t(a[2])) : VK_FALSE;
}
#endif

// Android takes the window away when the player leaves the app and gives a new one
// afterwards. A desktop does not do that, and most programs end when their surface is
// lost. So the program gets a surface of the bridge, and the one of the driver behind it
// changes. While there is no window, the program waits in the next call that needs one.
// Then it hears "out of date", as after a change of size, and makes a new swapchain.

constexpr std::chrono::nanoseconds kForever = std::chrono::hours(24 * 365);

struct DriverSurface {
  VkInstance instance;
  uint32_t number;  // of the native window
  VkSurfaceKHR surface = VK_NULL_HANDLE;
#ifndef __ANDROID__
  uint32_t window = 0;
#endif
  DriverSurface(VkInstance i, uint32_t n) : instance(i), number(n) {}
  DriverSurface(const DriverSurface&) = delete;
  ~DriverSurface() {
    if (surface) reinterpret_cast<PFN_vkDestroySurfaceKHR>(driver().functions[k_vkDestroySurfaceKHR].load())(instance, surface, nullptr);
#ifndef __ANDROID__
    if (window) xcb().destroyWindow(window);
#endif
  }
  bool lost() const { return number != monarch_x11::screen().nativeNumber(); }
};
using Shared = std::shared_ptr<DriverSurface>;  // by the surface of the program and by the swapchains on it

struct Surface {
  VkInstance instance;
  uint32_t window;  // of the program
  std::mutex busy;
  Shared now;
};

std::mutex g_swapchainsBusy;
std::unordered_map<uint64_t, Shared> g_swapchains;

Shared onScreen(uint64_t swapchain) {
  std::lock_guard lock(g_swapchainsBusy);
  auto s = g_swapchains.find(swapchain);
  return s == g_swapchains.end() ? nullptr : s->second;
}

// The surface of the driver for the window that is there now. Waits for one.
VkResult current(Surface& s, Shared& out) {
  std::lock_guard lock(s.busy);
  while (!s.now || s.now->lost()) {
    auto native = monarch_x11::screen().nativeWindow(kForever);
    if (!native.number) continue;
#ifdef __ANDROID__
    // The phone has one window for all windows of the program, and the driver takes it only once.
    static std::mutex onlyOne;
    static std::weak_ptr<DriverSurface> last;
    std::lock_guard only(onlyOne);
    auto made = last.lock();
    if (made && made->instance == s.instance && made->number == native.number) {
      ANativeWindow_release(static_cast<ANativeWindow*>(native.window));
      s.now = made;
      break;
    }
    made = std::make_shared<DriverSurface>(s.instance, native.number);
    VkResult result = surfaceOf(s.instance, native.window, &made->surface);
    ANativeWindow_release(static_cast<ANativeWindow*>(native.window));  // the driver keeps it as long as it needs it
    if (result == VK_SUCCESS) last = made;
#else
    auto made = std::make_shared<DriverSurface>(s.instance, native.number);
    int width, height;
    if (!monarch_x11::windowSize(s.window, width, height)) return VK_ERROR_SURFACE_LOST_KHR;
    made->window = xcb().createWindow(width, height);
    VkResult result = createSystemSurface(s.instance, made->window, &made->surface);
#endif
    if (reports()) fprintf(stderr, "monarch: window %u of the phone for window %x of the game: Vulkan says %d\n", native.number, s.window, int(result));
    if (result == VK_SUCCESS) s.now = made;
    else if (!made->lost()) return result;
  }
  out = s.now;
  return VK_SUCCESS;
}

// Calls `f` with the surface of the driver, again if the window went away meanwhile.
template <class F> uint64_t withSurface(uint64_t surface, F f) {
  if (!surface) return f(nullptr);
  for (;;) {
    Shared now;
    if (VkResult result = current(*reinterpret_cast<Surface*>(surface), now)) return uint64_t(result);
    uint64_t result = f(now);
    if (int32_t(result) >= 0 || !now->lost()) return result;
  }
}
uint64_t handle(const Shared& s) { return s ? reinterpret_cast<uint64_t>(s->surface) : 0; }

uint64_t createSurface(const uint64_t* a) {
  if (!driver().createSurface.load()) return uint64_t(VK_ERROR_EXTENSION_NOT_PRESENT);
  auto* out = take<VkSurfaceKHR*>(a[2]);
  if (!ownScreen()) return uint64_t(createSystemSurface(take<VkInstance>(a[0]), uint32_t(a[1]), out));
  auto made = std::make_unique<Surface>();
  made->instance = take<VkInstance>(a[0]);
  made->window = uint32_t(a[1]);
  Shared first;
  if (VkResult result = current(*made, first)) return uint64_t(result);
  *out = reinterpret_cast<VkSurfaceKHR>(made.release());
  return VK_SUCCESS;
}

// What the program has to see is its window, not the screen of the phone: the size
// it gave the window, and no rotation. Programs for a desktop take the rotation
// they find here for their own picture without turning it; so Android has to.
void describe(uint64_t surface, VkSurfaceCapabilitiesKHR& c) {
  int width, height;
  if (!surface || !monarch_x11::windowSize(reinterpret_cast<Surface*>(surface)->window, width, height)) return;
  c.currentExtent = {uint32_t(width), uint32_t(height)};
  c.supportedTransforms = c.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  c.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}

uint64_t createSwapchain(const uint64_t* a) {
  VkSwapchainCreateInfoKHR info = *take<const VkSwapchainCreateInfoKHR*>(a[1]);
#ifdef __ANDROID__
  info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;  // not every version of Android knows the other one
#endif
  const auto old = info.oldSwapchain;
  return withSurface(reinterpret_cast<uint64_t>(info.surface), [&](const Shared& now) {
    info.surface = now->surface;
    info.oldSwapchain = onScreen(reinterpret_cast<uint64_t>(old)) == now ? old : VK_NULL_HANDLE;  // it has to be on the same surface
    const uint64_t changed[] = {a[0], number(&info), 0, a[3]};
    uint64_t result = callDriver(k_vkCreateSwapchainKHR, driver().functions[k_vkCreateSwapchainKHR], changed);
    if (reports()) fprintf(stderr, "monarch: %u pictures of %ux%d, format %d, mode %d, usage %x: Vulkan says %d\n", info.minImageCount, info.imageExtent.width, int(info.imageExtent.height), int(info.imageFormat), int(info.presentMode), info.imageUsage, int(int32_t(result)));
    if (int32_t(result) != VK_SUCCESS) return result;
    std::lock_guard lock(g_swapchainsBusy);
    g_swapchains[*take<uint64_t*>(a[3])] = now;
    return result;
  });
}

// Android says "suboptimal" for every picture that it has to turn. Programs would start over each time.
VkResult forProgram(VkResult result, bool lost) {
  if (lost && (result >= 0 || result == VK_ERROR_SURFACE_LOST_KHR)) return VK_ERROR_OUT_OF_DATE_KHR;
  return result == VK_SUBOPTIMAL_KHR ? VK_SUCCESS : result;
}

uint64_t acquire(uint32_t function, PFN_vkVoidFunction f, const uint64_t* a) {
  uint64_t swapchain = a[1], timeout = a[2];
  if (function == k_vkAcquireNextImage2KHR) {
    auto* info = take<const VkAcquireNextImageInfoKHR*>(a[1]);
    swapchain = reinterpret_cast<uint64_t>(info->swapchain);
    timeout = info->timeout;
  }
  auto s = onScreen(swapchain);
  if (s && s->lost()) {
    auto native = monarch_x11::screen().nativeWindow(std::chrono::nanoseconds(std::min(timeout, uint64_t(kForever.count()))));
    if (!native.number) return uint64_t(timeout ? VK_TIMEOUT : VK_NOT_READY);
#ifdef __ANDROID__
    ANativeWindow_release(static_cast<ANativeWindow*>(native.window));
#endif
    return uint64_t(VK_ERROR_OUT_OF_DATE_KHR);
  }
  auto result = VkResult(callDriver(function, f, a));
  return uint64_t(forProgram(result, result < 0 && s && s->lost()));
}

// How smooth the game is, twice a minute.
void countPicture() {
  using Clock = std::chrono::steady_clock;
  static std::mutex busy;
  static Clock::time_point since, last;
  static int count = 0;
  static Clock::duration longest{};
  std::lock_guard lock(busy);
  const auto now = Clock::now();
  if (last == Clock::time_point{} || now - last > std::chrono::seconds(5)) {  // it was loading or away
    since = last = now;
    count = 0;
    longest = {};
    return;
  }
  count++;
  longest = std::max(longest, now - last);
  last = now;
  const double seconds = std::chrono::duration<double>(now - since).count();
  if (seconds < 30) return;
  fprintf(stderr, "monarch: %.1f pictures a second, the longest took %.0f ms\n", count / seconds, std::chrono::duration<double, std::milli>(longest).count());
  since = now;
  count = 0;
  longest = {};
}

// The driver gets the call without a window too, because the program expects its semaphores to be used up.
uint64_t present(PFN_vkVoidFunction f, const uint64_t* a) {
  auto* info = take<const VkPresentInfoKHR*>(a[1]);
  auto result = VkResult(callDriver(k_vkQueuePresentKHR, f, a));
  if (result >= 0) countPicture();
  if (result >= 0 && driver().onFirstPicture) if (auto first = driver().onFirstPicture.exchange(nullptr)) first();
  bool anyLost = false;
  for (uint32_t i = 0; i < info->swapchainCount; i++) {
    auto s = onScreen(reinterpret_cast<uint64_t>(info->pSwapchains[i]));
    const bool lost = s && s->lost();
    anyLost |= lost;
    if (info->pResults) info->pResults[i] = forProgram(info->pResults[i], lost);
  }
  return uint64_t(forProgram(result, anyLost));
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
    if (ownScreen()) std::erase_if(all, [](auto& e) { return isOtherSurface(e.extensionName); });
    all.push_back({"VK_KHR_xlib_surface", 6});
    all.push_back({"VK_KHR_xcb_surface", 6});
  }
  if (!out) return *count = uint32_t(all.size()), VK_SUCCESS;
  *count = std::min(*count, uint32_t(all.size()));
  std::copy_n(all.begin(), *count, out);
  return *count < all.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

uint64_t callForScreen(uint32_t function, PFN_vkVoidFunction f, const uint64_t* a) {
  // Most functions have the surface as their second argument.
  auto direct = [&](size_t place) {
    return withSurface(a[place], [&](const Shared& now) {
      uint64_t changed[4];
      std::copy_n(a, 4, changed);
      changed[place] = handle(now);
      return callDriver(function, f, changed);
    });
  };
  auto* info = take<const VkPhysicalDeviceSurfaceInfo2KHR*>(a[1]);
  auto inStructure = [&] {
    return withSurface(reinterpret_cast<uint64_t>(info->surface), [&](const Shared& now) {
      VkPhysicalDeviceSurfaceInfo2KHR copy = *info;
      copy.surface = now ? now->surface : VK_NULL_HANDLE;
      const uint64_t changed[] = {a[0], number(&copy), a[2], a[3]};
      return callDriver(function, f, changed);
    });
  };
  switch (function) {
    case k_vkDestroySurfaceKHR: delete reinterpret_cast<Surface*>(a[1]); return 0;
    case k_vkGetPhysicalDeviceSurfaceSupportKHR: return direct(2);
    case k_vkGetPhysicalDeviceSurfaceFormatsKHR: case k_vkGetPhysicalDeviceSurfacePresentModesKHR:
    case k_vkGetPhysicalDevicePresentRectanglesKHR: case k_vkGetDeviceGroupSurfacePresentModesKHR: case k_vkGetPhysicalDeviceSurfaceCapabilities2EXT: return direct(1);
    case k_vkGetPhysicalDeviceSurfaceFormats2KHR: return inStructure();
    case k_vkGetPhysicalDeviceSurfaceCapabilitiesKHR: {
      uint64_t result = direct(1);
      if (!result) describe(a[1], *take<VkSurfaceCapabilitiesKHR*>(a[2]));
      return result;
    }
    case k_vkGetPhysicalDeviceSurfaceCapabilities2KHR: {
      uint64_t result = inStructure();
      if (!result) describe(reinterpret_cast<uint64_t>(info->surface), take<VkSurfaceCapabilities2KHR*>(a[2])->surfaceCapabilities);
      return result;
    }
    case k_vkCreateSwapchainKHR: return createSwapchain(a);
    case k_vkDestroySwapchainKHR: {
      callDriver(function, f, a);
      Shared last;  // is destroyed after the lock is free
      std::lock_guard lock(g_swapchainsBusy);
      if (auto node = g_swapchains.extract(a[1])) last = std::move(node.mapped());
      return 0;
    }
    case k_vkAcquireNextImageKHR: case k_vkAcquireNextImage2KHR: return acquire(function, f, a);
    case k_vkQueuePresentKHR: return present(f, a);
  }
  return callDriver(function, f, a);
}

// The graphics processor has stopped.
void onLost(uint32_t function) {
  static std::atomic<bool> told = false;
  if (told.exchange(true)) return;
  fprintf(stderr, "monarch: the graphics processor is lost, says %s\n", kNames[function]);
  reportMarkers(kNames);
  if (auto f = driver().onLost.load()) f();
}
bool tellsOfLoss(uint32_t function) {
  switch (function) {
    case k_vkQueueSubmit: case k_vkQueueSubmit2: case k_vkQueueSubmit2KHR: case k_vkQueuePresentKHR: case k_vkQueueWaitIdle: case k_vkDeviceWaitIdle: case k_vkWaitForFences: case k_vkGetFenceStatus:
    case k_vkWaitSemaphores: case k_vkWaitSemaphoresKHR: case k_vkGetEventStatus: case k_vkGetQueryPoolResults: case k_vkAcquireNextImageKHR: case k_vkAcquireNextImage2KHR: return true;
  }
  return false;
}

const char* nameNow() { return t_function < kCommands ? kNames[t_function] : nullptr; }

uint64_t onCall(uint32_t function, const uint64_t* a) {
  auto* outer = std::exchange(t_arguments, a);
  const uint32_t before = std::exchange(t_function, function);
  uint64_t result;
  switch (function) {
    case k_vkCreateInstance: result = createInstance(a); break;
    case k_vkGetInstanceProcAddr: case k_vkGetDeviceProcAddr: result = findFunction(function, a); break;
    case k_vkCreateDevice: result = createDevice(a); break;
    case k_vkCreateShaderModule: result = createShader(a); break;
    case k_vkCreateDebugUtilsMessengerEXT: result = createWithCallback<VkDebugUtilsMessengerCreateInfoEXT>(function, a); break;
    case k_vkCreateDebugReportCallbackEXT: result = createWithCallback<VkDebugReportCallbackCreateInfoEXT>(function, a); break;
    case kXlibSurface: case kXcbSurface: result = createSurface(a); break;
    case kXlibSupport: case kXcbSupport: result = canPresent(a); break;
    case k_vkEnumerateInstanceExtensionProperties: result = listExtensions(a); break;
    default:
      PFN_vkVoidFunction f = function < kCommands ? driver().functions[function].load(std::memory_order_relaxed) : nullptr;
      if (!f) fail("the driver does not have Vulkan function", function);
      const uint32_t marker = beginMarker(function, a);
      if (!callForTextures(function, a, result) && !callForPipelines(function, a, result)) result = ownScreen() ? callForScreen(function, f, a) : callDriver(function, f, a);
      if (marker) endMarker(marker, a);
      if (int32_t(result) == VK_ERROR_DEVICE_LOST && tellsOfLoss(function)) onLost(function);
  }
  if (reports()) reportError(function, result);
  t_arguments = outer;
  t_function = before;
  return result;
}

}  // namespace

PFN_vkVoidFunction monarch_vulkan::driverFunction(uint32_t number) {
  PFN_vkVoidFunction f = driver().functions[number].load(std::memory_order_relaxed);
  if (!f) fail("the driver does not have Vulkan function", number);
  return f;
}
const char* monarch_vulkan::callNow() { return nameNow(); }

namespace {

const bool g_registered = (g_bridges[kVulkanBridge] = onCall, true);

}  // namespace
