// Display resolution. Merges this frame's samples into the history.
//
// The history lives in the pose shown on screen, not in the pose the game rendered. A separate
// late warp would resample the finished picture once more and blur it. Here the newer pose only
// changes where samples and history are read, so correcting latency adds no filtering step.
#include "common.glsl"

layout(set = 0, binding = 1) uniform highp usampler2D in_color;
layout(set = 0, binding = 2) uniform highp sampler2D in_motion;
layout(set = 0, binding = 3) uniform highp sampler2D in_history;  // tone-mapped YCoCg, w = accumulated weight / kMaxWeight

const float kMaxWeight = 16.0;
const float kMaxMovingWeight = 2.0;
const float kNoise = 4.0;
const float kSharpen = 0.3;
#ifdef MONARCH_QUALITY
const float kDeblur = 1.0;  // Catmull-Rom leaves some blur too, but less
#else
const float kDeblur = 1.8;
#endif

// Reading between pixels blurs the history a little, and over many frames the blur adds up. The presets
// differ in how much of it they avoid; accumulate() restores the rest, which is why it needs to know the blur.
#ifdef MONARCH_QUALITY
// Catmull-Rom in five bilinear taps: a bilinear history gets blurrier with every frame of motion.
mediump vec4 sample_history(vec2 uv, out mediump float blur) {
  blur = 0.0;
  vec2 size = params.display_size;
  vec2 pos = uv * size;
  vec2 mid = floor(pos - 0.5) + 0.5;
  vec2 f = pos - mid;
  // A still picture lands on the pixels of the last one, where one tap gives the same answer as five.
  vec2 off = min(f, 1.0 - f);
  if (max(off.x, off.y) < 0.01) return textureLod(in_history, uv, 0.0);
  blur = f.x * (1.0 - f.x) + f.y * (1.0 - f.y);
  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  vec2 w3 = f * f * (-0.5 + 0.5 * f);
  vec2 w12 = w1 + w2;
  vec2 t0 = (mid - 1.0) / size, t3 = (mid + 2.0) / size, t12 = (mid + w2 / w12) / size;
  mediump vec4 center = textureLod(in_history, t12, 0.0);
  mediump vec3 sum = center.rgb * (w12.x * w12.y);
  sum += textureLod(in_history, vec2(t12.x, t0.y), 0.0).rgb * (w12.x * w0.y);
  sum += textureLod(in_history, vec2(t0.x, t12.y), 0.0).rgb * (w0.x * w12.y);
  sum += textureLod(in_history, vec2(t3.x, t12.y), 0.0).rgb * (w3.x * w12.y);
  sum += textureLod(in_history, vec2(t12.x, t3.y), 0.0).rgb * (w12.x * w3.y);
  float total = w12.x * w12.y + w12.x * w0.y + w0.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  return vec4(sum / total, center.a);
}
#else
// One bilinear tap. The blur it adds is known: it is proportional to f * (1 - f) and to the detail in the
// picture, so accumulate() can put it back without another read.
mediump vec4 sample_history(vec2 uv, out mediump float blur) {
  vec2 f = fract(uv * params.display_size - 0.5);
  f *= 1.0 - f;
  blur = f.x + f.y;
  return textureLod(in_history, uv, 0.0);
}
#endif

// Sums over the neighbourhood. Colours are kept relative to the centre: the differences are small,
// so 16-bit floats lose nothing when squares are subtracted.
struct Window {
  mediump vec3 sum, m1, m2, lo, hi;
  mediump float weight, box_weight;
};

void add(inout Window n, uint packed_color, mediump vec3 center, vec2 offset, float falloff) {
  mediump vec3 c = unpack_ycocg(packed_color) - center;
  float r2 = dot(offset, offset);
  mediump float w = exp2(-r2 * falloff);
  mediump float b = max(1.0 - 0.3 * r2, 0.1);
  n.sum += c * w;
  n.weight += w;
  n.m1 += c * b;
  n.m2 += c * c * b;
  n.box_weight += b;
  n.lo = min(n.lo, c);
  n.hi = max(n.hi, c);
}

void accumulate(ivec2 pos, out vec3 color, out vec4 history) {
  vec2 shown_uv = (vec2(pos) + 0.5) / params.display_size;
  vec2 ray_uv = warp_uv(params.shown_to_rendered, shown_uv);
  vec2 uv = clamp(ray_uv, vec2(0.0), vec2(1.0));
  // The newer pose looks past the edge of what was rendered. Only the history can know what is there.
  vec2 outside = abs(ray_uv - uv) * params.render_size;
  float inside = clamp(1.0 - max(outside.x, outside.y), 0.0, 1.0);
  vec2 render_pos = uv * params.render_size;               // this pixel in unjittered render pixels
  ivec2 last = ivec2(params.render_size) - 1;
  ivec2 base = clamp(ivec2(floor(render_pos + params.jitter)), ivec2(1), last - 1);
  vec4 guide = texelFetch(in_motion, base, 0);
  float disocclusion = clamp(guide.z - 1.0, 0.0, 1.0), change = guide.z > 1.0 ? 0.0 : guide.z;
  vec2 prev_uv = warp_uv(params.prev_rendered_to_shown, ray_uv - guide.xy);

  mediump vec4 old = vec4(0.0);
  mediump float old_weight = 0.0, blur = 0.0;
  if (params.reset == 0u && all(greaterThanEqual(prev_uv, vec2(0.0))) && all(lessThanEqual(prev_uv, vec2(1.0)))) {
    old = sample_history(prev_uv, blur);
    if (params.exposure_ratio != 1.0) {
      old.rgb = rgb_to_ycocg(tonemap(untonemap(max(ycocg_to_rgb(old.rgb), 0.0)) * params.exposure_ratio));
    }
    old_weight = old.a * kMaxWeight * (1.0 - disocclusion * inside);
  }
  float confidence = clamp(old_weight / 4.0, 0.0, 1.0);

  // A new pixel needs a wide filter to avoid holes; an old one wants only samples that land on it.
  float scale = params.display_size.x / params.render_size.x;
  float sharp = mix(0.6 / (scale * scale), 2.0, confidence);
  float falloff = scale * scale * sharp;
  vec2 origin = vec2(base) + 0.5 - params.jitter - render_pos;
  vec2 color_size = vec2(textureSize(in_color, 0));
  // The same seven neighbours as in prepare.comp, for two reads.
  uvec4 a = textureGather(in_color, vec2(base) / color_size, 0);
  uvec4 b = textureGather(in_color, vec2(base + 1) / color_size, 0);
  mediump vec3 center = unpack_ycocg(a.y);
  Window n;
  float r2 = dot(origin, origin);
  n.weight = exp2(-r2 * falloff);
  n.box_weight = max(1.0 - 0.3 * r2, 0.1);
  n.sum = n.m1 = n.m2 = n.lo = n.hi = vec3(0.0);
  add(n, a.x, center, origin + vec2(-1, 0), falloff);
  add(n, a.z, center, origin + vec2(0, -1), falloff);
  add(n, a.w, center, origin + vec2(-1, -1), falloff);
  add(n, b.x, center, origin + vec2(0, 1), falloff);
  add(n, b.y, center, origin + vec2(1, 1), falloff);
  add(n, b.z, center, origin + vec2(1, 0), falloff);
  mediump float weight = n.weight;
  mediump vec3 lo = center + n.lo, hi = center + n.hi;
  mediump vec3 fresh = center + clamp(n.sum / max(weight, 1e-3), n.lo, n.hi);
  mediump vec3 mean = n.m1 / n.box_weight;
  mediump vec3 sigma = sqrt(max(n.m2 / n.box_weight - mean * mean, vec3(0.0)));
  mediump vec3 m1 = center + mean;

  if (old_weight > 0.0 && inside > 0.0) {
    // The lost detail comes from this frame's samples. Taking it from the history itself would sharpen
    // the same detail again every frame, and moving objects would fall apart. The local mean spans
    // render pixels, so the detail measured against it grows with the square of the scale.
    old.rgb += kDeblur / (scale * scale) * blur * (fresh - m1);
    // Thin details fall between the samples of a single frame, so clamping them away on a still
    // picture causes flicker. Clamp hard only where something says the history may be wrong.
    float speed = length(guide.xy * params.display_size);
    float doubt = max(max(change, disocclusion), clamp(speed * 0.5, 0.0, 1.0));
    mediump vec3 extent = sigma * mix(6.0, 1.25, doubt) + mix(0.02, 0.002, doubt);
    extent += kNoise * guide.w * (1.0 - change);  // this place is known to blink with the jitter
    mediump vec3 offset = old.rgb - m1;
    mediump vec3 ratio = abs(offset) / extent;
    mediump float over = max(ratio.x, max(ratio.y, ratio.z));
    if (over > 1.0) {
      old.rgb = m1 + offset / over;
      old_weight *= mix(1.0, 1.0 / over, 0.75);
    }
    old_weight *= 1.0 - 0.9 * change;
    // Every frame of motion resamples the history and blurs it, so moving pixels lean on it less.
    old_weight = min(old_weight, mix(kMaxWeight, kMaxMovingWeight, clamp(speed * 0.25, 0.0, 1.0)));
  }

  weight = max(weight * inside, 1e-3);
  mediump vec3 merged = (old.rgb * old_weight + fresh * weight) / (old_weight + weight);
  history = vec4(merged, min(old_weight + weight, kMaxWeight) / kMaxWeight);

  // Sharpen only what goes to the screen. The local mean is already here, so this costs no texture reads,
  // and staying within the neighbourhood's range avoids halos.
  mediump vec3 crisp = clamp(merged + kSharpen * (merged - m1), min(lo, merged), max(hi, merged));
  color = untonemap(clamp(ycocg_to_rgb(crisp), 0.0, 1.0)) / params.exposure;
}
