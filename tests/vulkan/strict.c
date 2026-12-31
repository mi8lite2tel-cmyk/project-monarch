// A Vulkan library that refuses pipelines as the drivers of some phones do, and otherwise hands on to the
// real one. STRICT says what it does not like: "inputs" of the pixel shader that the vertex shader does not
// write, "names" in shaders, "arrays" of positions in geometry shaders, "layers" that pixel shaders read, "pixel" shaders
// and "compute" shaders that do something at all. If it "stops", the graphics processor does so at the first dispatch.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan_core.h>

static struct { VkShaderModule module; uint32_t locations, names, words, positions, layers; } known[1024];
static int count;
static PFN_vkGetInstanceProcAddr find;
static PFN_vkGetDeviceProcAddr findInDevice;
static PFN_vkCreateShaderModule createShader;
static PFN_vkCreateGraphicsPipelines createGraphics;
static PFN_vkCreateComputePipelines createCompute;
static PFN_vkCreateDevice createDevice;
static PFN_vkEnumerateDeviceExtensionProperties enumerate;
static PFN_vkBindBufferMemory bind;
static PFN_vkMapMemory map;
static PFN_vkCmdDispatch dispatch;
static PFN_vkQueueSubmit submit;

static int wants(const char* what) { return !strcmp(getenv("STRICT") ? getenv("STRICT") : "", what); }

static VkResult shader(VkDevice d, const VkShaderModuleCreateInfo* i, const VkAllocationCallbacks* a, VkShaderModule* out) {
  VkResult r = createShader(d, i, a, out);
  if (r || count == 1024) return r;
  known[count].module = *out;
  known[count].words = (uint32_t)(i->codeSize / 4);
  for (size_t at = 5; at < i->codeSize / 4; at += i->pCode[at] >> 16) {
    const uint32_t* w = i->pCode + at;
    if ((w[0] & 0xffff) == 5) known[count].names++;
    if ((w[0] & 0xffff) == 71 && w[2] == 11 && w[3] == 0) known[count].positions++;
    if ((w[0] & 0xffff) == 71 && w[2] == 11 && w[3] == 9) known[count].layers++;
    if ((w[0] & 0xffff) == 71 && w[2] == 30) known[count].locations |= 1u << w[3];  // tests/vulkan: only inputs or outputs of a kind
  }
  return count++, r;
}
static int look(VkShaderModule m) {
  for (int i = count - 1; i >= 0; i--) if (known[i].module == m) return i;
  abort();
}
static VkResult graphics(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* i, const VkAllocationCallbacks* a, VkPipeline* out) {
  int vertex = look(i->pStages[0].module), pixel = -1, geometry = -1;
  for (uint32_t n = 1; n < i->stageCount; n++) *(i->pStages[n].stage == VK_SHADER_STAGE_GEOMETRY_BIT ? &geometry : &pixel) = look(i->pStages[n].module);
  int bad = wants("names") && (known[vertex].names || (pixel >= 0 && known[pixel].names));
  bad |= wants("pixel") && pixel >= 0 && known[pixel].words > 60;
  bad |= wants("inputs") && pixel >= 0 && (known[pixel].locations & ~known[vertex].locations);
  bad |= (wants("arrays") || wants("layers")) && geometry >= 0 && known[geometry].positions;
  bad |= wants("layers") && pixel >= 0 && known[pixel].layers;
  return bad ? VK_ERROR_UNKNOWN : createGraphics(d, c, n, i, a, out);
}
static VkResult compute(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* i, const VkAllocationCallbacks* a, VkPipeline* out) {
  return wants("compute") && known[look(i->stage.module)].words > 60 ? VK_ERROR_UNKNOWN : createCompute(d, c, n, i, a, out);
}

// A graphics processor that leaves markers, up to where it stops. The numbers are there when the commands are recorded, not later.
static struct { VkBuffer buffer; VkDeviceMemory memory; uint32_t* at; } bound[64];
static int bounds, stopped;
static VkResult bindMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset) {
  if (bounds < 64 && !offset) bound[bounds].buffer = b, bound[bounds++].memory = m;
  return bind(d, b, m, offset);
}
static VkResult mapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** out) {
  VkResult r = map(d, m, offset, size, flags, out);
  for (int i = 0; !r && i < bounds; i++) if (bound[i].memory == m) bound[i].at = *out;
  return r;
}
static void marker(VkCommandBuffer c, VkPipelineStageFlagBits stage, VkBuffer b, VkDeviceSize offset, uint32_t n) {
  (void)c, (void)stage;
  for (int i = 0; !stopped && i < bounds; i++) if (bound[i].buffer == b) bound[i].at[offset / 4] = n;
}
static void run(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) { stopped = 1, dispatch(c, x, y, z); }
static VkResult lose(VkQueue q, uint32_t n, const VkSubmitInfo* i, VkFence f) { return stopped ? VK_ERROR_DEVICE_LOST : submit(q, n, i, f); }
static VkResult extensions(VkPhysicalDevice d, const char* layer, uint32_t* n, VkExtensionProperties* to) {
  const uint32_t room = to ? *n : 0;
  if (to) *n = room - 1;
  VkResult r = enumerate(d, layer, n, to);
  if (r) return r;
  if (to) to[*n] = (VkExtensionProperties){"VK_AMD_buffer_marker", 1};
  return ++*n, r;
}
static VkResult device(VkPhysicalDevice d, const VkDeviceCreateInfo* i, const VkAllocationCallbacks* a, VkDevice* out) {
  VkDeviceCreateInfo info = *i;
  const char* names[256];
  info.enabledExtensionCount = 0;
  info.ppEnabledExtensionNames = names;
  for (uint32_t n = 0; n < i->enabledExtensionCount && n < 256; n++)
    if (strcmp(i->ppEnabledExtensionNames[n], "VK_AMD_buffer_marker")) names[info.enabledExtensionCount++] = i->ppEnabledExtensionNames[n];
  return createDevice(d, &info, a, out);
}

static PFN_vkVoidFunction replace(const char* name, PFN_vkVoidFunction f) {
#define REPLACE(own, variable) if (f && !strcmp(name, "vk" #own)) return variable = (PFN_vk##own)f, (PFN_vkVoidFunction)
  REPLACE(CreateShaderModule, createShader) shader;
  REPLACE(CreateGraphicsPipelines, createGraphics) graphics;
  REPLACE(CreateComputePipelines, createCompute) compute;
  if (!wants("stops")) return f;
  if (!strcmp(name, "vkCmdWriteBufferMarkerAMD")) return (PFN_vkVoidFunction)marker;
  REPLACE(CreateDevice, createDevice) device;
  REPLACE(EnumerateDeviceExtensionProperties, enumerate) extensions;
  REPLACE(BindBufferMemory, bind) bindMemory;
  REPLACE(MapMemory, map) mapMemory;
  REPLACE(CmdDispatch, dispatch) run;
  REPLACE(QueueSubmit, submit) lose;
  return f;
}
static PFN_vkVoidFunction inDevice(VkDevice d, const char* name) { return replace(name, findInDevice(d, name)); }

__attribute__((visibility("default"))) PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance i, const char* name) {
  if (!find) find = (PFN_vkGetInstanceProcAddr)dlsym(dlopen(getenv("REAL_VULKAN"), RTLD_NOW), "vkGetInstanceProcAddr");
  PFN_vkVoidFunction f = replace(name, find(i, name));
  if (f && !strcmp(name, "vkGetDeviceProcAddr")) return findInDevice = (PFN_vkGetDeviceProcAddr)f, (PFN_vkVoidFunction)inDevice;
  return f;
}
