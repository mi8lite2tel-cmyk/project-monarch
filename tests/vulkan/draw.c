// Draws a turned, textured triangle into memory and writes it as a picture:
// a compute shader makes the texture, then a render pass uses vertex, index and
// uniform buffers. Vulkan is opened by name, like games do.
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "shaders.h"

#define FUNCTIONS(X) \
  X(CreateDevice) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
  X(GetDeviceQueue) X(CreateBuffer) X(CreateImage) X(GetBufferMemoryRequirements) X(GetImageMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) \
  X(BindImageMemory) X(MapMemory) X(CreateImageView) X(CreateSampler) X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) \
  X(CreateRenderPass) X(CreateFramebuffer) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(CreateDescriptorPool) X(AllocateDescriptorSets) \
  X(UpdateDescriptorSets) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdBindPipeline) \
  X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) \
  X(CmdSetViewport) X(CmdSetScissor) X(CmdSetLineWidth) X(CmdSetDepthBias) X(CmdSetBlendConstants) X(CmdDrawIndexed) X(CmdCopyImageToBuffer) \
  X(QueueSubmit) X(CreateFence) X(WaitForFences) X(GetFenceStatus) X(DeviceWaitIdle) X(DestroyDevice) X(DestroyInstance) \
  X(CreateDebugUtilsMessengerEXT) X(DestroyDebugUtilsMessengerEXT) X(SubmitDebugUtilsMessageEXT) X(SetDebugUtilsObjectNameEXT)
#define X(n) static PFN_vk##n vk##n;
FUNCTIONS(X)
#undef X

#define CHECK(call) do { VkResult r = call; if (r) { printf("%s: %d\n", #call, r); exit(1); } } while (0)
enum { SIZE = 256, TEXTURE = 64 };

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

static VkBuffer makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, void** mapped) {
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
  VkBuffer buffer;
  CHECK(vkCreateBuffer(device, &info, NULL, &buffer));
  VkMemoryRequirements need;
  vkGetBufferMemoryRequirements(device, buffer, &need);
  VkDeviceMemory memory = allocate(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  CHECK(vkBindBufferMemory(device, buffer, memory, 0));
  CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped));
  return buffer;
}

static VkImage makeImage(uint32_t size, VkImageUsageFlags usage, VkImageView* view) {
  VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {size, size, 1},
      .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage};
  VkImage image;
  CHECK(vkCreateImage(device, &info, NULL, &image));
  VkMemoryRequirements need;
  vkGetImageMemoryRequirements(device, image, &need);
  CHECK(vkBindImageMemory(device, image, allocate(need, 0), 0));
  VkImageViewCreateInfo v = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = info.format,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  CHECK(vkCreateImageView(device, &v, NULL, view));
  return image;
}

static VkShaderModule shader(const uint32_t* code, size_t size) {
  VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &info, NULL, &module));
  return module;
}

static VkBool32 VKAPI_PTR onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
  printf("message %x %x \"%s\" with %u object, user data %s\n", severity, types, data->pMessage, data->objectCount, (const char*)user);
  return VK_FALSE;
}

int main(int argc, char** argv) {
  void* library = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!library) { puts(dlerror()); return 1; }
  PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
  PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
  printf("exported and found function %s, unknown function %s\n", (void*)vkCreateInstance == dlsym(library, "vkCreateInstance") ? "agree" : "differ", get(NULL, "vkNothing") ? "found" : "not found");

  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "draw", .apiVersion = VK_API_VERSION_1_1};
  const char* extension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
  VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension};
  VkDebugUtilsMessengerCreateInfoEXT messages = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, .pfnUserCallback = onMessage, .pUserData = "arrived"};
  instanceInfo.pNext = &messages;
  VkInstance instance;
  CHECK(vkCreateInstance(&instanceInfo, NULL, &instance));
#define X(n) if (!(vk##n = (PFN_vk##n)get(instance, "vk" #n))) { puts("no vk" #n); return 1; }
  FUNCTIONS(X)
#undef X
  VkDebugUtilsMessengerEXT messenger;
  CHECK(vkCreateDebugUtilsMessengerEXT(instance, &messages, NULL, &messenger));
  VkDebugUtilsObjectNameInfoEXT object = {VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT, .objectType = VK_OBJECT_TYPE_INSTANCE, .objectHandle = (uint64_t)(uintptr_t)instance};
  VkDebugUtilsMessengerCallbackDataEXT text = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT, .pMessage = "hello", .objectCount = 1, .pObjects = &object};
  vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT, VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &text);
  vkDestroyDebugUtilsMessengerEXT(instance, messenger, NULL);

  uint32_t count = 1;
  VkPhysicalDevice physical;
  VkResult listed = vkEnumeratePhysicalDevices(instance, &count, &physical);
  if (listed != VK_SUCCESS && listed != VK_INCOMPLETE) return 1;
  VkPhysicalDeviceProperties properties;
  vkGetPhysicalDeviceProperties(physical, &properties);
  printf("device type %d, largest image %u, timestamp period %g\n", properties.deviceType, properties.limits.maxImageDimension2D, properties.limits.timestampPeriod);
  vkGetPhysicalDeviceMemoryProperties(physical, &memories);
  float priority = 1;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo};
  CHECK(vkCreateDevice(physical, &deviceInfo, NULL, &device));
  VkQueue queue;
  vkGetDeviceQueue(device, 0, 0, &queue);

  VkImageView textureView, targetView;
  VkImage texture = makeImage(TEXTURE, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &textureView);
  VkImage target = makeImage(SIZE, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &targetView);
  float* vertices; uint16_t* indices; float* turn; uint8_t* pixels;
  VkBuffer vertexBuffer = makeBuffer(48, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, (void**)&vertices);
  VkBuffer indexBuffer = makeBuffer(6, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void**)&indices);
  VkBuffer turnBuffer = makeBuffer(64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, (void**)&turn);
  VkBuffer result = makeBuffer(SIZE * SIZE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void**)&pixels);
  memcpy(vertices, (float[]){-0.8f, -0.7f, 0, 0, 0.8f, -0.7f, 1, 0, 0, 0.8f, 0.5f, 1}, 48);
  memcpy(indices, (uint16_t[]){2, 0, 1}, 6);
  float c = cosf(0.3f), s = sinf(0.3f);
  memcpy(turn, (float[]){c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, 64);

  VkSamplerCreateInfo samplerInfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .maxLod = 1};
  VkSampler sampler;
  CHECK(vkCreateSampler(device, &samplerInfo, NULL, &sampler));
  VkDescriptorSetLayoutBinding bindings[] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
      {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
  VkDescriptorSetLayoutCreateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bindings};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &setInfo, NULL, &setLayout));
  VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
  VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
  VkPipelineLayout layout;
  CHECK(vkCreatePipelineLayout(device, &layoutInfo, NULL, &layout));
  VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}};
  VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = sizes};
  VkDescriptorPool pool;
  CHECK(vkCreateDescriptorPool(device, &poolInfo, NULL, &pool));
  VkDescriptorSetAllocateInfo setAllocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
  VkDescriptorSet set;
  CHECK(vkAllocateDescriptorSets(device, &setAllocate, &set));
  VkDescriptorImageInfo storage = {VK_NULL_HANDLE, textureView, VK_IMAGE_LAYOUT_GENERAL}, sampled = {sampler, textureView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorBufferInfo uniform = {turnBuffer, 0, 64};
  VkWriteDescriptorSet writes[] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &storage, NULL, NULL},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &uniform, NULL},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampled, NULL, NULL}};
  vkUpdateDescriptorSets(device, 3, writes, 0, NULL);

  VkComputePipelineCreateInfo computeInfo = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader(shader_comp, sizeof shader_comp), "main", NULL}};
  VkPipeline compute, graphics;
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &computeInfo, NULL, &compute));

  VkAttachmentDescription attachment = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
  VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &reference};
  VkRenderPassCreateInfo passInfo = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
  VkRenderPass pass;
  CHECK(vkCreateRenderPass(device, &passInfo, NULL, &pass));
  VkFramebufferCreateInfo frameInfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass, .attachmentCount = 1, .pAttachments = &targetView, .width = SIZE, .height = SIZE, .layers = 1};
  VkFramebuffer frame;
  CHECK(vkCreateFramebuffer(device, &frameInfo, NULL, &frame));

  VkPipelineShaderStageCreateInfo stages[] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, shader(shader_vert, sizeof shader_vert), "main", NULL},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, shader(shader_frag, sizeof shader_frag), "main", NULL}};
  VkVertexInputBindingDescription vertex = {0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription fields[] = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32_SFLOAT, 8}};
  VkPipelineVertexInputStateCreateInfo input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &vertex, 2, fields};
  VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkPipelineViewportStateCreateInfo viewportState = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
  VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .depthBiasEnable = VK_TRUE, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
  // The color of the triangle counts as much as the red blend constant says, which checks numbers with a fraction on their way to the driver.
  VkPipelineColorBlendAttachmentState blend = {VK_TRUE, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 15};
  VkPipelineColorBlendStateCreateInfo blendState = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &blend};
  VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
  VkPipelineDynamicStateCreateInfo dynamicState = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 5, .pDynamicStates = dynamic};
  VkGraphicsPipelineCreateInfo graphicsInfo = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages, .pVertexInputState = &input, .pInputAssemblyState = &assembly,
      .pViewportState = &viewportState, .pRasterizationState = &raster, .pMultisampleState = &multisample, .pColorBlendState = &blendState, .pDynamicState = &dynamicState, .layout = layout, .renderPass = pass};
  CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphicsInfo, NULL, &graphics));

  VkCommandPoolCreateInfo commandPoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool commandPool;
  CHECK(vkCreateCommandPool(device, &commandPoolInfo, NULL, &commandPool));
  VkCommandBufferAllocateInfo commandInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool, .commandBufferCount = 1};
  VkCommandBuffer commands;
  CHECK(vkAllocateCommandBuffers(device, &commandInfo, &commands));
  VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  CHECK(vkBeginCommandBuffer(commands, &begin));
  VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
      texture, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
  vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
  vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
  uint32_t squares = 8;
  vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &squares);
  vkCmdDispatch(commands, TEXTURE / 8, TEXTURE / 8, 1);
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT; barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
  VkClearValue clear = {.color = {.float32 = {0.05f, 0.06f, 0.09f, 1}}};
  VkRenderPassBeginInfo passBegin = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = frame, .renderArea = {{0, 0}, {SIZE, SIZE}}, .clearValueCount = 1, .pClearValues = &clear};
  vkCmdBeginRenderPass(commands, &passBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics);
  VkViewport viewport = {0, 0, SIZE, SIZE, 0, 1};
  VkRect2D scissor = {{8, 8}, {SIZE - 16, SIZE - 16}};
  vkCmdSetViewport(commands, 0, 1, &viewport);
  vkCmdSetScissor(commands, 0, 1, &scissor);
  vkCmdSetLineWidth(commands, 1.0f);
  vkCmdSetDepthBias(commands, 0.5f, 0.0f, 0.25f);
  vkCmdSetBlendConstants(commands, (float[]){0.75f, 0.9f, 1, 1});
  VkDeviceSize offset = 0;
  vkCmdBindVertexBuffers(commands, 0, 1, &vertexBuffer, &offset);
  vkCmdBindIndexBuffer(commands, indexBuffer, 0, VK_INDEX_TYPE_UINT16);
  vkCmdDrawIndexed(commands, 3, 1, 0, 0, 0);
  vkCmdEndRenderPass(commands);
  VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {SIZE, SIZE, 1}};
  vkCmdCopyImageToBuffer(commands, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, result, 1, &copy);
  CHECK(vkEndCommandBuffer(commands));

  VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence;
  CHECK(vkCreateFence(device, &fenceInfo, NULL, &fence));
  VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
  CHECK(vkQueueSubmit(queue, 1, &submit, fence));
  CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
  CHECK(vkGetFenceStatus(device, fence));

  FILE* f = fopen(argc > 1 ? argv[1] : "draw.ppm", "wb");
  if (!f) { perror("picture"); return 1; }
  fprintf(f, "P6 %d %d 255\n", SIZE, SIZE);
  for (int i = 0; i < SIZE * SIZE; i++) fwrite(pixels + 4 * i, 1, 3, f);
  fclose(f);
  CHECK(vkDeviceWaitIdle(device));
  vkDestroyDevice(device, NULL);  // the objects are left to the driver
  vkDestroyInstance(instance, NULL);
  puts("done");
}
