// Shared by every Monarch upscaler shader.
// Conventions follow Unreal Engine 4: reversed Z, NDC with Y up, motion in NDC units.
// The sample stored in render pixel p was taken at the unjittered position p + 0.5 - jitter.

layout(std140, set = 0, binding = 0) uniform Params {
  mat4 clip_to_prev_clip;
  // Homographies between the pose a frame was rendered with and the newer pose it is shown with.
  // Both act on (ndc.xy, 1). Without late correction they are identity.
  mat4 shown_to_rendered;
  mat4 prev_rendered_to_shown;
  vec2 render_size;
  vec2 prev_render_size;
  vec2 display_size;
  vec2 jitter;           // render pixels
  float exposure;        // multiplies the input colour before tone mapping
  float exposure_ratio;  // this frame's exposure / the previous frame's
  uint reset;
  uint flags;
} params;

const uint kVelocityAlwaysValid = 1u;  // zero in the velocity texture means "no motion", not "static"

vec2 warp_uv(mat4 m, vec2 uv) {
  vec4 p = m * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 0.0);
  return vec2(0.5, 0.5) + vec2(0.5, -0.5) * p.xy / max(p.z, 1e-4);
}

// Reversible tone mapping keeps one bright sample from dominating the average.
mediump vec3 tonemap(vec3 c) { return c / (1.0 + max(c.r, max(c.g, c.b))); }
vec3 untonemap(mediump vec3 c) { return c / max(1.0 - max(c.r, max(c.g, c.b)), 1.0 / 1024.0); }

mediump vec3 rgb_to_ycocg(mediump vec3 c) {
  return vec3(dot(c, vec3(0.25, 0.5, 0.25)), 0.5 * (c.r - c.b), dot(c, vec3(-0.25, 0.5, -0.25)));
}
mediump vec3 ycocg_to_rgb(mediump vec3 c) {
  mediump float t = c.x - c.z;
  return vec3(t + c.y, c.x + c.z, t - c.y);
}

// 11 bits of luma, 11 and 10 bits of chroma. R32UI is a mandatory storage format in Vulkan.
uint pack_ycocg(vec3 c) {
  uvec3 q = uvec3(clamp(c + vec3(0.0, 0.5, 0.5), 0.0, 1.0) * vec3(2047.0, 2046.0, 1022.0) + 0.5);
  return (q.x << 21) | (q.y << 10) | q.z;
}
mediump vec3 unpack_ycocg(uint v) {
  return vec3(v >> 21, (v >> 10) & 2047u, v & 1023u) / vec3(2047.0, 2046.0, 1022.0) - vec3(0.0, 0.5, 0.5);
}
