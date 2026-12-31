// A Vulkan library that refuses pipelines as the drivers of some phones do, and otherwise hands on to the
// real one. STRICT says what it does not like: "inputs" of the pixel shader that the vertex shader does not
// write, "names" in shaders, "pixel" shaders and "compute" shaders that do something at all.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan_core.h>

static struct { VkShaderModule module; uint32_t locations, names, words; } known[1024];
static int count;
static PFN_vkGetInstanceProcAddr find;
static PFN_vkGetDeviceProcAddr findInDevice;
static PFN_vkCreateShaderModule createShader;
static PFN_vkCreateGraphicsPipelines createGraphics;
static PFN_vkCreateComputePipelines createCompute;

static int wants(const char* what) { return !strcmp(getenv("STRICT") ? getenv("STRICT") : "", what); }

static VkResult shader(VkDevice d, const VkShaderModuleCreateInfo* i, const VkAllocationCallbacks* a, VkShaderModule* out) {
  VkResult r = createShader(d, i, a, out);
  if (r || count == 1024) return r;
  known[count].module = *out;
  known[count].words = (uint32_t)(i->codeSize / 4);
  for (size_t at = 5; at < i->codeSize / 4; at += i->pCode[at] >> 16) {
    const uint32_t* w = i->pCode + at;
    if ((w[0] & 0xffff) == 5) known[count].names++;
    if ((w[0] & 0xffff) == 71 && w[2] == 30) known[count].locations |= 1u << w[3];  // tests/vulkan: only inputs or outputs of a kind
  }
  return count++, r;
}
static int look(VkShaderModule m) {
  for (int i = count - 1; i >= 0; i--) if (known[i].module == m) return i;
  abort();
}
static VkResult graphics(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* i, const VkAllocationCallbacks* a, VkPipeline* out) {
  int vertex = look(i->pStages[0].module), pixel = i->stageCount > 1 ? look(i->pStages[1].module) : -1;
  int bad = wants("names") && (known[vertex].names || (pixel >= 0 && known[pixel].names));
  bad |= wants("pixel") && pixel >= 0 && known[pixel].words > 60;
  bad |= wants("inputs") && pixel >= 0 && (known[pixel].locations & ~known[vertex].locations);
  return bad ? VK_ERROR_UNKNOWN : createGraphics(d, c, n, i, a, out);
}
static VkResult compute(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* i, const VkAllocationCallbacks* a, VkPipeline* out) {
  return wants("compute") && known[look(i->stage.module)].words > 60 ? VK_ERROR_UNKNOWN : createCompute(d, c, n, i, a, out);
}

static PFN_vkVoidFunction replace(const char* name, PFN_vkVoidFunction f) {
#define REPLACE(own, variable) if (f && !strcmp(name, "vk" #own)) return variable = (PFN_vk##own)f, (PFN_vkVoidFunction)
  REPLACE(CreateShaderModule, createShader) shader;
  REPLACE(CreateGraphicsPipelines, createGraphics) graphics;
  REPLACE(CreateComputePipelines, createCompute) compute;
  return f;
}
static PFN_vkVoidFunction inDevice(VkDevice d, const char* name) { return replace(name, findInDevice(d, name)); }

__attribute__((visibility("default"))) PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance i, const char* name) {
  if (!find) find = (PFN_vkGetInstanceProcAddr)dlsym(dlopen(getenv("REAL_VULKAN"), RTLD_NOW), "vkGetInstanceProcAddr");
  PFN_vkVoidFunction f = replace(name, find(i, name));
  if (f && !strcmp(name, "vkGetDeviceProcAddr")) return findInDevice = (PFN_vkGetDeviceProcAddr)f, (PFN_vkVoidFunction)inDevice;
  return f;
}
