// Pipelines. A driver may refuse one that others take, and tells no more than VK_ERROR_UNKNOWN. Games
// end then. The bridge knows both shaders and their surroundings, so it can do more:
//
// - Before the driver sees them, the vertex shader writes all that the pixel shader reads (shaders.cpp).
// - If the driver refuses, it gets the same in other words: without names, notes on precision and so on.
// - A geometry shader is written once more, as another compiler would (shaders.cpp).
// - If nothing helps, the game gets a pipeline that draws nothing. It goes on, and the log says which
//   shaders it was, what surrounded them and which half the driver does not want.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

#include "../../runtime/internal.h"
#include "driver.h"
#include "shaders.h"

namespace monarch_vulkan {
namespace {

struct Shader {
  uint32_t name;                          // a number made from its words
  std::vector<uint32_t> code, original;  // `original` only if the bridge has changed it
};
using Known = std::shared_ptr<const Shader>;

std::mutex g_busy;
std::unordered_map<uint64_t, Known> g_shaders;
std::unordered_map<uint64_t, std::string> g_passes;  // what render passes look like, for the log
std::unordered_map<uint64_t, std::string> g_names;   // of pipelines
thread_local std::string t_name;                     // of the one that was made last
std::atomic<uint64_t> g_making = 0;                  // the shaders of the pipeline that is being made

uint64_t key(auto handle) { return reinterpret_cast<uint64_t>(handle); }

Known shaderOf(VkShaderModule m) {
  std::lock_guard lock(g_busy);
  const auto at = g_shaders.find(key(m));
  return at == g_shaders.end() ? nullptr : at->second;
}

std::string hex(uint32_t n) {
  char s[9];
  snprintf(s, sizeof s, "%08x", n);
  return s;
}

// If the driver itself breaks off, the log shall say at which shaders.
void onFault() {
  if (const char* name = callNow()) fprintf(stderr, "monarch: in the middle of %s\n", name);
  if (const uint64_t m = g_making) fprintf(stderr, "monarch: the driver was making a pipeline of the shaders %08x %08x\n", uint32_t(m >> 32), uint32_t(m));
}

class Module {  // for one pipeline
 public:
  Module(VkDevice device, const std::vector<uint32_t>& code) : device_(device) {
    const VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code.size() * 4, code.data()};
    if (VK(vkCreateShaderModule)(device, &info, nullptr, &module)) module = VK_NULL_HANDLE;
  }
  Module(const Module&) = delete;
  ~Module() { if (module) VK(vkDestroyShaderModule)(device_, module, nullptr); }
  VkShaderModule module = VK_NULL_HANDLE;

 private:
  VkDevice device_;
};
using Modules = std::vector<std::unique_ptr<Module>>;

// The same in other words. The one that helped last comes first the next time.
struct Variant { const char* name; uint32_t without; bool original; };
constexpr Variant kVariants[] = {
    {"without names", kNames, false}, {"without notes on precision", kNames | kPrecision, false}, {"without notes on exactness", kNames | kExactness, false},
    {"without all notes", kNames | kPrecision | kExactness, false}, {"as the game made them", 0, true}};
std::atomic<size_t> g_helped = 0;

bool refused(VkResult r) { return r < 0 && r != VK_ERROR_OUT_OF_HOST_MEMORY && r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_DEVICE_LOST; }

// Puts another module in the place of each shader; false if the driver does not take one.
template <class Change> bool change(VkDevice device, VkPipelineShaderStageCreateInfo* stages, uint32_t count, Modules& modules, Change to) {
  for (uint32_t i = 0; i < count; i++) {
    const Known s = shaderOf(stages[i].module);
    if (!s) return false;
    const std::vector<uint32_t> code = to(*s, stages[i]);
    if (code.empty()) continue;
    modules.push_back(std::make_unique<Module>(device, code));
    if (!modules.back()->module) return false;
    stages[i].module = modules.back()->module;
  }
  return true;
}

// Tries the variants with `create`, which gets the changed stages.
template <class Create> VkResult otherWords(VkDevice device, const std::vector<VkPipelineShaderStageCreateInfo>& stages, const std::string& name, Create create) {
  VkResult r = VK_ERROR_UNKNOWN;
  const size_t first = g_helped;
  for (size_t n = 0; n < std::size(kVariants); n++) {
    const size_t which = (first + n) % std::size(kVariants);
    const Variant& v = kVariants[which];
    auto changed = stages;
    Modules modules;
    bool same = v.original;
    if (!change(device, changed.data(), uint32_t(changed.size()), modules, [&](const Shader& s, auto&) {
          if (!v.original) return without(v.without, s.code);
          same &= s.original.empty();
          return s.original;
        }) || same) continue;
    r = create(changed);
    if (r) continue;
    g_helped = which;
    fprintf(stderr, "monarch: pipeline %s: the driver takes it %s\n", name.c_str(), v.name);
    return r;
  }
  return r;
}

// The same with the geometry shader in another form, from the smallest change to the largest.
template <class Create> VkResult otherGeometry(VkDevice device, const std::vector<VkPipelineShaderStageCreateInfo>& stages, const std::string& name, Create create) {
  constexpr uint32_t kAll = kNames | kPrecision | kExactness | kStraight;
  static constexpr struct { const char* name; uint32_t without; bool plain, hand; } kForms[] = {
      {"with a plain geometry shader", 0, true, false}, {"with a plain geometry shader and without all notes", kAll, true, false},
      {"with a plain geometry shader that hands on the layer", kAll, true, true}, {"without noperspective", kNames | kStraight, false, false}};
  static std::atomic<size_t> helped = 0;
  uint32_t location = 0;  // for the layer
  for (auto& s : stages) if (s.stage != VK_SHADER_STAGE_VERTEX_BIT) if (const Known k = shaderOf(s.module)) location = std::max(location, freeLocation(k->code));
  VkResult r = VK_ERROR_UNKNOWN;
  const size_t first = helped;
  for (size_t n = 0; n < std::size(kForms); n++) {
    const size_t which = (first + n) % std::size(kForms);
    const auto& form = kForms[which];
    auto changed = stages;
    Modules modules;
    bool same = false;
    if (!change(device, changed.data(), uint32_t(changed.size()), modules, [&](const Shader& s, VkPipelineShaderStageCreateInfo& stage) {
          std::vector<uint32_t> code = without(form.without, s.code);
          if (stage.stage == VK_SHADER_STAGE_GEOMETRY_BIT && form.plain) {
            code = plainGeometry(code, form.hand ? location : ~0u);
            same |= code.empty();
            stage.pName = "main";
          }
          if (stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT && form.hand) code = withLayerFrom(location, code), same |= code.empty();
          return code;
        }) || same) continue;
    r = create(changed);
    if (r) continue;
    helped = which;
    fprintf(stderr, "monarch: pipeline %s: the driver takes it %s\n", name.c_str(), form.name);
    return r;
  }
  return r;
}

// ---- what a pipeline is made of, for the log

std::string describe(const VkGraphicsPipelineCreateInfo& i) {
  std::string s;
  auto add = [&](const char* format, auto... v) {
    char part[128];
    snprintf(part, sizeof part, format, v...);
    s += part;
  };
  bool isDynamicDiscard = false;
  if (i.pDynamicState) {
    s += "dynamic";
    for (uint32_t n = 0; n < i.pDynamicState->dynamicStateCount; n++) add(" %u", unsigned(i.pDynamicState->pDynamicStates[n])), isDynamicDiscard |= i.pDynamicState->pDynamicStates[n] == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
  }
  if (auto* v = i.pVertexInputState) {
    s += "; attributes";
    for (uint32_t n = 0; n < v->vertexAttributeDescriptionCount; n++) {
      auto& a = v->pVertexAttributeDescriptions[n];
      add(" %u:%u@%u+%u", a.location, unsigned(a.format), a.binding, a.offset);
    }
    s += "; buffers";
    for (uint32_t n = 0; n < v->vertexBindingDescriptionCount; n++) add(" %u:%u%s", v->pVertexBindingDescriptions[n].binding, v->pVertexBindingDescriptions[n].stride, v->pVertexBindingDescriptions[n].inputRate ? "i" : "");
  }
  if (i.pInputAssemblyState) add("; topology %u", unsigned(i.pInputAssemblyState->topology));
  if (auto* r = i.pRasterizationState) {
    add("; polygons %u cull %u clamp %u bias %u%s", unsigned(r->polygonMode), unsigned(r->cullMode), r->depthClampEnable, r->depthBiasEnable, r->rasterizerDiscardEnable && !isDynamicDiscard ? " discard" : "");
    for (auto* n = static_cast<const VkBaseInStructure*>(r->pNext); n; n = n->pNext) add(" +%u", unsigned(n->sType));
    if (r->rasterizerDiscardEnable && !isDynamicDiscard) return s;
  }
  if (auto* m = i.pMultisampleState) add("; samples %u%s%s", unsigned(m->rasterizationSamples), m->alphaToCoverageEnable ? " alpha" : "", m->sampleShadingEnable ? " shading" : "");
  if (auto* d = i.pDepthStencilState) add("; depth %u%u op %u bounds %u stencil %u", d->depthTestEnable, d->depthWriteEnable, unsigned(d->depthCompareOp), d->depthBoundsTestEnable, d->stencilTestEnable);
  if (auto* b = i.pColorBlendState) {
    add("; colors%s", b->logicOpEnable ? " logic" : "");
    for (uint32_t n = 0; n < b->attachmentCount && b->pAttachments; n++) {
      auto& a = b->pAttachments[n];
      if (a.blendEnable) add(" %x(%u %u %u, %u %u %u)", a.colorWriteMask, unsigned(a.srcColorBlendFactor), unsigned(a.colorBlendOp), unsigned(a.dstColorBlendFactor), unsigned(a.srcAlphaBlendFactor), unsigned(a.alphaBlendOp), unsigned(a.dstAlphaBlendFactor));
      else add(" %x", a.colorWriteMask);
    }
  }
  for (auto* n = static_cast<const VkBaseInStructure*>(i.pNext); n; n = n->pNext) add("; +%u", unsigned(n->sType));
  std::lock_guard lock(g_busy);
  const auto pass = g_passes.find(key(i.renderPass));
  add("; part %u of ", i.subpass);
  return s + (pass == g_passes.end() ? "an unknown pass" : pass->second);
}

template <class Info> std::string describePass(const Info& i) {
  std::string s = "a pass with";
  auto add = [&](const char* format, auto... v) {
    char part[64];
    snprintf(part, sizeof part, format, v...);
    s += part;
  };
  for (uint32_t n = 0; n < i.attachmentCount; n++) add(" %u:%ux%u", n, unsigned(i.pAttachments[n].format), unsigned(i.pAttachments[n].samples));
  for (uint32_t n = 0; n < i.subpassCount; n++) {
    auto& p = i.pSubpasses[n];
    s += ", part:";
    for (uint32_t c = 0; c < p.colorAttachmentCount; c++) add(" %d", int(p.pColorAttachments[c].attachment));
    if (p.pDepthStencilAttachment) add(" depth %d", int(p.pDepthStencilAttachment->attachment));
    for (uint32_t c = 0; c < p.inputAttachmentCount; c++) add(" reads %d", int(p.pInputAttachments[c].attachment));
    if (p.pResolveAttachments) s += " resolves";
  }
  for (auto* n = static_cast<const VkBaseInStructure*>(i.pNext); n; n = n->pNext) add(" +%u", unsigned(n->sType));
  return s;
}

// Names of pipelines that the driver took, some in one line: they tell what the refused ones have in common.
void accepted(const std::string& name) {
  static const bool wanted = getenv("MONARCH_VULKAN_REPORT");
  if (!wanted) return;
  static std::mutex busy;
  static std::string line;
  static int count = 0, all = 0;
  std::lock_guard lock(busy);
  line += " " + name;
  // The first ones at once: the game may end soon.
  if (++all > 16 && ++count < 16) return;
  fprintf(stderr, "monarch: pipelines of the driver:%s\n", line.c_str());
  line.clear();
  count = 0;
}

// ---- making them

VkResult makeGraphics(VkDevice device, VkPipelineCache cache, VkGraphicsPipelineCreateInfo info, VkPipeline* out) {
  auto create = [&](const VkGraphicsPipelineCreateInfo& i, VkPipelineCache with) { return VK(vkCreateGraphicsPipelines)(device, with, 1, &i, nullptr, out); };
  std::vector<VkPipelineShaderStageCreateInfo> stages(info.pStages, info.pStages + info.stageCount);
  info.pStages = stages.data();
  std::string name;
  bool geometry = false;
  Known before, pixel;
  size_t place = 0;
  uint64_t making = 0;
  for (size_t i = 0; i < stages.size(); i++) {
    const Known s = stages[i].module ? shaderOf(stages[i].module) : nullptr;
    if (!s) return create(info, cache);  // not made here
    name += (name.empty() ? "" : "-") + hex(s->name);
    making = making << 32 | s->name;
    if (stages[i].stage == VK_SHADER_STAGE_VERTEX_BIT) before = s, place = i;
    if (stages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) pixel = s;
    geometry |= stages[i].stage == VK_SHADER_STAGE_GEOMETRY_BIT;
  }
  g_making = making;
  t_name = name;
  Modules modules;
  std::vector<uint32_t> complete;
  if (before && pixel && stages.size() == 2) complete = withOutputsFor(pixel->code, before->code);
  if (!complete.empty()) {
    modules.push_back(std::make_unique<Module>(device, complete));
    if (modules[0]->module) stages[place].module = modules[0]->module;
    name += "+";  // for the log
  }
  VkResult r = create(info, cache);
  if (!refused(r)) return g_making = 0, r ? void() : accepted(name), r;

  static std::atomic<int> told = 0;
  const bool tell = told++ < 300;
  if (tell) fprintf(stderr, "monarch: the driver refuses pipeline %s with %d: %s\n", name.c_str(), int(r), describe(info).c_str());
  // First without what hangs on it, then with other shaders.
  VkGraphicsPipelineCreateInfo bare = info;
  bare.flags = 0;
  bare.basePipelineHandle = VK_NULL_HANDLE;
  VkResult again = create(bare, VK_NULL_HANDLE);
  if (!again) {
    fprintf(stderr, "monarch: pipeline %s: the driver takes it without a cache\n", name.c_str());
    return g_making = 0, again;
  }
  if (!complete.empty()) {  // the variants look modules up by the handles that the game has
    std::lock_guard lock(g_busy);
    g_shaders[key(stages[place].module)] = std::make_shared<Shader>(Shader{before->name, complete, before->original.empty() ? before->code : before->original});
  }
  auto withStages = [&](auto& changed) {
    bare.pStages = changed.data();
    return create(bare, VK_NULL_HANDLE);
  };
  static const char* const layers = getenv("MONARCH_VULKAN_LAYERS");
  if (geometry && !(layers && *layers == '0')) again = otherGeometry(device, stages, name, withStages);
  if (again) again = otherWords(device, stages, name, withStages);
  if (!complete.empty()) {
    std::lock_guard lock(g_busy);
    g_shaders.erase(key(stages[place].module));
  }
  if (!again) return g_making = 0, again;

  // Which half is it? And something that the game can go on with.
  VkPipelineRasterizationStateCreateInfo nothing = info.pRasterizationState ? *info.pRasterizationState : VkPipelineRasterizationStateCreateInfo{};
  nothing.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  nothing.pNext = nullptr;
  nothing.rasterizerDiscardEnable = VK_TRUE;
  Module noVertex(device, emptyShader(0)), noPixel(device, emptyShader(4));
  auto stage = [](VkShaderStageFlagBits kind, VkShaderModule m) { return VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, kind, m, "main", nullptr}; };
  auto works = [&](const VkGraphicsPipelineCreateInfo& i) {
    const VkResult result = create(i, VK_NULL_HANDLE);
    if (!result) VK(vkDestroyPipeline)(device, *out, nullptr);
    return result == VK_SUCCESS;
  };
  if (tell && geometry && pixel) {  // which of the three is it?
    VkGraphicsPipelineCreateInfo part = bare;
    auto fewer = stages;
    std::erase_if(fewer, [](auto& s) { return s.stage == VK_SHADER_STAGE_FRAGMENT_BIT; });
    fewer.push_back(stage(VK_SHADER_STAGE_FRAGMENT_BIT, noPixel.module));
    part.pStages = fewer.data();
    const bool emptyPixel = works(part);
    part.stageCount--;
    part.pRasterizationState = &nothing;
    const bool noPixels = works(part);
    fewer = stages;
    std::erase_if(fewer, [](auto& s) { return s.stage == VK_SHADER_STAGE_GEOMETRY_BIT; });
    part.stageCount = uint32_t(fewer.size());
    part.pStages = fewer.data();
    part.pRasterizationState = info.pRasterizationState;
    fprintf(stderr, "monarch: pipeline %s: with an empty pixel shader %s, without a pixel shader %s, without the geometry shader %s\n", name.c_str(), emptyPixel ? "works" : "fails", noPixels ? "works" : "fails", works(part) ? "works" : "fails");
  }
  if (tell && before && pixel && stages.size() == 2) {
    VkGraphicsPipelineCreateInfo half = bare;
    std::vector<VkPipelineShaderStageCreateInfo> withEmpty{stages[place], stage(VK_SHADER_STAGE_FRAGMENT_BIT, noPixel.module)};
    half.pStages = withEmpty.data();
    const bool emptyPixel = works(half);
    half.stageCount = 1;
    half.pRasterizationState = &nothing;
    const bool vertexAlone = works(half);
    fprintf(stderr, "monarch: pipeline %s: the vertex shader alone %s, with an empty pixel shader %s\n", name.c_str(), vertexAlone ? "works" : "fails", emptyPixel ? "works" : "fails");
  }
  const VkPipelineVertexInputStateCreateInfo noInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr};
  const VkPipelineInputAssemblyStateCreateInfo triangles{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
  const auto empty = stage(VK_SHADER_STAGE_VERTEX_BIT, noVertex.module);
  bare.pNext = nullptr;
  bare.stageCount = 1;
  bare.pStages = &empty;
  bare.pVertexInputState = &noInput;
  bare.pInputAssemblyState = &triangles;
  bare.pTessellationState = nullptr;
  bare.pRasterizationState = &nothing;
  again = create(bare, VK_NULL_HANDLE);
  g_making = 0;
  if (again) {
    fprintf(stderr, "monarch: pipeline %s: not even an empty one works: %d\n", name.c_str(), int(again));
    return r;
  }
  if (tell) fprintf(stderr, "monarch: pipeline %s draws nothing, the game goes on\n", name.c_str());
  return VK_SUCCESS;
}

VkResult makeCompute(VkDevice device, VkPipelineCache cache, VkComputePipelineCreateInfo info, VkPipeline* out) {
  auto create = [&](const VkComputePipelineCreateInfo& i, VkPipelineCache with) { return VK(vkCreateComputePipelines)(device, with, 1, &i, nullptr, out); };
  const Known shader = info.stage.module ? shaderOf(info.stage.module) : nullptr;
  if (!shader) return create(info, cache);
  const std::string name = hex(shader->name);
  g_making = shader->name;
  t_name = name;
  const VkResult r = create(info, cache);
  if (!refused(r)) return g_making = 0, r ? void() : accepted(name), r;
  fprintf(stderr, "monarch: the driver refuses pipeline %s with %d: compute%s\n", name.c_str(), int(r), info.stage.pSpecializationInfo ? " with constants" : "");
  info.flags = 0;
  info.basePipelineHandle = VK_NULL_HANDLE;
  VkResult again = otherWords(device, {info.stage}, name, [&](auto& changed) {
    VkComputePipelineCreateInfo other = info;
    other.stage = changed[0];
    return create(other, VK_NULL_HANDLE);
  });
  if (again) {
    Module nothing(device, emptyShader(5));
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, nothing.module, "main", nullptr};
    again = create(info, VK_NULL_HANDLE);
    fprintf(stderr, "monarch: pipeline %s %s\n", name.c_str(), again ? "fails, also an empty one" : "computes nothing, the game goes on");
  }
  g_making = 0;
  return again ? r : again;
}

// One after the other: then it is clear which one the driver does not want.
template <class Info, class Make> uint64_t makeAll(const uint64_t* a, Make make) {
  auto* infos = reinterpret_cast<const Info*>(a[3]);
  auto* out = reinterpret_cast<VkPipeline*>(a[5]);
  VkResult result = VK_SUCCESS;
  for (uint32_t i = 0; i < uint32_t(a[2]); i++) {
    Info info = infos[i];
    if ((info.flags & VK_PIPELINE_CREATE_DERIVATIVE_BIT) && info.basePipelineIndex >= 0) info.basePipelineHandle = out[info.basePipelineIndex], info.basePipelineIndex = -1;
    out[i] = VK_NULL_HANDLE;
    const VkResult r = make(reinterpret_cast<VkDevice>(a[0]), reinterpret_cast<VkPipelineCache>(a[1]), info, &out[i]);
    if (r) out[i] = VK_NULL_HANDLE, result = result < 0 ? result : r;
    else {
      std::lock_guard lock(g_busy);
      g_names[key(out[i])] = t_name;
    }
    if (r && (info.flags & VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT)) {
      std::fill(out + i, out + uint32_t(a[2]), VkPipeline(VK_NULL_HANDLE));
      break;
    }
  }
  return uint64_t(result);
}

}  // namespace

std::string pipelineName(uint64_t pipeline) {
  std::lock_guard lock(g_busy);
  const auto at = g_names.find(pipeline);
  return at == g_names.end() ? "?" : at->second;
}

void rememberShader(VkShaderModule module, const uint32_t* code, size_t words, std::vector<uint32_t> repaired) {
  monarch_runtime::g_onFault = onFault;
  auto s = std::make_shared<Shader>();
  uint32_t name = 2166136261u;  // FNV-1a over words
  for (size_t i = 0; i < words; i++) name = (name ^ code[i]) * 16777619u;
  s->name = name;
  std::vector<uint32_t> original(code, code + words);
  if (repaired.empty()) s->code = std::move(original);
  else s->code = std::move(repaired), s->original = std::move(original);
  std::lock_guard lock(g_busy);
  g_shaders[key(module)] = std::move(s);
}

bool callForPipelines(uint32_t function, const uint64_t* a, uint64_t& result) {
  switch (function) {
    case k_vkCreateGraphicsPipelines: return result = makeAll<VkGraphicsPipelineCreateInfo>(a, makeGraphics), true;
    case k_vkCreateComputePipelines: return result = makeAll<VkComputePipelineCreateInfo>(a, makeCompute), true;
    case k_vkDestroyShaderModule: {
      std::lock_guard lock(g_busy);
      g_shaders.erase(a[1]);
      return false;
    }
    case k_vkCreateRenderPass: case k_vkCreateRenderPass2: case k_vkCreateRenderPass2KHR: {
      auto* out = reinterpret_cast<VkRenderPass*>(a[3]);
      std::string text;
      if (function == k_vkCreateRenderPass) {
        auto* info = reinterpret_cast<const VkRenderPassCreateInfo*>(a[1]);
        result = uint64_t(VK(vkCreateRenderPass)(reinterpret_cast<VkDevice>(a[0]), info, nullptr, out));
        text = describePass(*info);
      } else {
        auto* info = reinterpret_cast<const VkRenderPassCreateInfo2*>(a[1]);
        result = uint64_t(reinterpret_cast<PFN_vkCreateRenderPass2>(driverFunction(function))(reinterpret_cast<VkDevice>(a[0]), info, nullptr, out));
        text = describePass(*info);
      }
      std::lock_guard lock(g_busy);
      if (!result) g_passes[key(*out)] = std::move(text);
      return true;
    }
    case k_vkDestroyRenderPass: {
      std::lock_guard lock(g_busy);
      g_passes.erase(a[1]);
      return false;
    }
  }
  return false;
}

}  // namespace monarch_vulkan
