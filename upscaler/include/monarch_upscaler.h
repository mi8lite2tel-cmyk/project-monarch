// Temporal upscaler for games that already have temporal anti-aliasing.
// It needs only what such a game computes anyway: colour, depth, velocity, jitter and camera matrices.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>

namespace monarch {

// How the history is read. The render resolution is a separate choice, see UpscalerFrame::render_size.
enum class UpscalerPreset {
  kPerformance,  // one read, the lost detail is restored from the new samples
  kQuality,      // five reads, Catmull-Rom
};

struct UpscalerCreateInfo {
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkExtent2D max_render_size{};
  VkExtent2D display_size{};
  // Must be renderable with use_fragment. The compute path always writes VK_FORMAT_R16G16B16A16_SFLOAT.
  VkFormat output_format = VK_FORMAT_R16G16B16A16_SFLOAT;
  bool use_fragment = true;     // full-screen triangle instead of a compute dispatch for the large pass
  UpscalerPreset preset = UpscalerPreset::kPerformance;
  uint32_t frames_in_flight = 3;
};

struct UpscalerFrame {
  // Inputs must be readable by compute shaders in the given layouts when the commands run.
  VkImageView color = VK_NULL_HANDLE;     // linear HDR, render resolution
  VkImageView depth = VK_NULL_HANDLE;     // reversed Z, 0 is infinitely far
  VkImageView velocity = VK_NULL_HANDLE;  // Unreal Engine 4 encoding, 0 where only the camera moves
  VkImageLayout color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkImageLayout depth_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkImageLayout velocity_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  // Display resolution. COLOR_ATTACHMENT_OPTIMAL with use_fragment, otherwise GENERAL.
  VkImageView output = VK_NULL_HANDLE;

  VkExtent2D render_size{};          // may change every frame, up to max_render_size
  float jitter[2] = {0, 0};          // render pixel p holds the sample taken at p + 0.5 - jitter
  float clip_to_prev_clip[16] = {};  // column-major, without jitter, NDC with Y up
  // Late correction, column-major 3x3 on (ndc.xy, 1), see rotation_warp(). Identity turns it off.
  float shown_to_rendered[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  float exposure = 1.0f;             // multiplies the colour before tone mapping
  bool velocity_always_valid = false;
  // Optional: a timestamp is written between the two passes. The query must have been reset.
  VkQueryPool timestamp_pool = VK_NULL_HANDLE;
  uint32_t timestamp_query = 0;
  bool reset = false;                // camera cut, or the previous frame was not upscaled
};

class Upscaler {
 public:
  // Returns nullptr if the device lacks a needed format or a Vulkan call fails.
  static std::unique_ptr<Upscaler> create(const UpscalerCreateInfo& info);
  ~Upscaler();
  Upscaler(const Upscaler&) = delete;
  Upscaler& operator=(const Upscaler&) = delete;

  // Records both passes outside a render pass. Overwrites the bound pipeline, descriptor sets,
  // viewport and scissor. At most frames_in_flight recorded frames may be pending on the GPU.
  // Returns false, recording nothing, if the frame description is invalid.
  bool record(VkCommandBuffer cmd, const UpscalerFrame& frame);

  // Replaces shown_to_rendered of the last recorded frame with a newer one. Call it as late as
  // possible, but before vkQueueSubmit: after that the GPU may already be reading the value.
  bool latch(const float (&shown_to_rendered)[9]);

  // Views passed to record() may be destroyed once their frame has finished on the GPU.
 private:
  struct Impl;
  explicit Upscaler(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Builds UpscalerFrame::shown_to_rendered. The input rotates a view-space direction (x right, y up,
// z forward) of the pose about to be shown into the pose the game rendered. Column-major.
void rotation_warp(const float (&shown_to_rendered)[9], float tan_half_x, float tan_half_y, float (&out)[9]);

}  // namespace monarch
