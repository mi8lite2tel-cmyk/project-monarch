// What the graphics processor was at when it stopped. A driver only says VK_ERROR_DEVICE_LOST, some time
// later. So each command buffer leaves two numbers in memory that the processor of the phone can read: the
// command that has begun, and the last one that has ended (VK_AMD_buffer_marker). Between the two lies the
// one that did not end. It costs time, and is therefore only there for the driver that the app brings along.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

#include "driver.h"

namespace monarch_vulkan {
namespace {

constexpr uint32_t kBuffers = 4096;  // command buffers
constexpr char kExtension[] = "VK_AMD_buffer_marker";

struct Commands {
  uint32_t slot = 0;
  uint64_t graphics = 0, compute = 0;  // pipelines
  std::vector<std::pair<uint32_t, uint64_t>> all;  // function, pipeline
};

std::atomic<bool> g_on = false;
std::mutex g_busy;
std::unordered_map<uint64_t, Commands> g_commands;
uint32_t g_slots = 0;
VkBuffer g_buffer;
volatile uint32_t* g_numbers;

bool isDraw(uint32_t f) {
  switch (f) {
    case k_vkCmdDraw: case k_vkCmdDrawIndexed: case k_vkCmdDrawIndirect: case k_vkCmdDrawIndexedIndirect: case k_vkCmdDrawIndirectCount: case k_vkCmdDrawIndexedIndirectCount: return true;
  }
  return false;
}
bool isDispatch(uint32_t f) { return f == k_vkCmdDispatch || f == k_vkCmdDispatchIndirect; }
bool isOther(uint32_t f) {
  switch (f) {
    case k_vkCmdCopyBuffer: case k_vkCmdCopyImage: case k_vkCmdCopyBufferToImage: case k_vkCmdCopyImageToBuffer: case k_vkCmdBlitImage: case k_vkCmdResolveImage: case k_vkCmdClearColorImage:
    case k_vkCmdClearDepthStencilImage: case k_vkCmdFillBuffer: case k_vkCmdUpdateBuffer: case k_vkCmdBeginRenderPass: case k_vkCmdEndRenderPass: case k_vkCmdCopyQueryPoolResults: case k_vkCmdExecuteCommands: return true;
  }
  return false;
}

void write(uint64_t c, VkPipelineStageFlagBits when, uint32_t place, uint32_t n) {
  VK(vkCmdWriteBufferMarkerAMD)(reinterpret_cast<VkCommandBuffer>(c), when, g_buffer, place * 4, n);
}

}  // namespace

bool wantMarkers(const std::vector<VkExtensionProperties>& offered, std::vector<const char*>& extensions) {
  if (std::none_of(offered.begin(), offered.end(), [](auto& e) { return !strcmp(e.extensionName, kExtension); })) return false;
  if (std::none_of(extensions.begin(), extensions.end(), [](auto* e) { return !strcmp(e, kExtension); })) extensions.push_back(kExtension);
  return true;
}

void startMarkers(VkPhysicalDevice physical, VkDevice device) {
  if (g_on) return;  // for the first device only
  const VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kBuffers * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  VkMemoryRequirements need;
  VkPhysicalDeviceMemoryProperties has;
  if (VK(vkCreateBuffer)(device, &info, nullptr, &g_buffer)) return;
  VK(vkGetBufferMemoryRequirements)(device, g_buffer, &need);
  VK(vkGetPhysicalDeviceMemoryProperties)(physical, &has);
  constexpr VkMemoryPropertyFlags kWant = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  uint32_t type = 0;
  while (type < has.memoryTypeCount && (!(need.memoryTypeBits >> type & 1) || (has.memoryTypes[type].propertyFlags & kWant) != kWant)) type++;
  const VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, type};
  VkDeviceMemory memory;
  void* at;
  if (type == has.memoryTypeCount || VK(vkAllocateMemory)(device, &allocate, nullptr, &memory) || VK(vkBindBufferMemory)(device, g_buffer, memory, 0) || VK(vkMapMemory)(device, memory, 0, VK_WHOLE_SIZE, 0, &at)) return;
  memset(at, 0, kBuffers * 8);
  g_numbers = static_cast<volatile uint32_t*>(at);
  g_on = true;
}

uint32_t beginMarker(uint32_t function, const uint64_t* a) {
  if (!g_on.load(std::memory_order_relaxed)) return 0;
  const bool draw = isDraw(function), dispatch = isDispatch(function);
  if (!draw && !dispatch && !isOther(function) && function != k_vkBeginCommandBuffer && function != k_vkCmdBindPipeline) return 0;
  uint32_t slot, n;
  {
    std::lock_guard lock(g_busy);
    Commands& c = g_commands[a[0]];
    if (function == k_vkCmdBindPipeline) return (uint32_t(a[1]) == VK_PIPELINE_BIND_POINT_COMPUTE ? c.compute : c.graphics) = a[2], 0;
    if (function == k_vkBeginCommandBuffer) {
      if (!c.slot) c.slot = ++g_slots;
      if (c.slot < kBuffers) {
        g_numbers[c.slot * 2] = 0;
        g_numbers[c.slot * 2 + 1] = 0;
      }
      c.all.clear();
      return c.graphics = c.compute = 0, 0;
    }
    if (!c.slot || c.slot >= kBuffers) return 0;
    c.all.emplace_back(function, draw ? c.graphics : dispatch ? c.compute : 0);
    slot = c.slot;
    n = uint32_t(c.all.size());
  }
  write(a[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, slot * 2, n);
  return draw ? 0 : slot;  // draws end with their pass: a number behind each would slow all of them down
}

void endMarker(uint32_t slot, const uint64_t* a) {
  uint32_t n;
  {
    std::lock_guard lock(g_busy);
    n = uint32_t(g_commands[a[0]].all.size());
  }
  write(a[0], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, slot * 2 + 1, n);
}

void reportMarkers(const char* const* names) {
  if (!g_on) return fprintf(stderr, "monarch: the driver has no markers, so nobody knows at which command\n"), void();
  std::lock_guard lock(g_busy);
  int lines = 0;
  for (auto& [handle, c] : g_commands) {
    if (!c.slot || c.slot >= kBuffers || c.all.empty()) continue;
    const uint32_t size = uint32_t(c.all.size()), begun = std::min(uint32_t(g_numbers[c.slot * 2]), size), ended = std::min(uint32_t(g_numbers[c.slot * 2 + 1]), size);
    if (!begun || begun <= ended || ++lines > 12) continue;
    std::string what;
    // Those before may have left something behind that the next one stumbles over.
    for (uint32_t n = begun > 24 ? begun - 24 : 0; n < std::min(size, begun + 4); n++) {
      if (n == ended) what += " [ended]";
      if (n == begun) what += " [begun]";
      what += std::string(" ") + (names[c.all[n].first] + 5);  // without vkCmd
      if (c.all[n].second) what += "(" + pipelineName(c.all[n].second) + ")";
    }
    fprintf(stderr, "monarch: command buffer %u: %u commands, %u have ended, %u have begun:%s\n", c.slot, size, ended, begun, what.c_str());
  }
  if (!lines) fprintf(stderr, "monarch: no command had begun without ending\n");
}

}  // namespace monarch_vulkan
