// Loads textures in every BC format the way games do and writes down what a shader
// reads from them. The blocks are random, so every kind of block comes up.
// textures <file>: writes the pixels. textures <file> <file>: compares two such files.
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "textures.h"

#define FUNCTIONS(X) \
  X(CreateDevice) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceFormatProperties) \
  X(GetPhysicalDeviceImageFormatProperties) X(GetPhysicalDeviceMemoryProperties) X(GetDeviceQueue) X(CreateBuffer) X(CreateImage) \
  X(GetBufferMemoryRequirements) X(GetImageMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(BindImageMemory) X(MapMemory) X(UnmapMemory) \
  X(CreateImageView) X(CreateSampler) X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) X(CreateComputePipelines) \
  X(CreateDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) \
  X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) X(CmdExecuteCommands) \
  X(CmdCopyBufferToImage) X(CmdCopyImage) X(QueueSubmit) X(DeviceWaitIdle) X(ResetCommandPool) X(DestroyImage) X(DestroyImageView) X(DestroyDevice) \
  X(DestroyInstance)
#define X(n) static PFN_vk##n vk##n;
FUNCTIONS(X)
#undef X

#define CHECK(call) do { VkResult r = call; if (r) { printf("%s: %d\n", #call, r); exit(1); } } while (0)
enum { WIDTH = 61, HEIGHT = 35, LEVELS = 3, LAYERS = 2, SPACE = 1 << 20, OFFSET = 4096, FORMATS = VK_FORMAT_BC7_SRGB_BLOCK - VK_FORMAT_BC1_RGB_UNORM_BLOCK + 1 };

static uint32_t pixelsOf(void) {
  uint32_t n = 0;
  for (int l = 0; l < LEVELS; l++) n += (WIDTH >> l) * (HEIGHT >> l) * LAYERS;
  return n;
}

// BC6 and BC7 are defined to the bit. In the others the colours in between are not, and Mesa's
// driver computes them with a small error. sRGB numbers go through its own approximation as well.
static float allowed(VkFormat f) {
  if (f == VK_FORMAT_BC7_SRGB_BLOCK) return 0.002f;
  if (f >= VK_FORMAT_BC6H_UFLOAT_BLOCK) return 0;
  if (f == VK_FORMAT_BC4_SNORM_BLOCK || f == VK_FORMAT_BC5_SNORM_BLOCK) return 2.01f / 127;
  return f == VK_FORMAT_BC1_RGB_UNORM_BLOCK || f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC2_UNORM_BLOCK ? 1.01f / 255 : 2.4f / 255;
}

static int compare(const char* a, const char* b) {
  FILE* f = fopen(a, "rb"), *g = fopen(b, "rb");
  const uint32_t count = pixelsOf() * 4;
  float* x = malloc(count * 4), *y = malloc(count * 4);
  int bad = 0;
  for (int i = 0; i < FORMATS; i++) {
    if (!f || !g || fread(x, 4, count, f) != count || fread(y, 4, count, g) != count) return printf("a file is too short\n"), 1;
    uint32_t different = 0, wrong = 0;
    float most = 0;
    for (uint32_t p = 0; p < count; p++) {
      if (!memcmp(x + p, y + p, 4)) continue;
      different++;
      const float d = fabsf(x[p] - y[p]);
      if (!(d <= allowed(VK_FORMAT_BC1_RGB_UNORM_BLOCK + i)) && !wrong++) printf("format %d, number %u: %g and %g\n", VK_FORMAT_BC1_RGB_UNORM_BLOCK + i, p, x[p], y[p]);
      if (d > most) most = d;
    }
    printf("format %d: %u of %u numbers differ, at most by %g%s\n", VK_FORMAT_BC1_RGB_UNORM_BLOCK + i, different, count, most, wrong ? ", TOO MUCH" : "");
    bad |= wrong != 0;
  }
  return bad;
}

static VkDevice device;
static VkPhysicalDeviceMemoryProperties memories;

static VkDeviceMemory allocate(VkMemoryRequirements need, VkMemoryPropertyFlags flags) {
  uint32_t type = 0;
  while (!(need.memoryTypeBits >> type & 1) || (memories.memoryTypes[type].propertyFlags & flags) != flags) type++;
  VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size + OFFSET, .memoryTypeIndex = type};
  VkDeviceMemory memory;
  CHECK(vkAllocateMemory(device, &info, NULL, &memory));
  return memory;
}

static VkBuffer makeBuffer(VkBufferUsageFlags usage, VkDeviceMemory* memory) {
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SPACE, .usage = usage};
  VkBuffer buffer;
  CHECK(vkCreateBuffer(device, &info, NULL, &buffer));
  VkMemoryRequirements need;
  vkGetBufferMemoryRequirements(device, buffer, &need);
  *memory = allocate(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  CHECK(vkBindBufferMemory(device, buffer, *memory, OFFSET));
  return buffer;
}

static void barrier(VkCommandBuffer c, VkImage image, VkImageLayout from, VkImageLayout to) {
  VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from, .newLayout = to, .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, 0, LAYERS}};
  vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static uint32_t next(void) {
  static uint64_t state = 88172645463325252ull;
  state ^= state << 13, state ^= state >> 7, state ^= state << 17;
  return (uint32_t)(state >> 16);
}

// Random blocks, but with all modes of BC6 and BC7 equally often.
static void fill(VkDeviceMemory memory, VkFormat format) {
  uint8_t* p;
  CHECK(vkMapMemory(device, memory, OFFSET, VK_WHOLE_SIZE, 0, (void**)&p));
  for (uint32_t i = 0; i < SPACE; i += 4) { uint32_t v = next(); memcpy(p + i, &v, 4); }
  for (uint32_t i = 0; i < SPACE; i += 16) {
    if (format >= VK_FORMAT_BC7_UNORM_BLOCK) p[i] = (uint8_t)((p[i] << 1 | 1) << (i / 16 % 8));
    else if (format >= VK_FORMAT_BC6H_UFLOAT_BLOCK) p[i] = (uint8_t)((p[i] & 0xe0) | (i / 16 % 32));
  }
  vkUnmapMemory(device, memory);
}

int main(int argc, char** argv) {
  if (argc == 3) return compare(argv[1], argv[2]);
  FILE* out = argc == 2 ? fopen(argv[1], "wb") : NULL;
  void* library = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!out || !library) return 1;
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
  VkPhysicalDeviceFeatures features;
  vkGetPhysicalDeviceFeatures(gpu, &features);
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  vkGetPhysicalDeviceFeatures2(gpu, &features2);
  printf("compressed textures: %u %u\n", features.textureCompressionBC, features2.features.textureCompressionBC);

  float priority = 1;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo};
  CHECK(vkCreateDevice(gpu, &deviceInfo, NULL, &device));
  VkQueue queue;
  vkGetDeviceQueue(device, 0, 0, &queue);

  VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof shader_textures, .pCode = shader_textures};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &moduleInfo, NULL, &module));
  VkDescriptorSetLayoutBinding bindings[] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &setInfo, NULL, &setLayout));
  VkPushConstantRange constants = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
  VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &constants};
  VkPipelineLayout layout;
  CHECK(vkCreatePipelineLayout(device, &layoutInfo, NULL, &layout));
  VkComputePipelineCreateInfo pipelineInfo = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"}, .layout = layout};
  VkPipeline pipeline;
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &pipeline));
  VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
  VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes};
  VkDescriptorPool descriptors;
  CHECK(vkCreateDescriptorPool(device, &poolInfo, NULL, &descriptors));
  VkDescriptorSetAllocateInfo setAllocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = descriptors, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
  VkDescriptorSet set;
  CHECK(vkAllocateDescriptorSets(device, &setAllocate, &set));
  VkSamplerCreateInfo samplerInfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .maxLod = LEVELS};
  VkSampler sampler;
  CHECK(vkCreateSampler(device, &samplerInfo, NULL, &sampler));

  VkDeviceMemory blocksMemory, pixelsMemory;
  VkBuffer blocks = makeBuffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &blocksMemory), pixels = makeBuffer(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &pixelsMemory);
  float* result;
  CHECK(vkMapMemory(device, pixelsMemory, OFFSET, VK_WHOLE_SIZE, 0, (void**)&result));

  VkCommandPoolCreateInfo commandsInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool pool;
  CHECK(vkCreateCommandPool(device, &commandsInfo, NULL, &pool));
  VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer first, second;
  CHECK(vkAllocateCommandBuffers(device, &allocateInfo, &first));
  allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
  CHECK(vkAllocateCommandBuffers(device, &allocateInfo, &second));

  for (int i = 0; i < FORMATS; i++) {
    const VkFormat format = VK_FORMAT_BC1_RGB_UNORM_BLOCK + i;
    const uint32_t blockSize = format < VK_FORMAT_BC2_UNORM_BLOCK || format == VK_FORMAT_BC4_UNORM_BLOCK || format == VK_FORMAT_BC4_SNORM_BLOCK ? 8 : 16;
    VkFormatProperties can;
    vkGetPhysicalDeviceFormatProperties(gpu, format, &can);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageFormatProperties limits;
    CHECK(vkGetPhysicalDeviceImageFormatProperties(gpu, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &limits));
    printf("format %d: usable %d, as a buffer %x\n", format, (can.optimalTilingFeatures & needed) == needed, can.bufferFeatures);

    VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = LEVELS, .arrayLayers = LAYERS,
        .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage};
    VkImage image;
    CHECK(vkCreateImage(device, &imageInfo, NULL, &image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device, image, &need);
    CHECK(vkBindImageMemory(device, image, allocate(need, 0), 0));
    VkImageViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, 0, LAYERS}};
    VkImageView view;
    CHECK(vkCreateImageView(device, &viewInfo, NULL, &view));
    VkDescriptorImageInfo imageUse = {sampler, view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bufferUse = {pixels, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &imageUse},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufferUse}};
    vkUpdateDescriptorSets(device, 2, writes, 0, NULL);

    // Both layers of the first level with gaps between the rows and the layers, the other levels without.
    VkBufferImageCopy regions[LEVELS];
    uint32_t from = 256;
    for (uint32_t l = 0; l < LEVELS; l++) {
      const uint32_t w = WIDTH >> l, h = HEIGHT >> l;
      regions[l] = (VkBufferImageCopy){from, l ? 0 : 72, l ? 0 : 44, {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, LAYERS}, {0, 0, 0}, {w, h, 1}};
      from += (l ? (w + 3) / 4 * ((h + 3) / 4) : 18 * 11) * blockSize * LAYERS;
    }
    VkCommandBufferInheritanceInfo inherit = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .pInheritanceInfo = &inherit};
    CHECK(vkBeginCommandBuffer(second, &begin));
    vkCmdCopyBufferToImage(second, blocks, image, VK_IMAGE_LAYOUT_GENERAL, LEVELS - 1, regions + 1);
    CHECK(vkEndCommandBuffer(second));
    CHECK(vkBeginCommandBuffer(first, &begin));
    barrier(first, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyBufferToImage(first, blocks, image, VK_IMAGE_LAYOUT_GENERAL, 1, regions);
    vkCmdExecuteCommands(first, 1, &second);
    barrier(first, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy piece = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {4, 8, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 1}, {20, 4, 0}, {24, 16, 1}};
    vkCmdCopyImage(first, image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, 1, &piece);
    VkBufferImageCopy corner = {128 * 1024, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 1}, {52, 28, 0}, {WIDTH - 52, HEIGHT - 28, 1}};
    barrier(first, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyBufferToImage(first, blocks, image, VK_IMAGE_LAYOUT_GENERAL, 1, &corner);
    barrier(first, image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdBindPipeline(first, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(first, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    int start = 0;
    for (int l = 0; l < LEVELS; l++) {
      const int place[2] = {l, start};
      vkCmdPushConstants(first, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, place);
      vkCmdDispatch(first, WIDTH >> l, HEIGHT >> l, LAYERS);
      start += (WIDTH >> l) * (HEIGHT >> l) * LAYERS;
    }
    CHECK(vkEndCommandBuffer(first));

    // The blocks come only after the commands, and for the second submission others.
    for (int turn = 0; turn < 2; turn++) {
      fill(blocksMemory, format);
      VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &first};
      CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
      CHECK(vkDeviceWaitIdle(device));
    }
    fwrite(result, 16, pixelsOf(), out);
    CHECK(vkResetCommandPool(device, pool, 0));
    vkDestroyImageView(device, view, NULL);
    vkDestroyImage(device, image, NULL);
  }
  vkDestroyDevice(device, NULL);
  vkDestroyInstance(instance, NULL);
  printf("done\n");
  return fclose(out);
}
