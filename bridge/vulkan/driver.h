// What the parts of the ARM64 side of the Vulkan bridge share.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace monarch_vulkan {

#include "commands.numbers.inc"

PFN_vkVoidFunction driverFunction(uint32_t number);
#define VK(name) reinterpret_cast<PFN_##name>(monarch_vulkan::driverFunction(monarch_vulkan::k_##name))

// A copy of the structures that hang on one of the program, to change something in them.
// A structure that this bridge does not know ends the copy: from there on they stay as they are.
class Chain {
 public:
  template <class F> const void* copy(const void* chain, F change) {
    VkBaseOutStructure first = {}, *last = &first;
    first.pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(chain));
    for (auto* p = static_cast<const VkBaseInStructure*>(chain); p; p = p->pNext) {
      const size_t size = chainedSize(p->sType);
      if (!size) break;
      auto* own = reinterpret_cast<VkBaseOutStructure*>(copies_.emplace_back(new uint64_t[(size + 7) / 8]).get());
      memcpy(own, p, size);
      change(own);
      last->pNext = own;
      last = own;
    }
    return first.pNext;
  }

 private:
  std::vector<std::unique_ptr<uint64_t[]>> copies_;
};

// ---- textures.cpp: BC textures for drivers that do not have them

void lookForTextures(VkInstance instance);
// True if the call is done, else it goes on to the driver.
bool callForTextures(uint32_t function, const uint64_t* arguments, uint64_t& result);

// ---- pipelines.cpp: pipelines that the driver refuses

// `repaired` is empty if the driver got the shader as it was.
void rememberShader(VkShaderModule, const uint32_t* code, size_t words, std::vector<uint32_t> repaired);
bool callForPipelines(uint32_t function, const uint64_t* arguments, uint64_t& result);

}  // namespace monarch_vulkan
