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

// The shader before the pixel shader, with an output more for each input of the pixel shader that nothing
// is written to. Or nothing if it has all of them. Such an input has no defined value; now it is 0.
std::vector<uint32_t> withOutputsFor(const std::vector<uint32_t>& pixel, const std::vector<uint32_t>& before);

// The geometry shader as glslang would write it: the position in a block, one corner read at a time, "main" as
// its name. Compilers of HLSL write it in other ways, which drivers of phones have seen less often. With
// `layerAt` it also hands the layer on in that location. Nothing if it is no such shader.
std::vector<uint32_t> plainGeometry(const std::vector<uint32_t>& code, uint32_t layerAt = ~0u);
// The pixel shader gets the layer from there.
std::vector<uint32_t> withLayerFrom(uint32_t location, const std::vector<uint32_t>& pixel);
// The first location behind all that the inputs and outputs use.
uint32_t freeLocation(const std::vector<uint32_t>& code);

// Without parts that a driver may stumble over.
enum Parts : uint32_t { kNames = 1, kPrecision = 2, kExactness = 4, kStraight = 8 /* noperspective */ };
std::vector<uint32_t> without(uint32_t parts, const std::vector<uint32_t>& code);

// A shader that does nothing: 0 vertex, 4 fragment, 5 compute, as SPIR-V counts them.
std::vector<uint32_t> emptyShader(uint32_t model);

}  // namespace monarch_vulkan
