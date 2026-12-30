#include "glx.h"

namespace monarch_x11 {

// One for each kind of window. ANGLE, which Chromium draws with, picks a config by the visual alone
// and expects that there is only one.
const std::vector<GlConfig>& glConfigs(uint32_t visual24, uint32_t visual32) {
  static const std::vector<GlConfig> all{{0x100, visual24, 8, 24, 8, true}, {0x101, visual32, 8, 24, 8, true}};
  return all;
}

std::vector<uint32_t> glAttributes(const GlConfig& c) {
  constexpr uint32_t kNone = 0x8000, kAny = ~0u;
  return {
      0x800b, c.visual,                        // GLX_VISUAL_ID
      0x8013, c.id,                            // GLX_FBCONFIG_ID
      0x8012, 1,                               // GLX_X_RENDERABLE
      4, 1,                                    // GLX_RGBA
      0x8011, 1,                               // GLX_RENDER_TYPE: RGBA
      5, c.twoBuffers,                         // GLX_DOUBLEBUFFER
      6, 0,                                    // GLX_STEREO
      2, uint32_t(24 + c.alpha),               // GLX_BUFFER_SIZE
      3, 0,                                    // GLX_LEVEL
      7, 0,                                    // GLX_AUX_BUFFERS
      8, 8, 9, 8, 10, 8, 11, uint32_t(c.alpha),  // GLX_RED_SIZE ... GLX_ALPHA_SIZE
      14, 0, 15, 0, 16, 0, 17, 0,              // GLX_ACCUM_*
      12, uint32_t(c.depth), 13, uint32_t(c.stencil),
      0x22, 0x8002,                            // GLX_X_VISUAL_TYPE: TrueColor
      0x20, kNone, 0x23, kNone,                // GLX_CONFIG_CAVEAT, GLX_TRANSPARENT_TYPE
      0x25, kAny, 0x26, kAny, 0x27, kAny, 0x28, kAny, 0x24, 0,
      0x8060, 0x8063,                          // GLX_SWAP_METHOD_OML: undefined
      0x186a1, 0, 0x186a0, 0,                  // samples
      0x8010, 7,                               // GLX_DRAWABLE_TYPE: window, pixmap, pbuffer
      0x20d0, 1, 0x20d1, 1, 0x20d2, 0, 0x20d3, 7, 0x20d4, kAny,  // GLX_BIND_TO_TEXTURE_*
      0x8016, 0, 0x8017, 0, 0x8018, 0,         // the largest pbuffer
  };
}

std::vector<uint32_t> glVisual(const GlConfig& c) {
  return {c.visual, 4 /* TrueColor */, 1, 8, 8, 8, uint32_t(c.alpha), 0, 0, 0, 0, c.twoBuffers, 0, uint32_t(24 + c.alpha), uint32_t(c.depth), uint32_t(c.stencil), 0, 0};
}

}  // namespace monarch_x11
