// Lets a Vulkan driver compile every shader in a folder of SPIR-V files, after the repairs of the bridge, and
// says which ones it refuses. With Mesa's Turnip and its stand-in for the kernel (-Dtools=drm-shim) that shows
// on a PC what the driver for an Adreno does with the shaders of a game:
//   g++ -std=c++20 -O2 compile-shaders.cpp ../bridge/vulkan/shaders.cpp -ldl -o compile-shaders
//   FD_GPU_ID=660 LD_PRELOAD=.../libfreedreno_noop_drm_shim.so compile-shaders .../libvulkan_freedreno.so <folder>
// Pixel shaders get the vertex shader of the folder that writes most of what they read. Geometry shaders get
// one as well, and all pixel shaders that read the layer and nothing that they do not write.
#include <dlfcn.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../bridge/vulkan/shaders.h"

namespace {

PFN_vkGetInstanceProcAddr g_find;
VkInstance g_instance;
VkDevice g_device;
#define VK(name) reinterpret_cast<PFN_##name>(g_find(g_instance, #name))
void check(VkResult r, const char* what) { if (r) fprintf(stderr, "%s: %d\n", what, int(r)), exit(1); }

struct Shader {
  std::string name;
  std::vector<uint32_t> code;
  uint32_t model = ~0u;
  std::string entry;
  std::map<std::pair<uint32_t, uint32_t>, VkDescriptorSetLayoutBinding> bindings;  // set, binding
  std::set<uint32_t> inputs, outputs;  // locations
  std::map<uint32_t, VkFormat> attributes;
  bool readsLayer = false;
};

// What a pipeline has to know about a shader. Every shader gets a set of its own, `set`.
Shader look(const std::string& name, std::vector<uint32_t> code, uint32_t set) {
  Shader s{name, std::move(code), ~0u, {}, {}, {}, {}, {}, false};
  struct Type { uint32_t op; std::vector<uint32_t> a; };
  std::map<uint32_t, Type> types;
  std::map<uint32_t, uint32_t> constants, sets, bindings, locations;
  std::set<uint32_t> storageBlocks;
  struct Variable { uint32_t type, id, storage; };
  std::vector<Variable> variables;
  for (size_t i = 5; i < s.code.size() && s.code[i] >> 16; i += s.code[i] >> 16) {
    uint32_t* a = &s.code[i + 1];
    const uint32_t op = s.code[i] & 0xffff, n = (s.code[i] >> 16) - 1;
    if (op == 15) s.model = a[0], s.entry = reinterpret_cast<const char*>(a + 2);
    if (op == 71 && a[1] == 34) sets[a[0]] = a[2], a[2] = set;
    if (op == 71 && a[1] == 33) bindings[a[0]] = a[2];
    if (op == 71 && a[1] == 30) locations[a[0]] = a[2];
    if (op == 71 && a[1] == 11 && a[2] == 9) s.readsLayer = s.model == 4;
    if (op == 71 && a[1] == 3) storageBlocks.insert(a[0]);
    if (op >= 19 && op <= 39) types[a[0]] = {op, {a + 1, a + n}};
    if (op == 43) constants[a[1]] = a[2];
    if (op == 59) variables.push_back({a[0], a[1], a[2]});
  }
  for (auto& v : variables) {
    uint32_t type = types[v.type].a[1], count = 1;
    if (v.storage == 1 || v.storage == 3) {
      if (!locations.count(v.id)) continue;
      if (s.model == 3 && v.storage == 1) type = types[type].a[0];  // one for each corner
      while (types[type].op == 28) count *= constants[types[type].a[1]], type = types[type].a[0];
      const uint32_t width = types[type].op == 23 ? types[type].a[1] : 1, scalar = types[type].op == 23 ? types[type].a[0] : type;
      for (uint32_t k = 0; k < count; k++) {
        (v.storage == 1 ? s.inputs : s.outputs).insert(locations[v.id] + k);
        const VkFormat first = types[scalar].op == 22 ? VK_FORMAT_R32_SFLOAT : types[scalar].a[1] ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_UINT;
        s.attributes[locations[v.id] + k] = VkFormat(first + 3 * (width - 1));
      }
      continue;
    }
    if (!bindings.count(v.id)) continue;
    while (types[type].op == 28) count *= constants[types[type].a[1]], type = types[type].a[0];
    const Type& t = types[type];
    VkDescriptorType kind = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    if (v.storage == 12 || storageBlocks.count(type)) kind = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    else if (t.op == 26) kind = VK_DESCRIPTOR_TYPE_SAMPLER;
    else if (t.op == 27) kind = types[t.a[0]].a[1] == 5 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    else if (t.op == 25 && t.a[1] == 6) kind = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    else if (t.op == 25 && t.a[5] == 2) kind = t.a[1] == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    else if (t.op == 25) kind = t.a[1] == 5 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    s.bindings[{sets[v.id], bindings[v.id]}] = {bindings[v.id], kind, count, VK_SHADER_STAGE_ALL, nullptr};
  }
  return s;
}

VkPipelineLayout layoutOf(const std::vector<const Shader*>& shaders, std::vector<VkDescriptorSetLayout>& sets) {
  for (auto* s : shaders) {
    std::vector<VkDescriptorSetLayoutBinding> all;
    if (s) for (auto& [at, b] : s->bindings) all.push_back(b);
    const VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(all.size()), all.data()};
    check(VK(vkCreateDescriptorSetLayout)(g_device, &info, nullptr, &sets.emplace_back()), "vkCreateDescriptorSetLayout");
  }
  const VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(sets.size()), sets.data(), 0, nullptr};
  VkPipelineLayout layout;
  check(VK(vkCreatePipelineLayout)(g_device, &info, nullptr, &layout), "vkCreatePipelineLayout");
  return layout;
}

VkPipelineShaderStageCreateInfo stage(const Shader& s, VkShaderStageFlagBits kind) {
  const VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, s.code.size() * 4, s.code.data()};
  VkShaderModule m = VK_NULL_HANDLE;
  check(VK(vkCreateShaderModule)(g_device, &info, nullptr, &m), "vkCreateShaderModule");
  return {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, kind, m, s.entry.c_str(), nullptr};
}

VkRenderPass passWith(uint32_t colors) {
  static std::map<uint32_t, VkRenderPass> made;
  if (auto at = made.find(colors); at != made.end()) return at->second;
  std::vector<VkAttachmentDescription> attachments(colors + 1);
  std::vector<VkAttachmentReference> references;
  for (uint32_t i = 0; i <= colors; i++) {
    const bool depth = i == colors;
    attachments[i] = {0, depth ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_R16G16B16A16_SFLOAT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_LOAD,
                      VK_ATTACHMENT_STORE_OP_STORE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
    references.push_back({i, VK_IMAGE_LAYOUT_GENERAL});
  }
  VkSubpassDescription part{};
  part.colorAttachmentCount = colors;
  part.pColorAttachments = references.data();
  part.pDepthStencilAttachment = &references[colors];
  const VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, colors + 1, attachments.data(), 1, &part, 0, nullptr};
  check(VK(vkCreateRenderPass)(g_device, &info, nullptr, &made[colors]), "vkCreateRenderPass");
  return made[colors];
}

VkResult compile(const Shader& vertex, const Shader* pixel, const Shader* geometry = nullptr) {
  std::vector<VkDescriptorSetLayout> sets;
  std::vector<const Shader*> all{&vertex};
  if (pixel || geometry) all.push_back(pixel);  // each stage has its set, also one that is not there
  if (geometry) all.push_back(geometry);
  VkPipelineLayout layout = layoutOf(all, sets);
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkResult r;
  std::vector<VkPipelineShaderStageCreateInfo> stages;
  if (vertex.model == 5) {
    stages.push_back(stage(vertex, VK_SHADER_STAGE_COMPUTE_BIT));
    const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0, stages[0], layout, VK_NULL_HANDLE, -1};
    r = VK(vkCreateComputePipelines)(g_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
  } else {
    stages.push_back(stage(vertex, VK_SHADER_STAGE_VERTEX_BIT));
    if (pixel) stages.push_back(stage(*pixel, VK_SHADER_STAGE_FRAGMENT_BIT));
    if (geometry) stages.push_back(stage(*geometry, VK_SHADER_STAGE_GEOMETRY_BIT));
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (auto& [location, format] : vertex.attributes) if (vertex.inputs.count(location)) attributes.push_back({location, 0, format, 0});
    const VkVertexInputBindingDescription buffer{0, 64, VK_VERTEX_INPUT_RATE_VERTEX};
    const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 1, &buffer, uint32_t(attributes.size()), attributes.data()};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{};
    samples.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{};
    depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth.depthTestEnable = depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_GREATER;
    const uint32_t colors = pixel && !pixel->outputs.empty() ? *pixel->outputs.rbegin() + 1 : 0;
    const std::vector<VkPipelineColorBlendAttachmentState> blend(colors, {VK_FALSE, {}, {}, {}, {}, {}, {}, 15});
    const VkPipelineColorBlendStateCreateInfo blends{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, {}, colors, blend.data(), {}};
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, states};
    const VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, nullptr, 0, uint32_t(stages.size()), stages.data(), &input, &assembly, nullptr, &viewport, &raster, &samples, &depth, &blends,
                                            &dynamic, layout, passWith(colors), 0, VK_NULL_HANDLE, -1};
    r = VK(vkCreateGraphicsPipelines)(g_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
  }
  if (pipeline) VK(vkDestroyPipeline)(g_device, pipeline, nullptr);
  for (auto& s : stages) VK(vkDestroyShaderModule)(g_device, s.module, nullptr);
  VK(vkDestroyPipelineLayout)(g_device, layout, nullptr);
  for (auto s : sets) VK(vkDestroyDescriptorSetLayout)(g_device, s, nullptr);
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  void* library = argc == 3 ? dlopen(argv[1], RTLD_NOW) : nullptr;
  if (!library) return fprintf(stderr, "usage: compile-shaders <driver> <folder>\n%s\n", argc == 3 ? dlerror() : ""), 1;
  for (const char* name : {"vk_icdGetInstanceProcAddr", "vkGetInstanceProcAddr"}) if (!g_find) g_find = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, name));
  const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, nullptr, 0, nullptr, 0, VK_API_VERSION_1_1};
  const VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
  check(VK(vkCreateInstance)(&instance, nullptr, &g_instance), "vkCreateInstance");
  VkPhysicalDevice gpu;
  uint32_t count = 1;
  if (VK(vkEnumeratePhysicalDevices)(g_instance, &count, &gpu) < 0 || !count) return fprintf(stderr, "the driver has no device\n"), 1;
  VkPhysicalDeviceProperties p;
  VK(vkGetPhysicalDeviceProperties)(gpu, &p);
  VkPhysicalDeviceFeatures features;
  VK(vkGetPhysicalDeviceFeatures)(gpu, &features);
  uint32_t n = 0;
  VK(vkEnumerateDeviceExtensionProperties)(gpu, nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> extensions(n);
  VK(vkEnumerateDeviceExtensionProperties)(gpu, nullptr, &n, extensions.data());
  const char* const layers = "VK_EXT_shader_viewport_index_layer";
  const bool layer = std::any_of(extensions.begin(), extensions.end(), [&](auto& e) { return !strcmp(e.extensionName, layers); });
  printf("%s, Vulkan %u.%u.%u, BC textures: %s, layers from vertex shaders: %s\n", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
         features.textureCompressionBC ? "yes" : "no", layer ? "yes" : "no");
  const float priority = 1;
  const VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
  const VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &queue, 0, nullptr, layer ? 1u : 0u, &layers, &features};
  check(VK(vkCreateDevice)(gpu, &device, nullptr, &g_device), "vkCreateDevice");

  const monarch_vulkan::ShaderAbilities can{bool(features.shaderStorageImageWriteWithoutFormat), bool(features.shaderStorageImageReadWithoutFormat), layer};
  std::vector<Shader> vertex, pixel, compute, geometry;
  std::vector<std::filesystem::path> files;
  for (auto& f : std::filesystem::directory_iterator(argv[2])) files.push_back(f.path());
  std::sort(files.begin(), files.end());
  for (auto& f : files) {
    std::vector<uint32_t> code(std::filesystem::file_size(f) / 4);
    FILE* in = fopen(f.c_str(), "rb");
    const size_t words = in ? fread(code.data(), 4, code.size(), in) : 0;
    if (in) fclose(in);
    if (auto repaired = monarch_vulkan::repairShader(code.data(), words, can); !repaired.empty()) code = std::move(repaired);
    Shader s = look(f.filename(), code, 0);
    if (s.model == 4) s = look(f.filename(), std::move(code), 1);
    if (s.model == 3) s = look(f.filename(), std::move(code), 2);
    if (s.model == 3) geometry.push_back(std::move(s));
    else if (s.model == 0) vertex.push_back(std::move(s));
    else if (s.model == 4) pixel.push_back(std::move(s));
    else if (s.model == 5) compute.push_back(std::move(s));
  }
  printf("%zu vertex, %zu geometry, %zu pixel and %zu compute shaders\n", vertex.size(), geometry.size(), pixel.size(), compute.size());

  int refused = 0;
  auto test = [&](const Shader& first, const Shader* second, const Shader* between = nullptr) {
    if (const VkResult r = compile(first, second, between)) refused++, printf("refused with %d: %s %s %s\n", int(r), first.name.c_str(), between ? between->name.c_str() : "", second ? second->name.c_str() : "");
    fflush(stdout);
  };
  const auto began = std::chrono::steady_clock::now();
  for (auto& s : vertex) test(s, nullptr);
  for (auto& s : compute) test(s, nullptr);
  for (auto& s : pixel) {
    auto missing = [&](const Shader& v) { return std::count_if(s.inputs.begin(), s.inputs.end(), [&](uint32_t l) { return !v.outputs.count(l); }); };
    if (vertex.empty()) break;
    Shader before = *std::min_element(vertex.begin(), vertex.end(), [&](auto& a, auto& b) { return missing(a) < missing(b); });
    if (auto linked = monarch_vulkan::withOutputsFor(s.code, before.code); !linked.empty()) before.code = std::move(linked);
    test(before, &s);
  }
  int triples = 0;
  for (auto& g : geometry) {
    auto missing = [&](const Shader& v) { return std::count_if(g.inputs.begin(), g.inputs.end(), [&](uint32_t l) { return !v.outputs.count(l) || v.attributes.at(l) != g.attributes.at(l); }); };
    if (vertex.empty()) break;
    const Shader& before = *std::min_element(vertex.begin(), vertex.end(), [&](auto& a, auto& b) { return std::pair(missing(a), a.outputs.size()) < std::pair(missing(b), b.outputs.size()); });
    test(before, nullptr, &g), triples++;
    for (auto& s : pixel) if (s.readsLayer && std::includes(g.outputs.begin(), g.outputs.end(), s.inputs.begin(), s.inputs.end())) test(before, &s, &g), triples++;
  }
  printf("%d pipelines with a geometry shader\n", triples);
  printf("%d refused, %.0f s\n", refused, std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
  return refused != 0;
}
