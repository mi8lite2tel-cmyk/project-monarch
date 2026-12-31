// Draws one triangle over everything with a pixel shader that reads more than its vertex shader writes,
// computes one number, and prints both results. With an argument it draws to three layers at once, which a
// geometry shader chooses.
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "pipelines.h"

#define FUNCTIONS(X) \
  X(CreateDevice) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceMemoryProperties) X(GetDeviceQueue) X(CreateBuffer) X(CreateImage) X(GetBufferMemoryRequirements) \
  X(GetImageMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(BindImageMemory) X(MapMemory) X(CreateImageView) X(CreateShaderModule) X(CreateDescriptorSetLayout) \
  X(CreatePipelineLayout) X(CreateComputePipelines) X(CreateGraphicsPipelines) X(CreateRenderPass) X(CreateFramebuffer) X(CreateDescriptorPool) X(AllocateDescriptorSets) \
  X(UpdateDescriptorSets) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDispatch) \
  X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdDraw) X(CmdCopyImageToBuffer) X(QueueSubmit) X(DeviceWaitIdle)
#define X(n) static PFN_vk##n vk##n;
FUNCTIONS(X)
#undef X
#define CHECK(call) do { VkResult r = call; if (r) { printf("%s: %d\n", #call, r); exit(1); } } while (0)
enum { SIZE = 4 };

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
static VkShaderModule module(const uint32_t* code, size_t size) {
  VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
  VkShaderModule m;
  CHECK(vkCreateShaderModule(device, &info, NULL, &m));
  return m;
}

int main(int argc, char** argv) {
  (void)argv;
  const uint32_t layers = argc > 1 ? 3 : 1;
  setvbuf(stdout, NULL, _IONBF, 0);
  PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(dlopen("libvulkan.so.1", RTLD_NOW), "vkGetInstanceProcAddr");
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
  VkPhysicalDeviceFeatures features = {.geometryShader = layers > 1};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo, .pEnabledFeatures = &features};
  CHECK(vkCreateDevice(gpu, &deviceInfo, NULL, &device));
  VkQueue queue;
  vkGetDeviceQueue(device, 0, 0, &queue);

  VkBufferCreateInfo bufferInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer buffers[2];
  uint8_t* mapped[2];
  for (int i = 0; i < 2; i++) {
    CHECK(vkCreateBuffer(device, &bufferInfo, NULL, &buffers[i]));
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, buffers[i], &need);
    VkDeviceMemory memory = allocate(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkBindBufferMemory(device, buffers[i], memory, 0));
    CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void**)&mapped[i]));
    memset(mapped[i], 0, 4096);
  }
  VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {SIZE, SIZE, 1}, .mipLevels = 1, .arrayLayers = layers,
      .samples = VK_SAMPLE_COUNT_1_BIT, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  VkImage image;
  CHECK(vkCreateImage(device, &imageInfo, NULL, &image));
  VkMemoryRequirements need;
  vkGetImageMemoryRequirements(device, image, &need);
  CHECK(vkBindImageMemory(device, image, allocate(need, 0), 0));
  VkImageViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = imageInfo.format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
  VkImageView view;
  CHECK(vkCreateImageView(device, &viewInfo, NULL, &view));

  VkAttachmentDescription attachment = {.format = imageInfo.format, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
  VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass = {.colorAttachmentCount = 1, .pColorAttachments = &reference};
  VkRenderPassCreateInfo passInfo = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
  VkRenderPass pass;
  CHECK(vkCreateRenderPass(device, &passInfo, NULL, &pass));
  VkFramebufferCreateInfo frameInfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass, .attachmentCount = 1, .pAttachments = &view, .width = SIZE, .height = SIZE, .layers = layers};
  VkFramebuffer frame;
  CHECK(vkCreateFramebuffer(device, &frameInfo, NULL, &frame));

  VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
  VkDescriptorSetLayoutCreateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &setInfo, NULL, &setLayout));
  VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &setLayout};
  VkPipelineLayout layout;
  CHECK(vkCreatePipelineLayout(device, &layoutInfo, NULL, &layout));
  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool pool;
  CHECK(vkCreateDescriptorPool(device, &poolInfo, NULL, &pool));
  VkDescriptorSetAllocateInfo setAllocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
  VkDescriptorSet set;
  CHECK(vkAllocateDescriptorSets(device, &setAllocate, &set));
  VkDescriptorBufferInfo numbers = {buffers[1], 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &numbers};
  vkUpdateDescriptorSets(device, 1, &write, 0, NULL);

  VkPipelineShaderStageCreateInfo stages[] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = module(pipelines_vert, sizeof pipelines_vert), .pName = "main"},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = module(pipelines_frag, sizeof pipelines_frag), .pName = "main"},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .pName = "main_00000001_abcdef01"}};
  if (layers > 1) {
    stages[0].module = module(layers_vert, sizeof layers_vert);
    stages[1].module = module(layers_frag, sizeof layers_frag);
    stages[2].module = module(layers_geom, sizeof layers_geom);
  }
  VkPipelineVertexInputStateCreateInfo input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport viewport = {0, 0, SIZE, SIZE, 0, 1};
  VkRect2D scissor = {{0, 0}, {SIZE, SIZE}};
  VkPipelineViewportStateCreateInfo viewports = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
  VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo samples = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
  VkPipelineColorBlendAttachmentState blend = {.colorWriteMask = 15};
  VkPipelineColorBlendStateCreateInfo blends = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &blend};
  VkGraphicsPipelineCreateInfo graphicsInfo = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = layers > 1 ? 3 : 2, .pStages = stages, .pVertexInputState = &input, .pInputAssemblyState = &assembly,
      .pViewportState = &viewports, .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blends, .layout = layout, .renderPass = pass, .basePipelineIndex = -1};
  VkPipeline graphics, compute;
  CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &graphicsInfo, NULL, &graphics));
  VkComputePipelineCreateInfo computeInfo = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      .module = module(pipelines_comp, sizeof pipelines_comp), .pName = "main"}, .layout = layout, .basePipelineIndex = -1};
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &computeInfo, NULL, &compute));

  VkCommandPoolCreateInfo commandPoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool commandPool;
  CHECK(vkCreateCommandPool(device, &commandPoolInfo, NULL, &commandPool));
  VkCommandBufferAllocateInfo commandInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool, .commandBufferCount = 1};
  VkCommandBuffer c;
  CHECK(vkAllocateCommandBuffers(device, &commandInfo, &c));
  VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  CHECK(vkBeginCommandBuffer(c, &begin));
  VkClearValue blue = {.color = {.float32 = {0, 0, 1, 1}}};
  VkRenderPassBeginInfo passBegin = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = frame, .renderArea = scissor, .clearValueCount = 1, .pClearValues = &blue};
  vkCmdBeginRenderPass(c, &passBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics);
  vkCmdDraw(c, 3, layers, 0, 0);
  vkCmdEndRenderPass(c);
  VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers}, .imageExtent = {SIZE, SIZE, 1}};
  vkCmdCopyImageToBuffer(c, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[0], 1, &copy);
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
  vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdDispatch(c, 1, 1, 1);
  CHECK(vkEndCommandBuffer(c));
  VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c};
  CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
  CHECK(vkDeviceWaitIdle(device));
  if (layers > 1) return printf("layers %d %d %d\n", mapped[0][2], mapped[0][SIZE * SIZE * 4 + 2], mapped[0][SIZE * SIZE * 8 + 2]), 0;
  printf("color %d %d %d, number %d\n", mapped[0][0], mapped[0][1], mapped[0][2], mapped[1][4]);
  return 0;
}
