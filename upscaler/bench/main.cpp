// Compares upscalers on a moving synthetic scene whose true picture is known.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "monarch_upscaler.h"
#include "scene_comp.h"
#include "vk.h"
#include "warp_comp.h"

#ifdef MONARCH_BENCH_ASR
#include <host/backends/vk/ffxm_vk.h>
#include <host/ffxm_fsr2.h>

#include "motion_comp.h"
#endif

namespace {

constexpr VkDescriptorType kUniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
constexpr VkDescriptorType kSampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
constexpr VkDescriptorType kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
constexpr VkFormat kFloat4 = VK_FORMAT_R16G16B16A16_SFLOAT;

struct Options {
  VkExtent2D display{1280, 720};
  float ratio = 2.0f;
  int frames = 120;
  int still = 40;        // frames before the camera starts moving
  float latency = 0.0f;  // seconds between the pose the game used and the moment the picture is seen
  float fps = 30.0f;
  bool turn_only = false;  // the camera turns but does not travel
  bool dynamic = false;  // change the render resolution while running
  bool validate = false;
  bool check = false;
  bool packed_output = false;  // with --speed: write 32-bit R11G11B10 instead of RGBA16F
  bool quality = false;  // UpscalerPreset::kQuality
  bool speed = false;    // only GPU time: no ground truth, no picture comparison
  std::string sgsr2;     // folder with compiled SGSR 2 shaders
  std::string dump;      // folder for pictures
  std::vector<int> dump_frames;
};

struct Vec3 {
  float x, y, z;
};
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

struct Camera {
  Vec3 pos, right, up, forward;
};

// Matches Camera and Scene in scene.comp (std140).
struct GpuCamera {
  float pos[4], right[4], up[4], forward[4];
};
struct SceneParams {
  GpuCamera cam, prev;
  float size[2], jitter[2];
  float time, prev_time, footprint;
  int32_t samples;
};

constexpr float kTanHalfX = 0.84f;  // 80 degrees
constexpr float kNear = 0.1f;

// Stands still first, then looks around about 45 degrees per second while driving forward.
Camera camera_at(float t, float start, bool turn_only) {
  const float m = std::max(t - start, 0.0f);
  const float yaw = 0.45f * std::sin(m * 1.75f);
  const float pitch = -0.06f + 0.05f * std::sin(m * 2.3f);
  Camera c;
  c.pos = {0, 1.9f, 0};
  if (!turn_only) c.pos = {1.2f * std::sin(m * 0.7f), 1.9f, 1.1f * m};
  c.forward = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
  c.right = {std::cos(yaw), 0, -std::sin(yaw)};
  c.up = cross(c.forward, c.right);
  return c;
}

GpuCamera pack(const Camera& c, float tan_y) {
  return {{c.pos.x, c.pos.y, c.pos.z, 0},
          {c.right.x, c.right.y, c.right.z, kTanHalfX},
          {c.up.x, c.up.y, c.up.z, tan_y},
          {c.forward.x, c.forward.y, c.forward.z, kNear}};
}

// Direction in view space of `a` expressed in view space of `b`, column-major.
void rotation_between(const Camera& a, const Camera& b, float (&out)[9]) {
  const Vec3 from[3] = {a.right, a.up, a.forward}, to[3] = {b.right, b.up, b.forward};
  for (int c = 0; c < 3; ++c) {
    for (int r = 0; r < 3; ++r) out[c * 3 + r] = dot(from[c], to[r]);
  }
}

// Clip space here is (x / tan_x, y / tan_y, near, z): reversed Z with an infinite far plane.
void clip_to_prev(const Camera& cur, const Camera& prev, float tan_y, float (&out)[16]) {
  float r[9];
  rotation_between(cur, prev, r);
  const Vec3 d{cur.pos.x - prev.pos.x, cur.pos.y - prev.pos.y, cur.pos.z - prev.pos.z};
  const float t[3] = {dot(d, prev.right), dot(d, prev.up), dot(d, prev.forward)};
  const float in[3] = {kTanHalfX, tan_y, 1.0f};
  const float scale[3] = {1.0f / kTanHalfX, 1.0f / tan_y, 1.0f};
  // view = (x * tan_x, y * tan_y, w), and w * near / z_clip = 1 carries the translation.
  float view[4][3];  // columns for clip x, y, z, w
  for (int i = 0; i < 3; ++i) {
    view[0][i] = r[0 + i] * in[0] * scale[i];
    view[1][i] = r[3 + i] * in[1] * scale[i];
    view[2][i] = t[i] / kNear * scale[i];
    view[3][i] = r[6 + i] * scale[i];
  }
  for (int c = 0; c < 4; ++c) {
    out[c * 4 + 0] = view[c][0];
    out[c * 4 + 1] = view[c][1];
    out[c * 4 + 2] = c == 2 ? 1.0f : 0.0f;
    out[c * 4 + 3] = view[c][2];
  }
}

float halton(int index, int base) {
  float f = 1.0f, r = 0.0f;
  for (; index > 0; index /= base) {
    f /= static_cast<float>(base);
    r += f * static_cast<float>(index % base);
  }
  return r;
}

struct Inputs {
  Image color, depth, velocity, cls, forward_depth;
};

struct FrameState {
  int index = 0;
  VkExtent2D render{};
  uint32_t middle_stamp = 0;  // timestamp a method may write between its passes
  float jitter[2]{};
  float clip_to_prev[16]{};
  float shown_to_rendered[9]{};
  bool still = false;
};

class Method {
 public:
  virtual ~Method() = default;
  virtual void record(const Inputs& in, const FrameState& f, const Image& out) = 0;
  virtual bool writes_middle_stamp() const { return false; }
  VkFormat output_format = kFloat4;
  std::string name;
};

class Bilinear : public Method {
 public:
  explicit Bilinear(Gpu& gpu) : gpu_(gpu) { name = "bilinear"; }
  void record(const Inputs& in, const FrameState& f, const Image& out) override {
    VkImageBlit b{};
    b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {int32_t(f.render.width), int32_t(f.render.height), 1};
    b.dstOffsets[1] = {int32_t(out.size.width), int32_t(out.size.height), 1};
    vkCmdBlitImage(gpu_.cmd, in.color.image, VK_IMAGE_LAYOUT_GENERAL, out.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                   VK_FILTER_LINEAR);
    full_barrier(gpu_.cmd);
  }

 private:
  Gpu& gpu_;
};

class Monarch : public Method {
 public:
  Monarch(Gpu& gpu, const Options& o, VkExtent2D max_render, bool fragment, bool late)
      : gpu_(gpu), fragment_(fragment), late_(late) {
    name = std::string("monarch") + (fragment ? "" : " (compute)") + (late ? " + late pose" : "");
    monarch::UpscalerCreateInfo ci;
    ci.physical_device = gpu.physical;
    ci.device = gpu.device;
    ci.max_render_size = max_render;
    ci.display_size = o.display;
    if (fragment && o.packed_output) output_format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    ci.output_format = output_format;
    ci.use_fragment = fragment;
    if (o.quality) ci.preset = monarch::UpscalerPreset::kQuality;
    upscaler_ = monarch::Upscaler::create(ci);
    if (!upscaler_) fail("cannot create the upscaler");
  }
  void record(const Inputs& in, const FrameState& f, const Image& out) override {
    monarch::UpscalerFrame u;
    u.color = in.color.view;
    u.depth = in.depth.view;
    u.velocity = in.velocity.view;
    u.color_layout = u.depth_layout = u.velocity_layout = VK_IMAGE_LAYOUT_GENERAL;
    u.output = out.view;
    u.timestamp_pool = gpu_.queries();
    u.timestamp_query = f.middle_stamp;
    u.render_size = f.render;
    std::copy(f.jitter, f.jitter + 2, u.jitter);
    std::copy(f.clip_to_prev, f.clip_to_prev + 16, u.clip_to_prev_clip);
    if (fragment_) move_image(gpu_.cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (!upscaler_->record(gpu_.cmd, u)) fail("record");
    if (late_ && !upscaler_->latch(f.shown_to_rendered)) fail("latch");
    if (fragment_) move_image(gpu_.cmd, out.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    full_barrier(gpu_.cmd);
  }

  bool writes_middle_stamp() const override { return true; }

 private:
  Gpu& gpu_;
  bool fragment_, late_;
  std::unique_ptr<monarch::Upscaler> upscaler_;
};

// The usual way to correct latency: finish the picture, then rotate it in a pass of its own.
class SeparateWarp : public Method {
 public:
  SeparateWarp(Gpu& gpu, const Options& o, VkExtent2D max_render)
      : gpu_(gpu), upscale_(gpu, o, max_render, true, false),
        warp_(gpu, std::vector<uint32_t>(std::begin(warp_comp), std::end(warp_comp)), {kUniform, kSampled, kStorage}) {
    name = "monarch + separate warp";
    uniforms_ = gpu.buffer(48, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    finished_ = gpu.image(kFloat4, o.display);
  }
  void record(const Inputs& in, const FrameState& f, const Image& out) override {
    upscale_.record(in, f, finished_);
    auto* columns = static_cast<float*>(uniforms_.data);
    for (int c = 0; c < 3; ++c) std::copy_n(f.shown_to_rendered + c * 3, 3, columns + c * 4);
    warp_.run({{kUniform, VK_NULL_HANDLE, VK_NULL_HANDLE, uniforms_.buffer},
               {kSampled, finished_.view, gpu_.linear}, {kStorage, out.view}}, out.size);
  }

 private:
  Gpu& gpu_;
  Monarch upscale_;
  Kernel warp_;
  Buffer uniforms_;
  Image finished_;
};

// Qualcomm's shaders, unmodified apart from descriptor numbers, driven as their README describes.
class Sgsr2 : public Method {
 public:
  Sgsr2(Gpu& gpu, const Options& o, VkExtent2D render, int passes)
      : gpu_(gpu), display_(o.display), passes_(passes), tan_y_(kTanHalfX * o.display.height / o.display.width) {
    name = "SGSR 2, " + std::to_string(passes) + " passes";
    const std::string dir = o.sgsr2 + "/" + std::to_string(passes) + "_";
    uniforms_ = gpu.buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    luma_ = gpu.image(VK_FORMAT_R32_UINT, render);
    motion_ = gpu.image(kFloat4, render);
    if (passes == 3) {
      convert_ = std::make_unique<Kernel>(gpu, read_spirv(dir + "convert.spv"),
                                          std::vector{kUniform, kSampled, kSampled, kSampled, kSampled, kStorage, kStorage});
      activate_ = std::make_unique<Kernel>(gpu, read_spirv(dir + "activate.spv"),
                                           std::vector{kUniform, kSampled, kSampled, kSampled, kStorage, kStorage});
      clip_ = gpu.image(kFloat4, render);
      for (Image& i : luma_history_) i = gpu.image(VK_FORMAT_R32_UINT, render);
    } else {
      convert_ = std::make_unique<Kernel>(gpu, read_spirv(dir + "convert.spv"),
                                          std::vector{kUniform, kSampled, kSampled, kSampled, kStorage, kStorage});
    }
    upscale_ = std::make_unique<Kernel>(gpu, read_spirv(dir + "upscale.spv"),
                                        std::vector{kUniform, kSampled, kSampled, kSampled, kStorage, kStorage});
    for (Image& i : history_) i = gpu.image(kFloat4, o.display);
  }

  void record(const Inputs& in, const FrameState& f, const Image& out) override {
    struct {
      uint32_t render[2], display[2];
      float render_rcp[2], display_rcp[2], jitter[2], pad[2];
      float clip_to_prev[16];
      float pre_exposure, fov, near_plane, min_lerp;
      uint32_t same_camera, reset;
    } p{};
    p.render[0] = f.render.width;
    p.render[1] = f.render.height;
    p.display[0] = display_.width;
    p.display[1] = display_.height;
    for (int i = 0; i < 2; ++i) {
      p.render_rcp[i] = 1.0f / static_cast<float>(p.render[i]);
      p.display_rcp[i] = 1.0f / static_cast<float>(p.display[i]);
      p.jitter[i] = f.jitter[i];
    }
    // They expect depth growing with distance: z' = w - z on both sides of the matrix.
    const float* m = f.clip_to_prev;
    for (int r = 0; r < 4; ++r) {
      auto row = [&](int c) { return r == 2 ? m[c * 4 + 3] - m[c * 4 + 2] : m[c * 4 + r]; };
      p.clip_to_prev[0 + r] = row(0);
      p.clip_to_prev[4 + r] = row(1);
      p.clip_to_prev[8 + r] = -row(2);
      p.clip_to_prev[12 + r] = row(3) + row(2);
    }
    p.pre_exposure = 1.0f;
    p.fov = tan_y_ * static_cast<float>(f.render.width) / static_cast<float>(f.render.height);
    p.near_plane = kNear;
    p.min_lerp = f.still ? 0.3f : 0.0f;
    p.same_camera = f.still;
    p.reset = f.index == 0;
    std::memcpy(uniforms_.data, &p, sizeof(p));

    const Slot u{kUniform, VK_NULL_HANDLE, VK_NULL_HANDLE, uniforms_.buffer};
    auto read = [&](const Image& i) { return Slot{kSampled, i.view, gpu_.linear}; };
    auto read_uint = [&](const Image& i) { return Slot{kSampled, i.view, gpu_.nearest}; };
    auto write = [](const Image& i) { return Slot{kStorage, i.view}; };
    const int cur = f.index & 1, prev = cur ^ 1;
    const Image* motion = &motion_;
    if (passes_ == 3) {
      convert_->run({u, read(in.color), read(in.color), read(in.forward_depth), read(in.velocity), write(luma_),
                     write(motion_)}, f.render);
      activate_->run({u, read_uint(luma_history_[prev]), read(motion_), read_uint(luma_), write(clip_),
                      write(luma_history_[cur])}, f.render);
      motion = &clip_;
    } else {
      convert_->run({u, read(in.color), read(in.forward_depth), read(in.velocity), write(motion_), write(luma_)},
                    f.render);
    }
    upscale_->run({u, read(history_[prev]), read(*motion), read_uint(luma_), write(history_[cur]), write(out)},
                  display_);
  }

 private:
  Gpu& gpu_;
  VkExtent2D display_;
  int passes_;
  float tan_y_;
  Buffer uniforms_;
  Image luma_, motion_, clip_;
  std::array<Image, 2> luma_history_, history_;
  std::unique_ptr<Kernel> convert_, activate_, upscale_;
};

#ifdef MONARCH_BENCH_ASR
// Arm Accuracy Super Resolution through its own Vulkan backend, best quality preset.
class ArmAsr : public Method {
 public:
  ArmAsr(Gpu& gpu, const Options& o, VkExtent2D render)
      : gpu_(gpu),
        fov_(2.0f * std::atan(kTanHalfX * static_cast<float>(o.display.height) / static_cast<float>(o.display.width))),
        frame_ms_(1000.0f / o.fps),
        fill_(gpu, std::vector<uint32_t>(std::begin(motion_comp), std::end(motion_comp)),
              {kUniform, kSampled, kSampled, kStorage}) {
    name = "Arm ASR, quality";
    uniforms_ = gpu.buffer(80, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    motion_ = gpu.image(VK_FORMAT_R16G16_SFLOAT, render);
    arm::VkDeviceContext device{gpu.device, gpu.physical, vkGetDeviceProcAddr};
    const size_t bytes = arm::ffxmGetScratchMemorySizeVK(gpu.physical, FFXM_FSR2_CONTEXT_COUNT);
    scratch_.resize(bytes / sizeof(uint64_t) + 1);
    arm::FfxmFsr2ContextDescription d{};
    ok(arm::ffxmGetInterfaceVK(&d.backendInterface, arm::ffxmGetDeviceVK(&device), scratch_.data(), bytes,
                               FFXM_FSR2_CONTEXT_COUNT));
    d.qualityMode = arm::FFXM_FSR2_SHADER_QUALITY_MODE_QUALITY;
    d.flags = arm::FFXM_FSR2_ENABLE_HIGH_DYNAMIC_RANGE | arm::FFXM_FSR2_ENABLE_DEPTH_INVERTED |
              arm::FFXM_FSR2_ENABLE_DEPTH_INFINITE | arm::FFXM_FSR2_ENABLE_AUTO_EXPOSURE;
    d.maxRenderSize = {render.width, render.height};
    d.displaySize = {o.display.width, o.display.height};
    ok(arm::ffxmFsr2ContextCreate(&context_, &d));
  }
  ~ArmAsr() override { arm::ffxmFsr2ContextDestroy(&context_); }

  void record(const Inputs& in, const FrameState& f, const Image& out) override {
    float p[20];
    std::copy_n(f.clip_to_prev, 16, p);
    p[16] = static_cast<float>(f.render.width);
    p[17] = static_cast<float>(f.render.height);
    p[18] = f.jitter[0];
    p[19] = f.jitter[1];
    std::memcpy(uniforms_.data, p, sizeof(p));
    fill_.run({{kUniform, VK_NULL_HANDLE, VK_NULL_HANDLE, uniforms_.buffer}, {kSampled, in.depth.view, gpu_.nearest},
               {kSampled, in.velocity.view, gpu_.nearest}, {kStorage, motion_.view}}, f.render);
    const std::array<const Image*, 3> inputs{&in.color, &in.depth, &motion_};
    const VkImageLayout general = VK_IMAGE_LAYOUT_GENERAL, read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    for (const Image* i : inputs) move_image(gpu_.cmd, i->image, general, read);

    arm::FfxmFsr2DispatchDescription d{};
    d.commandList = arm::ffxmGetCommandListVK(gpu_.cmd);
    d.color = resource(in.color, arm::FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    d.depth = resource(in.depth, arm::FFXM_SURFACE_FORMAT_R32_FLOAT, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = resource(motion_, arm::FFXM_SURFACE_FORMAT_R16G16_FLOAT, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    d.output = resource(out, arm::FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
    d.jitterOffset = {f.jitter[0], f.jitter[1]};
    d.motionVectorScale = {p[16], p[17]};
    d.renderSize = {f.render.width, f.render.height};
    d.frameTimeDelta = frame_ms_;
    d.preExposure = 1.0f;
    d.reset = f.index == 0;
    d.cameraNear = kNear;
    d.cameraFar = std::numeric_limits<float>::max();
    d.cameraFovAngleVertical = fov_;
    d.viewSpaceToMetersFactor = 1.0f;
    ok(arm::ffxmFsr2ContextDispatch(&context_, &d));
    for (const Image* i : inputs) move_image(gpu_.cmd, i->image, read, general);
    // The backend leaves the output where its last pass wrote it.
    move_image(gpu_.cmd, out.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, general);
  }

 private:
  static void ok(arm::FfxmErrorCode code) {
    if (code != arm::FFXM_OK) fail("Arm ASR error " + std::to_string(code));
  }
  static arm::FfxmResource resource(const Image& i, arm::FfxmSurfaceFormat format, arm::FfxmResourceStates state) {
    arm::FfxmResourceDescription d{};
    d.type = arm::FFXM_RESOURCE_TYPE_TEXTURE2D;
    d.format = format;
    d.width = i.size.width;
    d.height = i.size.height;
    d.depth = d.mipCount = 1;
    d.usage = state == arm::FFXM_RESOURCE_STATE_COMPUTE_READ
                  ? arm::FFXM_RESOURCE_USAGE_READ_ONLY
                  : static_cast<arm::FfxmResourceUsage>(arm::FFXM_RESOURCE_USAGE_RENDERTARGET |
                                                        arm::FFXM_RESOURCE_USAGE_UAV);
    return arm::ffxmGetResourceVK(i.image, d, nullptr, state);
  }

  Gpu& gpu_;
  float fov_, frame_ms_;
  Kernel fill_;
  Buffer uniforms_;
  Image motion_;
  std::vector<uint64_t> scratch_;
  arm::FfxmFsr2Context context_{};
};
#endif

float from_half(uint16_t h) {
  const int e = (h >> 10) & 31, m = h & 1023;
  const float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? INFINITY : std::ldexp(float(m + 1024), e - 25);
  return h & 0x8000 ? -v : v;
}

using Picture = std::vector<float>;  // display-referred RGB, 0..1

Picture read_picture(const Buffer& b, VkExtent2D size, bool hdr) {
  static const std::vector<float> table = [] {
    std::vector<float> t(65536);
    for (int i = 0; i < 65536; ++i) t[i] = from_half(uint16_t(i));
    return t;
  }();
  const auto* p = static_cast<const uint16_t*>(b.data);
  Picture out(size_t(size.width) * size.height * 3);
  for (size_t i = 0; i < out.size() / 3; ++i) {
    float c[3];
    for (int k = 0; k < 3; ++k) c[k] = std::max(table[p[i * 4 + k]], 0.0f);
    const float scale = hdr ? 1.0f / (1.0f + std::max({c[0], c[1], c[2]})) : 1.0f;
    for (int k = 0; k < 3; ++k) out[i * 3 + k] = std::sqrt(std::min(c[k] * scale, 1.0f));  // close to sRGB
  }
  return out;
}

double detail(const Picture& p, VkExtent2D size) {
  double sum = 0.0;
  for (size_t y = 0; y + 1 < size.height; ++y) {
    for (size_t x = 0; x + 1 < size.width; ++x) {
      const size_t i = (y * size.width + x) * 3 + 1;
      sum += std::fabs(p[i] - p[i + 3]) + std::fabs(p[i] - p[i + size.width * 3]);
    }
  }
  return sum;
}

void write_ppm(const std::string& path, const Picture& p, VkExtent2D size) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) fail("cannot write " + path);
  std::fprintf(f, "P6\n%u %u\n255\n", size.width, size.height);
  std::vector<uint8_t> bytes(p.size());
  for (size_t i = 0; i < p.size(); ++i) bytes[i] = uint8_t(p[i] * 255.0f + 0.5f);
  std::fwrite(bytes.data(), 1, bytes.size(), f);
  std::fclose(f);
}

enum Region { kStillAll, kMovingAll, kCar, kSmoke, kSign, kRegions };
const char* const kRegionNames[] = {"still", "moving", "car", "smoke", "sign"};

struct Score {
  double error[kRegions]{};
  double weight[kRegions]{};
  double flicker = 0.0, flicker_weight = 0.0;
  double detail = 0.0;  // sum of differences between neighbouring pixels
  double ms = 0.0;
  std::vector<double> times, first_pass_times;
  Picture last;
  double psnr(int r) const { return weight[r] > 0 ? -10.0 * std::log10(error[r] / weight[r]) : 0.0; }
  double flicker_level() const { return flicker_weight > 0 ? 255.0 * flicker / flicker_weight : 0.0; }
};

Options parse(int argc, char** argv) {
  Options o;
  auto value = [&](int& i) -> const char* {
    if (++i >= argc) fail(std::string("missing value for ") + argv[i - 1]);
    return argv[i];
  };
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--size") {
      if (std::sscanf(value(i), "%ux%u", &o.display.width, &o.display.height) != 2) fail("--size WIDTHxHEIGHT");
    } else if (a == "--ratio") {
      o.ratio = std::strtof(value(i), nullptr);
    } else if (a == "--frames") {
      o.frames = std::atoi(value(i));
    } else if (a == "--still") {
      o.still = std::atoi(value(i));
    } else if (a == "--latency-ms") {
      o.latency = std::strtof(value(i), nullptr) / 1000.0f;
    } else if (a == "--fps") {
      o.fps = std::strtof(value(i), nullptr);
    } else if (a == "--turn-only") {
      o.turn_only = true;
    } else if (a == "--dynamic") {
      o.dynamic = true;
    } else if (a == "--validate") {
      o.validate = true;
    } else if (a == "--check") {
      o.check = true;
    } else if (a == "--speed") {
      o.speed = true;
    } else if (a == "--quality") {
      o.quality = true;
    } else if (a == "--packed-output") {
      o.packed_output = true;
    } else if (a == "--sgsr2") {
      o.sgsr2 = value(i);
    } else if (a == "--dump") {
      o.dump = value(i);
    } else if (a == "--dump-frame") {
      o.dump_frames.push_back(std::atoi(value(i)));
    } else {
      fail("unknown option " + a);
    }
  }
  if (o.display.width < 64 || o.display.height < 64 || !(o.ratio >= 1.0f && o.ratio <= 4.0f) || o.frames < 2 ||
      !(o.fps > 0)) {
    fail("option out of range");
  }
  if (o.packed_output && !o.speed) fail("--packed-output needs --speed");
  if (o.speed && (o.check || !o.dump.empty())) fail("--speed does not produce pictures");
  return o;
}

}  // namespace

int main(int argc, char** argv) {
  const Options o = parse(argc, argv);
  Gpu gpu(o.validate);
  std::printf("device: %s\n", gpu.props.deviceName);
  const float tan_y = kTanHalfX * static_cast<float>(o.display.height) / static_cast<float>(o.display.width);
  const VkExtent2D max_render{uint32_t(std::lround(o.display.width / o.ratio)),
                              uint32_t(std::lround(o.display.height / o.ratio))};
  std::printf("%ux%u -> %ux%u, %d frames, latency %.0f ms\n", max_render.width, max_render.height, o.display.width,
              o.display.height, o.frames, o.latency * 1000);

  const std::vector<uint32_t> scene_code(std::begin(scene_comp), std::end(scene_comp));
  Kernel scene(gpu, scene_code, {kUniform, kStorage, kStorage, kStorage, kStorage, kStorage});
  const Buffer scene_uniforms[2] = {gpu.buffer(sizeof(SceneParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT),
                                    gpu.buffer(sizeof(SceneParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)};
  Inputs in, truth;
  for (Inputs* i : {&in, &truth}) {
    const VkExtent2D size = i == &in ? max_render : o.display;
    // With one sample per pixel the scene writes everything; the truth needs colour and class only.
    const VkExtent2D rest = i == &in ? max_render : VkExtent2D{1, 1};
    i->color = gpu.image(kFloat4, size);
    i->cls = gpu.image(VK_FORMAT_R8G8B8A8_UNORM, size);
    i->depth = gpu.image(VK_FORMAT_R32_SFLOAT, rest);
    i->forward_depth = gpu.image(VK_FORMAT_R32_SFLOAT, rest);
    i->velocity = gpu.image(VK_FORMAT_R16G16B16A16_UNORM, rest);
  }

  std::vector<std::unique_ptr<Method>> methods;
  methods.push_back(std::make_unique<Bilinear>(gpu));
  if (!o.sgsr2.empty() && !o.dynamic) {
    methods.push_back(std::make_unique<Sgsr2>(gpu, o, max_render, 2));
    methods.push_back(std::make_unique<Sgsr2>(gpu, o, max_render, 3));
  }
#ifdef MONARCH_BENCH_ASR
  if (!o.dynamic) methods.push_back(std::make_unique<ArmAsr>(gpu, o, max_render));
#endif
  const size_t main_method = methods.size();
  methods.push_back(std::make_unique<Monarch>(gpu, o, max_render, true, false));
  if (o.check || o.speed) methods.push_back(std::make_unique<Monarch>(gpu, o, max_render, false, false));
  if (o.latency > 0) {
    methods.push_back(std::make_unique<SeparateWarp>(gpu, o, max_render));
    methods.push_back(std::make_unique<Monarch>(gpu, o, max_render, true, true));
  }

  const VkDeviceSize pixels = VkDeviceSize(o.display.width) * o.display.height;
  const Buffer truth_pixels = gpu.buffer(pixels * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  const Buffer class_pixels = gpu.buffer(pixels * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  std::vector<Buffer> result_pixels;
  std::vector<Image> results;
  std::vector<Score> scores(methods.size());
  for (size_t i = 0; i < methods.size(); ++i) {
    results.push_back(gpu.image(methods[i]->output_format, o.display));
    result_pixels.push_back(gpu.buffer(pixels * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT));
  }
  if (!o.dump.empty()) std::filesystem::create_directories(o.dump);

  Picture last_truth;
  double true_detail = 0.0;
  double worst_backend_difference = 0.0;
  const float dt = 1.0f / o.fps, start = o.still * dt;
  const int phases = int(std::ceil(8 * o.ratio * o.ratio));
  for (int frame = 0; frame < o.frames; ++frame) {
    const float t = frame * dt, prev_t = std::max(frame - 1, 0) * dt;
    const Camera cam = camera_at(t, start, o.turn_only), prev = camera_at(prev_t, start, o.turn_only),
                 shown = camera_at(t + o.latency, start, o.turn_only);
    FrameState f;
    f.index = frame;
    f.render = max_render;
    if (o.dynamic) {
      const float s = 0.8f + 0.2f * std::cos(frame * 0.35f);
      f.render = {uint32_t(max_render.width * s), uint32_t(max_render.height * s)};
    }
    f.jitter[0] = halton(frame % phases + 1, 2) - 0.5f;
    f.jitter[1] = halton(frame % phases + 1, 3) - 0.5f;
    f.still = frame <= o.still;
    clip_to_prev(cam, prev, tan_y, f.clip_to_prev);
    float rotation[9];
    rotation_between(shown, cam, rotation);
    monarch::rotation_warp(rotation, kTanHalfX, tan_y, f.shown_to_rendered);

    const float footprint = 2.0f * kTanHalfX / static_cast<float>(o.display.width);
    const SceneParams game{pack(cam, tan_y), pack(prev, tan_y),
                           {float(f.render.width), float(f.render.height)}, {f.jitter[0], f.jitter[1]},
                           t, prev_t, footprint, 1};
    const SceneParams ideal{pack(shown, tan_y), pack(shown, tan_y),
                            {float(o.display.width), float(o.display.height)}, {0, 0}, t, prev_t, footprint, 4};
    std::memcpy(scene_uniforms[0].data, &game, sizeof(game));
    std::memcpy(scene_uniforms[1].data, &ideal, sizeof(ideal));

    gpu.begin();
    int variant = 0;
    for (Inputs* i : {&in, &truth}) {
      if (o.speed && i == &truth) break;
      scene.run({{kUniform, VK_NULL_HANDLE, VK_NULL_HANDLE, scene_uniforms[variant].buffer},
                 {kStorage, i->color.view}, {kStorage, i->depth.view}, {kStorage, i->velocity.view},
                 {kStorage, i->cls.view}, {kStorage, i->forward_depth.view}},
                i == &in ? f.render : o.display, variant);
      ++variant;
    }
    for (size_t i = 0; i < methods.size(); ++i) {
      gpu.stamp(uint32_t(i * 2));
      f.middle_stamp = uint32_t(methods.size() * 2 + i);
      methods[i]->record(in, f, results[i]);
      gpu.stamp(uint32_t(i * 2 + 1));
    }
    if (o.speed) {
      gpu.submit_and_wait();
      if (frame < 8) continue;  // pipelines and clocks settle
      for (size_t i = 0; i < methods.size(); ++i) {
        scores[i].times.push_back(gpu.elapsed_ms(uint32_t(i * 2), uint32_t(i * 2 + 1)));
        if (methods[i]->writes_middle_stamp()) {
          scores[i].first_pass_times.push_back(gpu.elapsed_ms(uint32_t(i * 2), uint32_t(methods.size() * 2 + i)));
        }
      }
      continue;
    }
    auto copy = [&](const Image& image, const Buffer& to) {
      VkBufferImageCopy c{};
      c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      c.imageExtent = {image.size.width, image.size.height, 1};
      vkCmdCopyImageToBuffer(gpu.cmd, image.image, VK_IMAGE_LAYOUT_GENERAL, to.buffer, 1, &c);
    };
    copy(truth.color, truth_pixels);
    copy(truth.cls, class_pixels);
    for (size_t i = 0; i < methods.size(); ++i) copy(results[i], result_pixels[i]);
    full_barrier(gpu.cmd);
    gpu.submit_and_wait();

    const Picture expected = read_picture(truth_pixels, o.display, false);
    const auto* cls = static_cast<const uint8_t*>(class_pixels.data);
    const bool dump = std::find(o.dump_frames.begin(), o.dump_frames.end(), frame) != o.dump_frames.end();
    auto dump_as = [&](std::string name, const Picture& p) {
      std::replace_if(name.begin(), name.end(), [](char c) { return !std::isalnum(static_cast<unsigned char>(c)); }, '_');
      write_ppm(o.dump + "/" + std::to_string(frame) + "_" + name + ".ppm", p, o.display);
    };
    if (dump) dump_as("truth", expected);
    std::vector<Picture> pictures;
    for (size_t i = 0; i < methods.size(); ++i) {
      Picture got = read_picture(result_pixels[i], o.display, true);
      Score& s = scores[i];
      s.ms += gpu.elapsed_ms(uint32_t(i * 2), uint32_t(i * 2 + 1));
      if (frame >= 8) {  // let the history fill up first
        const bool still = f.still;
        for (size_t p = 0; p < pixels; ++p) {
          double e = 0.0, wobble = 0.0;
          for (size_t k = p * 3; k < p * 3 + 3; ++k) {
            const double d = got[k] - expected[k];
            e += d * d / 3.0;
            if (still) wobble += std::fabs((got[k] - s.last[k]) - (expected[k] - last_truth[k])) / 3.0;
          }
          const int all = still ? kStillAll : kMovingAll;
          s.error[all] += e;
          s.weight[all] += 1.0;
          if (still) {
            s.flicker += wobble;
            s.flicker_weight += 1.0;
          }
          for (int k = 0; k < 3; ++k) {
            const double w = cls[p * 4 + size_t(k)] / 255.0;
            s.error[kCar + k] += e * w;
            s.weight[kCar + k] += w;
          }
        }
      }
      if (!f.still) s.detail += detail(got, o.display);
      if (dump) dump_as(methods[i]->name, got);
      s.last = got;
      pictures.push_back(std::move(got));
    }
    if (o.check) {
      double sum = 0.0;
      const Picture &a = pictures[main_method], &b = pictures[main_method + 1];
      for (size_t k = 0; k < a.size(); ++k) sum += std::fabs(a[k] - b[k]);
      worst_backend_difference = std::max(worst_backend_difference, sum / double(a.size()));
    }
    if (!f.still) true_detail += detail(expected, o.display);
    last_truth = expected;
  }

  if (o.speed) {
    std::printf("\n%-28s%10s%10s%12s\n", "GPU time, ms", "median", "95%", "first pass");
    for (size_t i = 0; i < methods.size(); ++i) {
      std::vector<double>& t = scores[i].times;
      if (t.empty()) fail("--speed needs more than 8 frames");
      std::sort(t.begin(), t.end());
      std::printf("%-28s%10.3f%10.3f", methods[i]->name.c_str(), t[t.size() / 2], t[t.size() * 95 / 100]);
      std::vector<double>& first = scores[i].first_pass_times;
      std::sort(first.begin(), first.end());
      if (!first.empty()) std::printf("%12.3f", first[first.size() / 2]);
      std::puts("");
    }
    if (gpu.validation_messages) fail(std::to_string(gpu.validation_messages) + " validation messages");
    return 0;
  }

  std::printf("\n%-28s", "PSNR, dB (higher is better)");
  for (const char* n : kRegionNames) std::printf("%9s", n);
  std::printf("%10s%9s%12s\n", "flicker", "detail", "ms (here)");
  for (size_t i = 0; i < methods.size(); ++i) {
    std::printf("%-28s", methods[i]->name.c_str());
    for (int r = 0; r < kRegions; ++r) std::printf("%9.2f", scores[i].psnr(r));
    std::printf("%10.2f%8.0f%%%12.2f\n", scores[i].flicker_level(),
                true_detail > 0 ? 100.0 * scores[i].detail / true_detail : 0.0, scores[i].ms / o.frames);
  }

  if (gpu.validation_messages) fail(std::to_string(gpu.validation_messages) + " validation messages");
  if (o.check) {
    const Score &base = scores[0], &ours = scores[main_method];
    std::printf("fragment and compute differ by %.5f at most\n", worst_backend_difference);
    if (worst_backend_difference > 1.0 / 255.0) fail("fragment and compute paths disagree");
    // With latency the last still frames are compared with a camera that already moves.
    if (o.latency == 0 && ours.psnr(kStillAll) < base.psnr(kStillAll) + 3.0) fail("still picture is not better than bilinear by 3 dB");
    if (o.latency == 0 && ours.psnr(kMovingAll) < base.psnr(kMovingAll) + 0.5) fail("moving picture is worse than expected");
    if (o.latency > 0 && scores.back().psnr(kMovingAll) < ours.psnr(kMovingAll) + 1.0) fail("late pose does not help");
    std::puts("ok");
  }
  return 0;
}
