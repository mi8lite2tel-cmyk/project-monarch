// Shaders of games for PCs, made to keep to the rules of Vulkan.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace monarch_vulkan {

struct alignas(4) ShaderAbilities {  // fits into an atomic
  bool writeAny, readAny;  // images without a declared format
  bool layer;              // a vertex shader may choose the layer to draw to
};

// The shader with its words changed, or nothing if it may stay as it is.
std::vector<uint32_t> repairShader(const uint32_t* code, size_t words, const ShaderAbilities& can);

}  // namespace monarch_vulkan
