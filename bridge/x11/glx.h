// What the server tells about OpenGL. Programs in other processes bring their own OpenGL (Mesa),
// which draws by itself and sends finished pictures; it only wants to agree with the server on
// the kinds of windows and on numbers for contexts.
#pragma once
#include <cstdint>
#include <vector>

namespace monarch_x11 {

struct GlConfig {
  uint32_t id, visual;
  int alpha, depth, stencil;
  bool twoBuffers;
};
const std::vector<GlConfig>& glConfigs(uint32_t visual24, uint32_t visual32);
// Pairs of an attribute and its value, as many for every config.
std::vector<uint32_t> glAttributes(const GlConfig&);
// The older form: 18 values in a fixed order.
std::vector<uint32_t> glVisual(const GlConfig&);

}  // namespace monarch_x11
