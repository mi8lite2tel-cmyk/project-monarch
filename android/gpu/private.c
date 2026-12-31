// Turnip is made for the inside of Android and asks libraries that Android keeps from apps. It gets these
// answers instead. What it wants from them, Monarch does not need: bridge/vulkan/own_driver_android.cpp
// makes the memory of the pictures itself.
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/system_properties.h>

#pragma weak property_get
#pragma weak atrace_init
#pragma weak atrace_get_enabled_tags
#pragma weak atrace_begin_body
#pragma weak atrace_end_body
#pragma weak hw_get_module
#pragma weak sync_wait
#pragma weak AHardwareBuffer_getNativeHandle  // weak, because Mesa builds stand-ins of the same names

struct hw_module_t;
struct AHardwareBuffer;

// libcutils: settings of Mesa, for example `setprop debug.mesa.tu.debug sysmem`, and marks for profilers.
int property_get(const char* key, char* value, const char* otherwise) {
  const int length = __system_property_get(key, value);
  if (length > 0 || !otherwise) return length > 0 ? length : 0;
  return (int)strlen(strcpy(value, otherwise));
}
void atrace_init(void) {}
uint64_t atrace_get_enabled_tags(void) { return 0; }
void atrace_begin_body(const char* name) { (void)name; }
void atrace_end_body(void) {}

// libhardware: how the manufacturer keeps pictures in memory.
int hw_get_module(const char* id, const struct hw_module_t** module) { return (void)id, *module = 0, -ENOENT; }
// Only for memory that comes as an AHardwareBuffer. The bridge does not pass on the extension for it.
const void* AHardwareBuffer_getNativeHandle(const struct AHardwareBuffer* b) { return (void)b, (const void*)0; }
// libsync has it, but only sync_merge is promised to apps. 0 once the sync file has happened.
int sync_wait(int fd, int milliseconds) {
  struct pollfd p = {fd, POLLIN, 0};
  int n;
  while ((n = poll(&p, 1, milliseconds)) < 0 && (errno == EINTR || errno == EAGAIN)) {}
  if (n > 0 && !(p.revents & (POLLERR | POLLNVAL))) return 0;
  if (n >= 0) errno = n ? EINVAL : ETIME;
  return -1;
}
