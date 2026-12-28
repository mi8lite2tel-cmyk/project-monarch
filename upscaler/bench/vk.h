// The little Vulkan the bench needs. Errors end the program: there is nothing to recover.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

[[noreturn]] void fail(const std::string& what);
#define VK_CHECK(call) \
  do {                 \
    if ((call) != VK_SUCCESS) fail(#call); \
  } while (0)

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkExtent2D size{};
};

struct Buffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  void* data = nullptr;
};

class Gpu {
 public:
  explicit Gpu(bool validate);
  ~Gpu();
  Gpu(const Gpu&) = delete;
  Gpu& operator=(const Gpu&) = delete;

  Image image(VkFormat format, VkExtent2D size);
  Buffer buffer(VkDeviceSize size, VkBufferUsageFlags usage);
  VkCommandBuffer begin();
  void submit_and_wait();
  // Time between two consecutive stamps of the last submission, in milliseconds.
  void stamp(uint32_t index);
  VkQueryPool queries() const { return queries_; }
  double elapsed_ms(uint32_t first, uint32_t second);

  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
  VkPhysicalDeviceProperties props{};
  int validation_messages = 0;

 private:
  VkDeviceMemory allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags flags);
  VkQueue queue_ = VK_NULL_HANDLE;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
  VkQueryPool queries_ = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
  std::vector<Image> images_;
  std::vector<Buffer> buffers_;
};

struct Slot {
  VkDescriptorType type;
  VkImageView view = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  VkBuffer buffer = VK_NULL_HANDLE;
};

// A compute shader with everything in descriptor set 0 and images in the GENERAL layout.
class Kernel {
 public:
  Kernel(Gpu& gpu, const std::vector<uint32_t>& spirv, const std::vector<VkDescriptorType>& types);
  ~Kernel();
  Kernel(const Kernel&) = delete;
  Kernel& operator=(const Kernel&) = delete;
  // Call at most once per submission for each `variant`.
  void run(const std::vector<Slot>& slots, VkExtent2D size, int variant = 0);

 private:
  Gpu& gpu_;
  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipeline_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSet sets_[2]{};
};

std::vector<uint32_t> read_spirv(const std::string& path);
void full_barrier(VkCommandBuffer cmd);
void move_image(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to);
