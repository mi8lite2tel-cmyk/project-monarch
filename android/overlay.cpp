#include "overlay.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace monarch_app {
namespace {

constexpr int kLines = 720;  // the controls need no more, Android scales them to the screen

}  // namespace

uint32_t* Overlay::Layer::begin(int w, int h, int& stride) {
  if (w != width || h != height) {
    for (auto& b : buffers) if (b) AHardwareBuffer_release(std::exchange(b, nullptr));
    width = w, height = h;
  }
  next = (next + 1) % 3;
  AHardwareBuffer*& b = buffers[next];
  if (!b) {
    AHardwareBuffer_Desc want{};
    want.width = uint32_t(w);
    want.height = uint32_t(h);
    want.layers = 1;
    want.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    want.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    if (AHardwareBuffer_allocate(&want, &b)) return b = nullptr, nullptr;
  }
  AHardwareBuffer_Desc has;
  AHardwareBuffer_describe(b, &has);
  stride = int(has.stride);
  void* at = nullptr;
  return AHardwareBuffer_lock(b, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &at) ? nullptr : static_cast<uint32_t*>(at);
}

void Overlay::Layer::end(ASurfaceTransaction* t) {
  int written = -1;
  AHardwareBuffer_unlock(buffers[next], &written);
  ASurfaceTransaction_setBuffer(t, control, buffers[next], written);
  ASurfaceTransaction_setBufferTransparency(t, control, ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT);
}

void Overlay::Layer::drop() {
  if (!control) return;
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  ASurfaceTransaction_reparent(t, control, nullptr);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
  ASurfaceControl_release(std::exchange(control, nullptr));
}

void Overlay::set(ANativeWindow* window) {
  still_.drop();
  knob_.drop();
  lastWidth_ = 0;
  if (!window) return;
  still_.control = ASurfaceControl_createFromWindow(window, "Monarch controls");
  knob_.control = ASurfaceControl_createFromWindow(window, "Monarch stick");
  if (!still_.control || !knob_.control) fprintf(stderr, "monarch: Android gives no place for the controls\n");
}

void Overlay::show(const Controls& controls, int screenWidth, int screenHeight) {
  if (!still_.control || !knob_.control || !controls.any() || screenWidth <= screenHeight) return;
  const Controls::Shown now = controls.shown();
  const bool first = lastWidth_ != screenWidth || lastHeight_ != screenHeight;
  if (!first && now == last_) return;
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  Controls::Shown a = now, b = last_;
  a.knobX = a.knobY = b.knobX = b.knobY = 0;
  bool drawn = true;
  if (first || a != b) {
    const int height = std::min(kLines, screenHeight), width = screenWidth * height / screenHeight;
    int stride;
    if (uint32_t* pixels = still_.begin(width, height, stride)) {
      drawControls(controls, now, words_, pixels, width, height, stride, 0, 0, height);
      still_.end(t);
      ASurfaceTransaction_setGeometry(t, still_.control, {0, 0, width, height}, {0, 0, screenWidth, screenHeight}, ANATIVEWINDOW_TRANSFORM_IDENTITY);
      ASurfaceTransaction_setZOrder(t, still_.control, 1000);
      ASurfaceTransaction_setVisibility(t, still_.control, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    } else {
      drawn = false;
    }
  }
  const Control* stick = nullptr;
  for (auto& c : controls.all()) if (!c.code) stick = &c;
  if (stick) {
    const float unit = float(screenHeight), r = stick->radius * 0.42f * unit;
    if (first) {
      const int size = std::max(16, int(2 * r));
      int stride;
      if (uint32_t* pixels = knob_.begin(size, size, stride)) drawKnob(pixels, size, stride), knob_.end(t);
      else drawn = false;
      ASurfaceTransaction_setZOrder(t, knob_.control, 1001);
    }
    const int x = int((now.stickX + now.knobX * stick->radius * 0.6f) * unit - r), y = int((now.stickY + now.knobY * stick->radius * 0.6f) * unit - r);
    ASurfaceTransaction_setGeometry(t, knob_.control, {0, 0, knob_.width, knob_.height}, {x, y, x + knob_.width, y + knob_.height}, ANATIVEWINDOW_TRANSFORM_IDENTITY);
    ASurfaceTransaction_setVisibility(t, knob_.control, now.open ? ASURFACE_TRANSACTION_VISIBILITY_SHOW : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  }
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
  if (!drawn && first) fprintf(stderr, "monarch: no memory for the controls\n");
  lastWidth_ = screenWidth, lastHeight_ = screenHeight;
  last_ = now;
}

}  // namespace monarch_app
