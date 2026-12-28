// The x86-64 half of the Vulkan bridge: a libvulkan.so.1 for the program. It is
// recompiled like every other library. Its functions leave for the ARM64 driver
// through a system call number that Linux does not have (runtime/internal.h).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <vulkan/vulkan_core.h>

#define EXPORT __attribute__((visibility("default")))
typedef void (*Function)(void);

static inline uint64_t native(uint32_t function, const uint64_t* arguments) {
  uint64_t result = 0x4d010000u | function;
  __asm__ volatile("syscall" : "+a"(result) : "D"(arguments) : "rcx", "r11", "memory");
  return result;
}
static inline uint64_t bits(float v) {
  uint32_t i;
  memcpy(&i, &v, 4);
  return i;
}

#include "commands.guest.inc"

// Windows. The host draws into them over a connection of its own, so it only needs their number.
enum { XLIB_SURFACE = COMMANDS, XCB_SURFACE, XLIB_SUPPORT, XCB_SUPPORT, ALL };
typedef struct { VkStructureType type; const void* next; VkFlags flags; void* display; unsigned long window; } XlibSurface;
typedef struct { VkStructureType type; const void* next; VkFlags flags; void* connection; uint32_t window; } XcbSurface;

EXPORT VkResult vkCreateXlibSurfaceKHR(VkInstance instance, const XlibSurface* info, const VkAllocationCallbacks* allocator, VkSurfaceKHR* surface) {
  (void)allocator;
  return (VkResult)native(XLIB_SURFACE, (uint64_t[]){(uint64_t)instance, info->window, (uint64_t)surface});
}
EXPORT VkResult vkCreateXcbSurfaceKHR(VkInstance instance, const XcbSurface* info, const VkAllocationCallbacks* allocator, VkSurfaceKHR* surface) {
  (void)allocator;
  return (VkResult)native(XCB_SURFACE, (uint64_t[]){(uint64_t)instance, info->window, (uint64_t)surface});
}
EXPORT VkBool32 vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice device, uint32_t family, void* display, unsigned long visual) {
  (void)display;
  return (VkBool32)native(XLIB_SUPPORT, (uint64_t[]){(uint64_t)device, family, visual});
}
EXPORT VkBool32 vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice device, uint32_t family, void* connection, uint32_t visual) {
  (void)connection;
  return (VkBool32)native(XCB_SUPPORT, (uint64_t[]){(uint64_t)device, family, visual});
}

static const Function windowFunctions[] = {(Function)vkCreateXlibSurfaceKHR, (Function)vkCreateXcbSurfaceKHR, (Function)vkGetPhysicalDeviceXlibPresentationSupportKHR, (Function)vkGetPhysicalDeviceXcbPresentationSupportKHR};
_Static_assert(ALL - COMMANDS == sizeof windowFunctions / sizeof *windowFunctions, "one number per function");

// The program may only get functions of this library, never one of the driver.
static PFN_vkVoidFunction find(uint32_t finder, uint64_t object, const char* name) {
  uint64_t i = native(finder, (uint64_t[]){object, (uint64_t)name, CHECK_NUMBER});
  return i < COMMANDS ? functions[i] : i < ALL ? windowFunctions[i - COMMANDS] : NULL;
}
EXPORT PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char* name) { return find(NUMBER_vkGetInstanceProcAddr, (uint64_t)instance, name); }
EXPORT PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char* name) { return find(NUMBER_vkGetDeviceProcAddr, (uint64_t)device, name); }
