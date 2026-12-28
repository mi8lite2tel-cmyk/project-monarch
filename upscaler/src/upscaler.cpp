#include "monarch_upscaler.h"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include "accumulate_comp.h"
#include "accumulate_frag.h"
#include "accumulate_quality_comp.h"
#include "accumulate_quality_frag.h"
#include "fullscreen_vert.h"
#include "prepare_comp.h"

namespace monarch {
namespace {

constexpr VkFormat kColorFormat = VK_FORMAT_R32_UINT;
constexpr VkFormat kFloatFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr uint32_t kVelocityAlwaysValid = 1;

// Mirrors Params in shaders/common.glsl (std140).
struct Params {
  float clip_to_prev_clip[16];
  float shown_to_rendered[16];
  float prev_rendered_to_shown[16];
  float render_size[2];
  float prev_render_size[2];
  float display_size[2];
  float jitter[2];
  float exposure;
  float exposure_ratio;
  uint32_t reset;
  uint32_t flags;
};
static_assert(sizeof(Params) == 240);

using Mat3 = std::array<float, 9>;

// The shader reads a 3x3 matrix as the upper left corner of a mat4, whose layout std140 leaves no doubt about.
void store(const Mat3& m, float (&out)[16]) {
  std::memset(out, 0, sizeof(out));
  for (int c = 0; c < 3; ++c) std::memcpy(out + c * 4, m.data() + c * 3, 3 * sizeof(float));
}

bool invert(const Mat3& m, Mat3* out) {
  const double c0 = double(m[4]) * m[8] - double(m[7]) * m[5];
  const double c1 = double(m[7]) * m[2] - double(m[1]) * m[8];
  const double c2 = double(m[1]) * m[5] - double(m[4]) * m[2];
  const double det = m[0] * c0 + m[3] * c1 + m[6] * c2;
  if (!std::isfinite(det) || std::fabs(det) < 1e-9) return false;
  const double r[9] = {c0, c1, c2,
                       double(m[6]) * m[5] - double(m[3]) * m[8], double(m[0]) * m[8] - double(m[6]) * m[2],
                       double(m[3]) * m[2] - double(m[0]) * m[5], double(m[3]) * m[7] - double(m[6]) * m[4],
                       double(m[6]) * m[1] - double(m[0]) * m[7], double(m[0]) * m[4] - double(m[3]) * m[1]};
  for (int i = 0; i < 9; ++i) (*out)[i] = static_cast<float>(r[i] / det);
  return true;
}

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
};

struct Pass {
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
};

struct Binding {
  VkDescriptorType type;
  VkImageView view;
  VkImageLayout layout;
};

constexpr VkDescriptorType kUniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
constexpr VkDescriptorType kSampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
constexpr VkDescriptorType kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
constexpr VkImageLayout kGeneral = VK_IMAGE_LAYOUT_GENERAL;

}  // namespace

struct Upscaler::Impl {
  UpscalerCreateInfo info;
  VkPhysicalDeviceMemoryProperties memory{};
  Image color, motion;
  std::array<Image, 2> guide, history;
  VkSampler nearest = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
  Pass prepare, accumulate;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  std::vector<std::array<VkDescriptorSet, 2>> sets;
  VkBuffer uniforms = VK_NULL_HANDLE;
  VkDeviceMemory uniform_memory = VK_NULL_HANDLE;
  uint8_t* uniform_data = nullptr;
  VkDeviceSize uniform_stride = 0;
  // Framebuffers name the caller's output view, so each lives as long as its frame slot.
  std::vector<VkFramebuffer> framebuffers;
  uint64_t frame_count = 0;
  bool has_history = false;
  VkExtent2D prev_render_size{};
  float prev_exposure = 1.0f;
  Params* last_params = nullptr;  // uniforms of the last recorded frame
  Mat3 rendered_to_shown = {1, 0, 0, 0, 1, 0, 0, 0, 1};

  explicit Impl(const UpscalerCreateInfo& create_info) : info(create_info) {}

  ~Impl() {
    VkDevice d = info.device;
    for (VkFramebuffer f : framebuffers) vkDestroyFramebuffer(d, f, nullptr);
    for (Image* i : {&color, &motion, &guide[0], &guide[1], &history[0], &history[1]}) {
      vkDestroyImageView(d, i->view, nullptr);
      vkDestroyImage(d, i->image, nullptr);
      vkFreeMemory(d, i->memory, nullptr);
    }
    for (Pass* p : {&prepare, &accumulate}) {
      vkDestroyPipeline(d, p->pipeline, nullptr);
      vkDestroyPipelineLayout(d, p->layout, nullptr);
      vkDestroyDescriptorSetLayout(d, p->set_layout, nullptr);
    }
    vkDestroyRenderPass(d, render_pass, nullptr);
    vkDestroyDescriptorPool(d, pool, nullptr);
    vkDestroySampler(d, nearest, nullptr);
    vkDestroySampler(d, linear, nullptr);
    vkDestroyBuffer(d, uniforms, nullptr);
    vkFreeMemory(d, uniform_memory, nullptr);
  }

  bool quality() const { return info.preset == UpscalerPreset::kQuality; }

  bool supports(VkFormat format, VkFormatFeatureFlags features) const {
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(info.physical_device, format, &props);
    return (props.optimalTilingFeatures & features) == features;
  }

  bool allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags flags, VkDeviceMemory* out) const {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
      if (!(req.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & flags) != flags) continue;
      VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, i};
      if (vkAllocateMemory(info.device, &ai, nullptr, out) == VK_SUCCESS) return true;
    }
    return false;
  }

  bool create_image(VkFormat format, VkExtent2D size, VkImageUsageFlags usage, Image* out) const {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {size.width, size.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = usage | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vkCreateImage(info.device, &ci, nullptr, &out->image) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(info.device, out->image, &req);
    if (!allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &out->memory) ||
        vkBindImageMemory(info.device, out->image, out->memory, 0) != VK_SUCCESS) {
      return false;
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(info.device, &vi, nullptr, &out->view) == VK_SUCCESS;
  }

  bool create_images() {
    const VkImageUsageFlags history_usage =
        info.use_fragment ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT;
    return create_image(kColorFormat, info.max_render_size, VK_IMAGE_USAGE_STORAGE_BIT, &color) &&
           create_image(kFloatFormat, info.max_render_size, VK_IMAGE_USAGE_STORAGE_BIT, &motion) &&
           create_image(kFloatFormat, info.max_render_size, VK_IMAGE_USAGE_STORAGE_BIT, &guide[0]) &&
           create_image(kFloatFormat, info.max_render_size, VK_IMAGE_USAGE_STORAGE_BIT, &guide[1]) &&
           create_image(kFloatFormat, info.display_size, history_usage, &history[0]) &&
           create_image(kFloatFormat, info.display_size, history_usage, &history[1]);
  }

  bool create_sampler(VkFilter filter, VkSampler* out) const {
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = ci.minFilter = filter;
    ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    return vkCreateSampler(info.device, &ci, nullptr, out) == VK_SUCCESS;
  }

  bool create_uniforms() {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(info.physical_device, &props);
    const VkDeviceSize align = props.limits.minUniformBufferOffsetAlignment;
    uniform_stride = (sizeof(Params) + align - 1) / align * align;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = uniform_stride * info.frames_in_flight;
    ci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (vkCreateBuffer(info.device, &ci, nullptr, &uniforms) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(info.device, uniforms, &req);
    void* data;
    if (!allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &uniform_memory) ||
        vkBindBufferMemory(info.device, uniforms, uniform_memory, 0) != VK_SUCCESS ||
        vkMapMemory(info.device, uniform_memory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS) {
      return false;
    }
    uniform_data = static_cast<uint8_t*>(data);
    return true;
  }

  bool create_layout(const std::vector<VkDescriptorType>& types, const std::vector<VkSampler>& samplers,
                     VkShaderStageFlags stage, Pass* out) const {
    std::vector<VkDescriptorSetLayoutBinding> bindings(types.size());
    for (uint32_t i = 0; i < types.size(); ++i) {
      bindings[i] = {i, types[i], 1, stage, types[i] == kSampled ? &samplers[i] : nullptr};
    }
    VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    si.bindingCount = static_cast<uint32_t>(bindings.size());
    si.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(info.device, &si, nullptr, &out->set_layout) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &out->set_layout;
    return vkCreatePipelineLayout(info.device, &pi, nullptr, &out->layout) == VK_SUCCESS;
  }

  template <size_t N>
  VkShaderModule shader(const uint32_t (&code)[N]) const {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(code), code};
    VkShaderModule module = VK_NULL_HANDLE;
    return vkCreateShaderModule(info.device, &ci, nullptr, &module) == VK_SUCCESS ? module : VK_NULL_HANDLE;
  }

  static VkPipelineShaderStageCreateInfo stage(VkShaderStageFlagBits bit, VkShaderModule module) {
    return {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, bit, module, "main", nullptr};
  }

  bool create_compute(VkShaderModule module, Pass* pass) const {
    if (!module) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = stage(VK_SHADER_STAGE_COMPUTE_BIT, module);
    ci.layout = pass->layout;
    const VkResult r = vkCreateComputePipelines(info.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pass->pipeline);
    vkDestroyShaderModule(info.device, module, nullptr);
    return r == VK_SUCCESS;
  }

  bool create_render_pass() {
    std::array<VkAttachmentDescription, 2> attachments{};
    for (VkAttachmentDescription& a : attachments) {
      a.samples = VK_SAMPLE_COUNT_1_BIT;
      a.loadOp = a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pixel is written
      a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    attachments[0].format = info.output_format;
    attachments[0].initialLayout = attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].format = kFloatFormat;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[1].finalLayout = kGeneral;
    const std::array<VkAttachmentReference, 2> refs{{{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                                                     {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}}};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 2;
    subpass.pColorAttachments = refs.data();
    // The history written here is read by the same shader in the next frame.
    std::array<VkSubpassDependency, 2> deps{};
    deps[0] = {VK_SUBPASS_EXTERNAL, 0,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
    deps[1] = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT, 0};
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = 2;
    ci.pAttachments = attachments.data();
    ci.subpassCount = 1;
    ci.pSubpasses = &subpass;
    ci.dependencyCount = 2;
    ci.pDependencies = deps.data();
    return vkCreateRenderPass(info.device, &ci, nullptr, &render_pass) == VK_SUCCESS;
  }

  bool create_graphics() {
    const VkShaderModule vert = shader(fullscreen_vert);
    const VkShaderModule frag = quality() ? shader(accumulate_quality_frag) : shader(accumulate_frag);
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages{stage(VK_SHADER_STAGE_VERTEX_BIT, vert),
                                                                stage(VK_SHADER_STAGE_FRAGMENT_BIT, frag)};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    std::array<VkPipelineColorBlendAttachmentState, 2> blend{};
    blend[0].colorWriteMask = blend[1].colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 2;
    blending.pAttachments = blend.data();
    const std::array<VkDynamicState, 2> dynamic{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamics{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamics.dynamicStateCount = 2;
    dynamics.pDynamicStates = dynamic.data();
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2;
    ci.pStages = stages.data();
    ci.pVertexInputState = &vertex;
    ci.pInputAssemblyState = &assembly;
    ci.pViewportState = &viewport;
    ci.pRasterizationState = &raster;
    ci.pMultisampleState = &multisample;
    ci.pColorBlendState = &blending;
    ci.pDynamicState = &dynamics;
    ci.layout = accumulate.layout;
    ci.renderPass = render_pass;
    const bool ok = vert && frag &&
                    vkCreateGraphicsPipelines(info.device, VK_NULL_HANDLE, 1, &ci, nullptr, &accumulate.pipeline) ==
                        VK_SUCCESS;
    vkDestroyShaderModule(info.device, vert, nullptr);
    vkDestroyShaderModule(info.device, frag, nullptr);
    return ok;
  }

  bool create_sets() {
    const uint32_t n = info.frames_in_flight;
    const std::array<VkDescriptorPoolSize, 3> sizes{{{kUniform, 2 * n}, {kSampled, 7 * n}, {kStorage, 5 * n}}};
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.maxSets = 2 * n;
    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    ci.pPoolSizes = sizes.data();
    if (vkCreateDescriptorPool(info.device, &ci, nullptr, &pool) != VK_SUCCESS) return false;
    sets.resize(n);
    const std::array<VkDescriptorSetLayout, 2> layouts{prepare.set_layout, accumulate.set_layout};
    for (auto& pair : sets) {
      VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 2, layouts.data()};
      if (vkAllocateDescriptorSets(info.device, &ai, pair.data()) != VK_SUCCESS) return false;
    }
    return true;
  }

  bool init() {
    if (!info.device || !info.physical_device || !info.frames_in_flight || !info.display_size.width ||
        !info.display_size.height || !info.max_render_size.width || !info.max_render_size.height) {
      return false;
    }
    vkGetPhysicalDeviceMemoryProperties(info.physical_device, &memory);
    const VkFormatFeatureFlags filtered = VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (!supports(kColorFormat, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !supports(kFloatFormat, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | filtered) ||
        (info.use_fragment && (!supports(kFloatFormat, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
                               !supports(info.output_format, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)))) {
      return false;
    }
    if (!create_images() || !create_sampler(VK_FILTER_NEAREST, &nearest) ||
        !create_sampler(VK_FILTER_LINEAR, &linear) || !create_uniforms()) {
      return false;
    }
    if (!create_layout({kUniform, kSampled, kSampled, kSampled, kSampled, kStorage, kStorage, kStorage},
                       {VK_NULL_HANDLE, linear, nearest, nearest, linear}, VK_SHADER_STAGE_COMPUTE_BIT, &prepare) ||
        !create_compute(shader(prepare_comp), &prepare)) {
      return false;
    }
    const std::vector<VkSampler> samplers{VK_NULL_HANDLE, nearest, nearest, linear};
    framebuffers.assign(info.frames_in_flight, VK_NULL_HANDLE);
    if (info.use_fragment) {
      return create_layout({kUniform, kSampled, kSampled, kSampled}, samplers, VK_SHADER_STAGE_FRAGMENT_BIT,
                           &accumulate) &&
             create_render_pass() && create_graphics() && create_sets();
    }
    return create_layout({kUniform, kSampled, kSampled, kSampled, kStorage, kStorage}, samplers,
                         VK_SHADER_STAGE_COMPUTE_BIT, &accumulate) &&
           create_compute(quality() ? shader(accumulate_quality_comp) : shader(accumulate_comp), &accumulate) && create_sets();
  }

  void write_set(VkDescriptorSet set, VkDeviceSize uniform_offset, const std::vector<Binding>& images) const {
    const VkDescriptorBufferInfo buffer{uniforms, uniform_offset, sizeof(Params)};
    std::vector<VkDescriptorImageInfo> infos(images.size());
    std::vector<VkWriteDescriptorSet> writes(images.size() + 1);
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, kUniform, nullptr, &buffer, nullptr};
    for (uint32_t i = 0; i < images.size(); ++i) {
      infos[i] = {VK_NULL_HANDLE, images[i].view, images[i].layout};
      writes[i + 1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i + 1, 0, 1, images[i].type,
                       &infos[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(info.device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
  }

  static VkImageMemoryBarrier barrier(const Image& image, VkAccessFlags src, VkAccessFlags dst, VkImageLayout old) {
    return {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, old, kGeneral, VK_QUEUE_FAMILY_IGNORED,
            VK_QUEUE_FAMILY_IGNORED, image.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  }

  bool valid(const UpscalerFrame& f) const {
    if (!f.color || !f.depth || !f.velocity || !f.output || !f.render_size.width || !f.render_size.height ||
        f.render_size.width > info.max_render_size.width || f.render_size.height > info.max_render_size.height ||
        !(f.exposure > 0.0f) || !std::isfinite(f.exposure) || !std::isfinite(f.jitter[0]) ||
        !std::isfinite(f.jitter[1])) {
      return false;
    }
    for (float v : f.clip_to_prev_clip) {
      if (!std::isfinite(v)) return false;
    }
    return true;
  }

  bool record(VkCommandBuffer cmd, const UpscalerFrame& f) {
    Mat3 warp, inverse;
    std::memcpy(warp.data(), f.shown_to_rendered, sizeof(warp));
    if (!valid(f) || !invert(warp, &inverse)) return false;
    const uint32_t slot = static_cast<uint32_t>(frame_count % info.frames_in_flight);
    const uint32_t cur = static_cast<uint32_t>(frame_count & 1), prev = cur ^ 1;
    const VkExtent2D out = info.display_size;

    if (info.use_fragment) {
      VkFramebuffer fresh;
      const std::array<VkImageView, 2> views{f.output, history[cur].view};
      VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, render_pass, 2, views.data(),
                                 out.width, out.height, 1};
      if (vkCreateFramebuffer(info.device, &ci, nullptr, &fresh) != VK_SUCCESS) return false;
      vkDestroyFramebuffer(info.device, framebuffers[slot], nullptr);
      framebuffers[slot] = fresh;
    }

    const bool reset = f.reset || !has_history;
    Params p{};
    std::memcpy(p.clip_to_prev_clip, f.clip_to_prev_clip, sizeof(p.clip_to_prev_clip));
    const VkExtent2D before = reset ? f.render_size : prev_render_size;
    p.render_size[0] = static_cast<float>(f.render_size.width);
    p.render_size[1] = static_cast<float>(f.render_size.height);
    p.prev_render_size[0] = static_cast<float>(before.width);
    p.prev_render_size[1] = static_cast<float>(before.height);
    p.display_size[0] = static_cast<float>(out.width);
    p.display_size[1] = static_cast<float>(out.height);
    p.jitter[0] = f.jitter[0];
    p.jitter[1] = f.jitter[1];
    p.exposure = f.exposure;
    p.exposure_ratio = reset ? 1.0f : f.exposure / prev_exposure;
    p.reset = reset;
    p.flags = f.velocity_always_valid ? kVelocityAlwaysValid : 0;
    const VkDeviceSize offset = uniform_stride * slot;
    store(warp, p.shown_to_rendered);
    store(rendered_to_shown, p.prev_rendered_to_shown);
    last_params = reinterpret_cast<Params*>(uniform_data + offset);
    std::memcpy(last_params, &p, sizeof(p));
    rendered_to_shown = inverse;

    write_set(sets[slot][0], offset,
              {{kSampled, f.color, f.color_layout},
               {kSampled, f.depth, f.depth_layout},
               {kSampled, f.velocity, f.velocity_layout},
               {kSampled, guide[prev].view, kGeneral},
               {kStorage, color.view, kGeneral},
               {kStorage, motion.view, kGeneral},
               {kStorage, guide[cur].view, kGeneral}});
    std::vector<Binding> second{{kSampled, color.view, kGeneral},
                                {kSampled, motion.view, kGeneral},
                                {kSampled, history[prev].view, kGeneral}};
    if (!info.use_fragment) {
      second.push_back({kStorage, f.output, kGeneral});
      second.push_back({kStorage, history[cur].view, kGeneral});
    }
    write_set(sets[slot][1], offset, second);

    const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkPipelineStageFlags reader = compute;
    if (info.use_fragment) reader = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    const VkAccessFlags read = VK_ACCESS_SHADER_READ_BIT, write = VK_ACCESS_SHADER_WRITE_BIT;
    const VkImageLayout undefined = VK_IMAGE_LAYOUT_UNDEFINED;

    // Old contents of the images written below are not needed; the previous history is, unless it never existed.
    std::vector<VkImageMemoryBarrier> barriers{
        barrier(color, 0, write, undefined), barrier(motion, 0, write, undefined),
        barrier(guide[cur], 0, write, undefined),
        barrier(guide[prev], write, read, has_history ? kGeneral : undefined)};
    if (!has_history) barriers.push_back(barrier(history[prev], 0, read, undefined));
    vkCmdPipelineBarrier(cmd, compute | reader, compute | reader, 0, 0, nullptr, 0, nullptr,
                         static_cast<uint32_t>(barriers.size()), barriers.data());
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prepare.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prepare.layout, 0, 1, &sets[slot][0], 0, nullptr);
    vkCmdDispatch(cmd, (f.render_size.width + 7) / 8, (f.render_size.height + 7) / 8, 1);

    if (f.timestamp_pool) {
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.timestamp_pool, f.timestamp_query);
    }

    barriers = {barrier(color, write, read, kGeneral), barrier(motion, write, read, kGeneral)};
    if (!info.use_fragment) {
      barriers.push_back(barrier(history[cur], 0, write, undefined));
      if (has_history) barriers.push_back(barrier(history[prev], write, read, kGeneral));
    }
    vkCmdPipelineBarrier(cmd, compute, reader, 0, 0, nullptr, 0, nullptr, static_cast<uint32_t>(barriers.size()),
                         barriers.data());
    if (info.use_fragment) {
      const VkRect2D area{{0, 0}, out};
      const VkViewport viewport{0, 0, p.display_size[0], p.display_size[1], 0, 1};
      VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, render_pass, framebuffers[slot],
                               area, 0, nullptr};
      vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, accumulate.pipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, accumulate.layout, 0, 1, &sets[slot][1], 0,
                              nullptr);
      vkCmdSetViewport(cmd, 0, 1, &viewport);
      vkCmdSetScissor(cmd, 0, 1, &area);
      vkCmdDraw(cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(cmd);
    } else {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, accumulate.pipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, accumulate.layout, 0, 1, &sets[slot][1], 0,
                              nullptr);
      vkCmdDispatch(cmd, (out.width + 7) / 8, (out.height + 7) / 8, 1);
    }

    prev_render_size = f.render_size;
    prev_exposure = f.exposure;
    has_history = true;
    ++frame_count;
    return true;
  }

  bool latch(const float* shown_to_rendered) {
    Mat3 warp, inverse;
    std::memcpy(warp.data(), shown_to_rendered, sizeof(warp));
    if (!last_params || !invert(warp, &inverse)) return false;
    store(warp, last_params->shown_to_rendered);
    rendered_to_shown = inverse;
    return true;
  }
};

Upscaler::Upscaler(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Upscaler::~Upscaler() = default;

std::unique_ptr<Upscaler> Upscaler::create(const UpscalerCreateInfo& info) {
  auto impl = std::make_unique<Impl>(info);
  if (!impl->init()) return nullptr;
  return std::unique_ptr<Upscaler>(new Upscaler(std::move(impl)));
}

bool Upscaler::record(VkCommandBuffer cmd, const UpscalerFrame& frame) { return impl_->record(cmd, frame); }
bool Upscaler::latch(const float (&shown_to_rendered)[9]) { return impl_->latch(shown_to_rendered); }

void rotation_warp(const float (&shown_to_rendered)[9], float tan_half_x, float tan_half_y, float (&out)[9]) {
  // out = P * R * P^-1, where P scales a view ray (x right, y up, z forward) to NDC.
  const float scale[3] = {1.0f / tan_half_x, 1.0f / tan_half_y, 1.0f};
  for (int c = 0; c < 3; ++c) {
    for (int r = 0; r < 3; ++r) out[c * 3 + r] = scale[r] * shown_to_rendered[c * 3 + r] / scale[c];
  }
}

}  // namespace monarch
