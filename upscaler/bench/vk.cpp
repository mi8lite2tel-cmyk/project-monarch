#include "vk.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

void fail(const std::string& what) {
  std::fprintf(stderr, "error: %s\n", what.c_str());
  std::exit(1);
}

namespace {

VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT,
                                          const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
  if (++*static_cast<int*>(user) <= 10) std::fprintf(stderr, "validation: %s\n", data->pMessage);
  return VK_FALSE;
}

constexpr uint32_t kQueries = 32;

}  // namespace

Gpu::Gpu(bool validate) {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion = VK_API_VERSION_1_1;
#ifdef MONARCH_BENCH_ASR
  app.apiVersion = VK_API_VERSION_1_2;
#endif
  const char* layer = "VK_LAYER_KHRONOS_validation";
  const char* extension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
  VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ii.pApplicationInfo = &app;
  VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
  mi.messageSeverity =
      VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
  mi.pfnUserCallback = on_message;
  mi.pUserData = &validation_messages;
  VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
  VkValidationFeaturesEXT features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, nullptr, 1, &sync, 0, nullptr};
  if (validate) {
    ii.enabledLayerCount = ii.enabledExtensionCount = 1;
    ii.ppEnabledLayerNames = &layer;
    ii.ppEnabledExtensionNames = &extension;
    ii.pNext = &features;
  }
  VK_CHECK(vkCreateInstance(&ii, nullptr, &instance));
  if (validate) {
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    VK_CHECK(create(instance, &mi, nullptr, &messenger_));
  }

  uint32_t count = 1;
  const VkResult found = vkEnumeratePhysicalDevices(instance, &count, &physical);
  if ((found != VK_SUCCESS && found != VK_INCOMPLETE) || !count) fail("no Vulkan device");
  vkGetPhysicalDeviceProperties(physical, &props);
  uint32_t families = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
  std::vector<VkQueueFamilyProperties> family(families);
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, family.data());
  uint32_t chosen = 0;
  const VkQueueFlags wanted = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
  while (chosen < families && (family[chosen].queueFlags & wanted) != wanted) ++chosen;
  if (chosen == families) fail("no queue for graphics and compute");

  const float priority = 1.0f;
  VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, chosen, 1, &priority};
  VkPhysicalDeviceFeatures have{}, use{};
  vkGetPhysicalDeviceFeatures(physical, &have);
  use.shaderImageGatherExtended = have.shaderImageGatherExtended;  // for the SGSR 2 shaders
  use.shaderStorageImageExtendedFormats = have.shaderStorageImageExtendedFormats;
  VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
#ifdef MONARCH_BENCH_ASR
  // Arm ASR picks its shaders by what the device can do, so everything they may use is turned on.
  VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &have11};
  VkPhysicalDeviceFeatures2 have2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have12};
  vkGetPhysicalDeviceFeatures2(physical, &have2);
  use = have2.features;
  di.pNext = &have12;
#endif
  di.queueCreateInfoCount = 1;
  di.pQueueCreateInfos = &qi;
  di.pEnabledFeatures = &use;
  VK_CHECK(vkCreateDevice(physical, &di, nullptr, &device));
  vkGetDeviceQueue(device, chosen, 0, &queue_);

  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                             VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, chosen};
  VK_CHECK(vkCreateCommandPool(device, &pi, nullptr, &pool_));
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool_,
                                 VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  VK_CHECK(vkAllocateCommandBuffers(device, &ai, &cmd));
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VK_CHECK(vkCreateFence(device, &fi, nullptr, &fence_));
  VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
  qp.queryCount = kQueries;
  VK_CHECK(vkCreateQueryPool(device, &qp, nullptr, &queries_));
  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VK_CHECK(vkCreateSampler(device, &si, nullptr, &nearest));
  si.magFilter = si.minFilter = VK_FILTER_LINEAR;
  VK_CHECK(vkCreateSampler(device, &si, nullptr, &linear));
}

Gpu::~Gpu() {
  vkDeviceWaitIdle(device);
  for (Image& i : images_) {
    vkDestroyImageView(device, i.view, nullptr);
    vkDestroyImage(device, i.image, nullptr);
    vkFreeMemory(device, i.memory, nullptr);
  }
  for (Buffer& b : buffers_) {
    vkDestroyBuffer(device, b.buffer, nullptr);
    vkFreeMemory(device, b.memory, nullptr);
  }
  vkDestroySampler(device, linear, nullptr);
  vkDestroySampler(device, nearest, nullptr);
  vkDestroyQueryPool(device, queries_, nullptr);
  vkDestroyFence(device, fence_, nullptr);
  vkDestroyCommandPool(device, pool_, nullptr);
  vkDestroyDevice(device, nullptr);
  if (messenger_) {
    reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"))(instance, messenger_, nullptr);
  }
  vkDestroyInstance(instance, nullptr);
}

VkDeviceMemory Gpu::allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags flags) {
  VkPhysicalDeviceMemoryProperties mem;
  vkGetPhysicalDeviceMemoryProperties(physical, &mem);
  for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
    if (!(req.memoryTypeBits & (1u << i)) || (mem.memoryTypes[i].propertyFlags & flags) != flags) continue;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, i};
    VkDeviceMemory out;
    VK_CHECK(vkAllocateMemory(device, &ai, nullptr, &out));
    return out;
  }
  fail("no suitable memory type");
}

Image Gpu::image(VkFormat format, VkExtent2D size) {
  VkFormatProperties support;
  vkGetPhysicalDeviceFormatProperties(physical, format, &support);
  Image out;
  out.size = size;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = format;
  ci.extent = {size.width, size.height, 1};
  ci.mipLevels = ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (support.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
    ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  }
  VK_CHECK(vkCreateImage(device, &ci, nullptr, &out.image));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(device, out.image, &req);
  out.memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VK_CHECK(vkBindImageMemory(device, out.image, out.memory, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = out.image;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = format;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VK_CHECK(vkCreateImageView(device, &vi, nullptr, &out.view));

  begin();
  move_image(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  const VkClearColorValue zero{};
  const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
  submit_and_wait();
  images_.push_back(out);
  return out;
}

Buffer Gpu::buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
  Buffer out;
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  VK_CHECK(vkCreateBuffer(device, &ci, nullptr, &out.buffer));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(device, out.buffer, &req);
  out.memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VK_CHECK(vkBindBufferMemory(device, out.buffer, out.memory, 0));
  VK_CHECK(vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.data));
  buffers_.push_back(out);
  return out;
}

VkCommandBuffer Gpu::begin() {
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                              VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
  VK_CHECK(vkBeginCommandBuffer(cmd, &bi));
  vkCmdResetQueryPool(cmd, queries_, 0, kQueries);
  return cmd;
}

void Gpu::submit_and_wait() {
  VK_CHECK(vkEndCommandBuffer(cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  VK_CHECK(vkQueueSubmit(queue_, 1, &si, fence_));
  VK_CHECK(vkWaitForFences(device, 1, &fence_, VK_TRUE, UINT64_MAX));
  VK_CHECK(vkResetFences(device, 1, &fence_));
}

void Gpu::stamp(uint32_t index) { vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, index); }

double Gpu::elapsed_ms(uint32_t first, uint32_t second) {
  uint64_t t[2];
  const uint32_t index[2] = {first, second};
  for (int i = 0; i < 2; ++i) {
    VK_CHECK(vkGetQueryPoolResults(device, queries_, index[i], 1, sizeof(uint64_t), &t[i], sizeof(uint64_t),
                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
  }
  return static_cast<double>(t[1] - t[0]) * props.limits.timestampPeriod * 1e-6;
}

Kernel::Kernel(Gpu& gpu, const std::vector<uint32_t>& spirv, const std::vector<VkDescriptorType>& types) : gpu_(gpu) {
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  std::vector<VkDescriptorPoolSize> sizes;
  for (uint32_t i = 0; i < types.size(); ++i) {
    bindings.push_back({i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    sizes.push_back({types[i], 2});
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = static_cast<uint32_t>(bindings.size());
  li.pBindings = bindings.data();
  VK_CHECK(vkCreateDescriptorSetLayout(gpu.device, &li, nullptr, &set_layout_));
  VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pi.setLayoutCount = 1;
  pi.pSetLayouts = &set_layout_;
  VK_CHECK(vkCreatePipelineLayout(gpu.device, &pi, nullptr, &layout_));
  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spirv.size() * 4, spirv.data()};
  VkShaderModule module;
  VK_CHECK(vkCreateShaderModule(gpu.device, &mi, nullptr, &module));
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module,
              "main", nullptr};
  ci.layout = layout_;
  VK_CHECK(vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline_));
  vkDestroyShaderModule(gpu.device, module, nullptr);
  VkDescriptorPoolCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  di.maxSets = 2;
  di.poolSizeCount = static_cast<uint32_t>(sizes.size());
  di.pPoolSizes = sizes.data();
  VK_CHECK(vkCreateDescriptorPool(gpu.device, &di, nullptr, &pool_));
  const VkDescriptorSetLayout layouts[2] = {set_layout_, set_layout_};
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool_, 2, layouts};
  VK_CHECK(vkAllocateDescriptorSets(gpu.device, &ai, sets_));
}

Kernel::~Kernel() {
  vkDestroyDescriptorPool(gpu_.device, pool_, nullptr);
  vkDestroyPipeline(gpu_.device, pipeline_, nullptr);
  vkDestroyPipelineLayout(gpu_.device, layout_, nullptr);
  vkDestroyDescriptorSetLayout(gpu_.device, set_layout_, nullptr);
}

void Kernel::run(const std::vector<Slot>& slots, VkExtent2D size, int variant) {
  std::vector<VkDescriptorImageInfo> images(slots.size());
  std::vector<VkDescriptorBufferInfo> buffers(slots.size());
  std::vector<VkWriteDescriptorSet> writes(slots.size());
  for (uint32_t i = 0; i < slots.size(); ++i) {
    images[i] = {slots[i].sampler, slots[i].view, VK_IMAGE_LAYOUT_GENERAL};
    buffers[i] = {slots[i].buffer, 0, VK_WHOLE_SIZE};
    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[variant], i, 0, 1, slots[i].type, &images[i],
                 &buffers[i], nullptr};
  }
  vkUpdateDescriptorSets(gpu_.device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
  vkCmdBindPipeline(gpu_.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
  vkCmdBindDescriptorSets(gpu_.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &sets_[variant], 0, nullptr);
  vkCmdDispatch(gpu_.cmd, (size.width + 7) / 8, (size.height + 7) / 8, 1);
  full_barrier(gpu_.cmd);
}

std::vector<uint32_t> read_spirv(const std::string& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) fail("cannot open " + path);
  std::vector<uint32_t> code(static_cast<size_t>(in.tellg()) / 4);
  in.seekg(0);
  in.read(reinterpret_cast<char*>(code.data()), static_cast<std::streamsize>(code.size() * 4));
  return code;
}

void full_barrier(VkCommandBuffer cmd) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0,
                       nullptr, 0, nullptr);
}

void move_image(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, VK_QUEUE_FAMILY_IGNORED,
                         VK_QUEUE_FAMILY_IGNORED, image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &b);
}
