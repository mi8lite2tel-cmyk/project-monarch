#include "screen.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace monarch_app {

// A window belongs to whoever drew into it first. After ANativeWindow_lock that is the
// processor, and Vulkan gets VK_ERROR_NATIVE_WINDOW_IN_USE_KHR. The NDK has no function
// to give a window back, but every driver does it through this table, the start of
// ANativeWindow in Android's system/window.h. It has been the same since Android 4.
struct WindowTable {
  int magic, version;
  void* reserved[4];
  void (*acquire)(void*);
  void (*release)(void*);
  uint32_t flags;
  int minSwapInterval, maxSwapInterval;
  float xdpi, ydpi;
  intptr_t oem[4];
  int (*setSwapInterval)(ANativeWindow*, int);
  void* old[3];
  int (*query)(const ANativeWindow*, int what, int* value);
  int (*perform)(ANativeWindow*, int operation, ...);
};

static void takeFromProcessor(ANativeWindow* w) {
  constexpr int kMagic = '_' << 24 | 'w' << 16 | 'n' << 8 | 'd', kDisconnect = 14, kProcessor = 2;
  auto* table = reinterpret_cast<const WindowTable*>(w);
  const int result = table->magic == kMagic ? table->perform(w, kDisconnect, kProcessor) : -1;
  if (result) fprintf(stderr, "monarch: the window stays with the processor (%d)\n", result);
}

constexpr int kSheetWidth = 2400, kSheetHeight = 460, kFace = 96;  // see keyboard.py

void Surface::set(ANativeWindow* w) {
  std::lock_guard lock(busy_);
  if (w) ANativeWindow_acquire(w), windows_++;
  if (window_) ANativeWindow_release(window_);
  window_ = w;
  drawn_ = false;
  arrived_.notify_all();
}

void Surface::size(int& width, int& height) {
  std::unique_lock lock(busy_);
  arrived_.wait(lock, [&] { return window_; });
  width = ANativeWindow_getWidth(window_);
  height = ANativeWindow_getHeight(window_);
}

void Surface::measured(int width, int height) {
  std::lock_guard lock(busy_);
  screenWidth_ = width;
  screenHeight_ = height;
}

void Surface::offerKeyboard(std::string pictures) {
  std::lock_guard lock(busy_);
  if (pictures.size() == 2 * kSheetWidth * kSheetHeight) pictures_ = std::move(pictures);
}

void Surface::showKeys(bool open, bool shifted, std::vector<Key> pressed) {
  std::lock_guard lock(busy_);
  open_ = open;
  shifted_ = shifted;
  pressed_ = std::move(pressed);
  keysWidth_ = 0;
}

Surface::Place Surface::place(float x, float y) {
  int width, height;
  monarch_x11::pictureSize(width, height);
  std::lock_guard lock(busy_);
  const Arrangement a = arrangement(width, height);
  const float inX = x * float(a.width) / float(screenWidth_), inY = y * float(a.height) / float(screenHeight_);
  const int atX = std::clamp(int(inX) - a.x, 0, width - 1), atY = std::clamp(int(inY) - a.y, 0, height - 1);
  if (a.keyboard && inY >= float(a.height - a.keyboard)) return {Place::Keys, atX, atY, inX / float(a.width), (inY - float(a.height - a.keyboard)) / float(a.keyboard)};
  const int size = buttonSize(a);
  if (!pictures_.empty() && !open_ && inX >= float(a.width - size) && std::abs(inY - float(a.height) / 2) <= float(size) / 2) return {Place::Button, atX, atY, 0, 0};
  return {Place::Picture, atX, atY, 0, 0};
}

void Surface::show(const uint32_t* pixels, int width, int height, int stride) {
  std::lock_guard lock(busy_);
  if (!window_ || forVulkan_) return;
  const Arrangement a = arrangement(width, height);
  ANativeWindow_setBuffersGeometry(window_, a.width, a.height, WINDOW_FORMAT_RGBX_8888);  // Android scales it to the screen
  ANativeWindow_Buffer b;
  if (ANativeWindow_lock(window_, &b, nullptr)) return;
  drawn_ = true;
  constexpr uint32_t kBlack = 0xff000000;
  const int picture = b.height - a.keyboard, wide = std::min(width, b.width - a.x);
  for (int y = 0; y < picture; y++) {
    uint32_t* to = static_cast<uint32_t*>(b.bits) + size_t(y) * size_t(b.stride);
    if (y < a.y || y >= a.y + height) { std::fill_n(to, b.width, kBlack); continue; }
    const uint32_t* from = pixels + size_t(y - a.y) * size_t(stride);
    std::fill_n(to, a.x, kBlack);
    std::fill(to + a.x + wide, to + b.width, kBlack);
    to += a.x;
    for (int x = 0; x < wide; x++) to[x] = kBlack | (from[x] & 0xff) << 16 | (from[x] & 0xff00) | (from[x] >> 16 & 0xff);
  }
  if (a.keyboard && !pictures_.empty()) {
    if (keysWidth_ != b.width) drawKeys(b.width, a.keyboard);
    for (int y = 0; y < a.keyboard; y++) memcpy(static_cast<uint32_t*>(b.bits) + size_t(picture + y) * size_t(b.stride), &keys_[size_t(y) * size_t(b.width)], size_t(b.width) * 4);
  } else if (!pictures_.empty()) {
    const int size = buttonSize(a);
    drawButton(b, b.width - size, (b.height - size) / 2, size);
  }
  ANativeWindow_unlockAndPost(window_);
}

static uint32_t mix(uint32_t a, uint32_t b, int part) {  // part of b, up to 256
  uint32_t r = 0xff000000;
  for (int s = 0; s < 24; s += 8) r |= uint32_t((int(a >> s & 255) * (256 - part) + int(b >> s & 255) * part) >> 8) << s;
  return r;
}

void Surface::drawKeys(int width, int height) {
  constexpr uint32_t kGround = 0x120f0e, kKey = 0x362e2b, kHeld = 0x2b89b8, kSign = 0xdae7ec;  // blue comes first
  keys_.resize(size_t(width) * size_t(height));
  keysWidth_ = width;
  const auto* sheet = reinterpret_cast<const uint8_t*>(pictures_.data()) + (shifted_ ? kSheetWidth * kSheetHeight : 0);
  for (int y = 0; y < height; y++) {
    const float at = (float(y) + 0.5f) / float(height), fromY = std::clamp(at * kSheetHeight - 0.5f, 0.f, float(kSheetHeight - 1) - 0.01f);
    const int row = int(fromY);
    for (int x = 0; x < width; x++) {
      const float across = (float(x) + 0.5f) / float(width), fromX = std::clamp(across * kSheetWidth - 0.5f, 0.f, float(kSheetWidth - 1) - 0.01f);
      const int column = int(fromX);
      const uint8_t* p = sheet + row * kSheetWidth + column;
      const float right = fromX - float(column), down = fromY - float(row);
      const int v = int((float(p[0]) * (1 - right) + float(p[1]) * right) * (1 - down) + (float(p[kSheetWidth]) * (1 - right) + float(p[kSheetWidth + 1]) * right) * down);
      uint32_t key = kKey;
      for (auto& k : pressed_) if (across >= k.x && across < k.x + k.width && at >= k.y && at < k.y + k.height) key = kHeld;
      keys_[size_t(y) * size_t(width) + size_t(x)] = v < kFace ? mix(kGround, key, v * 256 / kFace) : mix(key, kSign, (v - kFace) * 256 / (255 - kFace));
    }
  }
}

// A small keyboard with some of the picture behind it.
void Surface::drawButton(ANativeWindow_Buffer& b, int left, int top, int size) {
  for (int y = 0; y < size; y++) {
    uint32_t* to = static_cast<uint32_t*>(b.bits) + size_t(top + y) * size_t(b.stride) + left;
    for (int x = 0; x < size; x++) {
      const int column = x * 28 / size, row = y * 28 / size;  // the drawing has 28 x 28 fields
      const bool dot = row >= 9 && row < 16 && (row - 9) % 4 < 2 && column >= 5 && column < 23 && (column - 5) % 4 < 2, space = row >= 17 && row < 19 && column >= 9 && column < 19;
      to[x] = dot || space ? mix(to[x], 0xdae7ec, 200) : mix(to[x], 0x120f0e, 150);
    }
  }
}

uint32_t Surface::nativeNumber() {
  std::lock_guard lock(busy_);
  return window_ ? windows_ : 0;
}

monarch_x11::Screen::Native Surface::nativeWindow(std::chrono::nanoseconds longest) {
  std::unique_lock lock(busy_);
  if (!arrived_.wait_for(lock, longest, [&] { return window_; })) return {};
  forVulkan_ = true;
  if (std::exchange(drawn_, false)) takeFromProcessor(window_);
  ANativeWindow_acquire(window_);
  return {window_, windows_};
}

void Surface::nativeSize(int& width, int& height) {
  std::lock_guard lock(busy_);
  width = screenWidth_;
  height = screenHeight_;
}

}  // namespace monarch_app
