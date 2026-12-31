// Runs formats.comp.hlsl on an image of 8-bit and one of 16-bit numbers and checks every pixel.
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "formats.h"

#define FUNCTIONS(X) \
  X(CreateDevice) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceMemoryProperties) X(GetDeviceQueue) X(CreateBuffer) X(CreateBufferView) X(CreateImage) \
  X(GetBufferMemoryRequirements) X(GetImageMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(BindImageMemory) X(MapMemory) X(CreateImageView) \
  X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) X(CreateComputePipelines) X(CreateDescriptorPool) X(AllocateDescriptorSets) \
  X(UpdateDescriptorSets) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdBindPipeline) \
  X(CmdBindDescriptorSets) X(CmdDispatch) X(CmdCopyImageToBuffer) X(QueueSubmit) X(DeviceWaitIdle)
#define X(n) static PFN_vk##n vk##n;
FUNCTIONS(X)
#undef X

#define CHECK(call) do { VkResult r = call; if (r) { printf("%s: %d\n", #call, r); exit(1); } } while (0)
enum { SIZE = 16, PIXELS = SIZE * SIZE };

static VkDevice device;
static VkPhysicalDeviceMemoryProperties memories;

static VkDeviceMemory allocate(VkMemoryRequirements need, VkMemoryPropertyFlags flags) {
  uint32_t type = 0;
  while (!(need.memoryTypeBits >> type & 1) || (memories.memoryTypes[type].propertyFlags & flags) != flags) type++;
  VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = type};
  VkDeviceMemory memory;
  CHECK(vkAllocateMemory(device, &info, NULL, &memory));
  return memory;
}
static VkBuffer makeBuffer(VkBufferUsageFlags usage, void** mapped) {
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = PIXELS * 4, .usage = usage};
  VkBuffer buffer;
  CHECK(vkCreateBuffer(device, &info, NULL, &buffer));
  VkMemoryRequirements need;
  vkGetBufferMemoryRequirements(device, buffer, &need);
  VkDeviceMemory memory = allocate(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  CHECK(vkBindBufferMemory(device, buffer, memory, 0));
  CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped));
  return buffer;
}
static VkImage makeImage(VkFormat format, VkImageView* view) {
  VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {SIZE, SIZE, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  VkImage image;
  CHECK(vkCreateImage(device, &info, NULL, &image));
  VkMemoryRequirements need;
  vkGetImageMemoryRequirements(device, image, &need);
  CHECK(vkBindImageMemory(device, image, allocate(need, 0), 0));
  VkImageViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  CHECK(vkCreateImageView(device, &viewInfo, NULL, view));
  return image;
}

int main(void) {
  void* library = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!library) return 1;
  PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
  VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  CHECK(((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&instanceInfo, NULL, &instance));
#define X(n) vk##n = (PFN_vk##n)get(instance, "vk" #n);
  FUNCTIONS(X)
#undef X
  VkPhysicalDevice gpu;
  uint32_t count = 1;
  vkEnumeratePhysicalDevices(instance, &count, &gpu);
  vkGetPhysicalDeviceMemoryProperties(gpu, &memories);
  float priority = 1;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo};  // asks for nothing
  CHECK(vkCreateDevice(gpu, &deviceInfo, NULL, &device));
  VkQueue queue;
  vkGetDeviceQueue(device, 0, 0, &queue);

  VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof shader_formats, .pCode = shader_formats};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &moduleInfo, NULL, &module));
  VkDescriptorSetLayoutBinding bindings[] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bindings};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &setInfo, NULL, &setLayout));
  VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &setLayout};
  VkPipelineLayout layout;
  CHECK(vkCreatePipelineLayout(device, &layoutInfo, NULL, &layout));
  VkComputePipelineCreateInfo pipelineInfo = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"}, .layout = layout};
  VkPipeline pipeline;
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &pipeline));
  VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}};
  VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes};
  VkDescriptorPool descriptors;
  CHECK(vkCreateDescriptorPool(device, &poolInfo, NULL, &descriptors));
  VkDescriptorSetAllocateInfo setAllocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = descriptors, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
  VkDescriptorSet set;
  CHECK(vkAllocateDescriptorSets(device, &setAllocate, &set));

  int8_t* in;
  uint8_t* colours;
  uint16_t* depths;
  VkBuffer source = makeBuffer(VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, (void**)&in), out = makeBuffer(VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void**)&colours),
           out2 = makeBuffer(VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void**)&depths);
  for (int i = 0; i < PIXELS * 4; i++) in[i] = (int8_t)(i * 37 % 255 - 127);
  VkBufferViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = source, .format = VK_FORMAT_R8G8B8A8_SNORM, .range = VK_WHOLE_SIZE};
  VkBufferView view;
  CHECK(vkCreateBufferView(device, &viewInfo, NULL, &view));
  VkImage images[2];
  VkImageView views[2];
  images[0] = makeImage(VK_FORMAT_R8G8B8A8_UNORM, &views[0]);
  images[1] = makeImage(VK_FORMAT_R16_SFLOAT, &views[1]);
  VkDescriptorImageInfo uses[] = {{VK_NULL_HANDLE, views[0], VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, views[1], VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet writes[] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &view},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &uses[0]},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &uses[1]}};
  vkUpdateDescriptorSets(device, 3, writes, 0, NULL);

  VkCommandPoolCreateInfo commandsInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool pool;
  CHECK(vkCreateCommandPool(device, &commandsInfo, NULL, &pool));
  VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  VkCommandBuffer c;
  CHECK(vkAllocateCommandBuffers(device, &allocateInfo, &c));
  VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  CHECK(vkBeginCommandBuffer(c, &begin));
  for (int step = 0; step < 2; step++) {
    VkImageMemoryBarrier barriers[2];
    for (int i = 0; i < 2; i++)
      barriers[i] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
          .oldLayout = step ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = images[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 2, barriers);
    if (step) break;
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(c, SIZE, SIZE, 1);
  }
  VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {SIZE, SIZE, 1}};
  vkCmdCopyImageToBuffer(c, images[0], VK_IMAGE_LAYOUT_GENERAL, out, 1, &region);
  vkCmdCopyImageToBuffer(c, images[1], VK_IMAGE_LAYOUT_GENERAL, out2, 1, &region);
  CHECK(vkEndCommandBuffer(c));
  VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c};
  CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
  CHECK(vkDeviceWaitIdle(device));

  int wrong = 0;
  for (int i = 0; i < PIXELS * 4; i++) wrong += fabsf((in[i] / 127.0f * 0.5f + 0.5f) * 255 - colours[i]) > 0.51f;
  for (int i = 0; i < PIXELS; i++) {
    const uint16_t h = depths[i];
    const float v = (((h >> 10) & 31) ? ldexpf((float)((h & 1023) | 1024), ((h >> 10) & 31) - 25) : ldexpf((float)(h & 1023), -24)) * (h >> 15 ? -1 : 1);
    wrong += fabsf(v - in[i * 4] / 127.0f) > 0.001f;
  }
  printf("%d of %d numbers are wrong\n", wrong, PIXELS * 5);
  return wrong != 0;
}
