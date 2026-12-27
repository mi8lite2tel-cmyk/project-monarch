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
const float kMaxMovingWeight = 2.5;
const float kNoise = 4.0;
const float kSharpen = 0.3;

// Catmull-Rom in five bilinear taps: a bilinear history gets blurrier with every frame of motion.
vec4 sample_history(vec2 uv) {
  vec2 size = params.display_size;
  vec2 pos = uv * size;
  vec2 mid = floor(pos - 0.5) + 0.5;
  vec2 f = pos - mid;
  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  vec2 w3 = f * f * (-0.5 + 0.5 * f);
  vec2 w12 = w1 + w2;
  vec2 t0 = (mid - 1.0) / size, t3 = (mid + 2.0) / size, t12 = (mid + w2 / w12) / size;
  vec4 center = textureLod(in_history, t12, 0.0);
  vec3 sum = center.rgb * (w12.x * w12.y);
  sum += textureLod(in_history, vec2(t12.x, t0.y), 0.0).rgb * (w12.x * w0.y);
  sum += textureLod(in_history, vec2(t0.x, t12.y), 0.0).rgb * (w0.x * w12.y);
  sum += textureLod(in_history, vec2(t3.x, t12.y), 0.0).rgb * (w3.x * w12.y);
  sum += textureLod(in_history, vec2(t12.x, t3.y), 0.0).rgb * (w12.x * w3.y);
  float total = w12.x * w12.y + w12.x * w0.y + w0.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  return vec4(sum / total, center.a);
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
  ivec2 base = clamp(ivec2(floor(render_pos + params.jitter)), ivec2(0), last);
  vec4 guide = texelFetch(in_motion, base, 0);
  float disocclusion = clamp(guide.z - 1.0, 0.0, 1.0), change = guide.z > 1.0 ? 0.0 : guide.z;
  vec2 prev_uv = warp_uv(params.prev_rendered_to_shown, ray_uv - guide.xy);

  vec4 old = vec4(0.0);
  float old_weight = 0.0;
  if (params.reset == 0u && all(greaterThanEqual(prev_uv, vec2(0.0))) && all(lessThanEqual(prev_uv, vec2(1.0)))) {
    old = sample_history(prev_uv);
    if (params.exposure_ratio != 1.0) {
      old.rgb = rgb_to_ycocg(tonemap(untonemap(max(ycocg_to_rgb(old.rgb), 0.0)) * params.exposure_ratio));
    }
    old_weight = old.a * kMaxWeight * (1.0 - disocclusion * inside);
  }
  float confidence = clamp(old_weight / 4.0, 0.0, 1.0);

  // A new pixel needs a wide filter to avoid holes; an old one wants only samples that land on it.
  float scale = params.display_size.x / params.render_size.x;
  float sharp = mix(0.6 / (scale * scale), 2.0, confidence);
  vec3 sum = vec3(0.0), m1 = vec3(0.0), m2 = vec3(0.0), lo = vec3(1.0), hi = vec3(-1.0);
  float weight = 0.0, box_weight = 0.0;
  for (int y = -1; y <= 1; ++y) {
    for (int x = -1; x <= 1; ++x) {
      ivec2 p = base + ivec2(x, y);
      vec3 c = unpack_ycocg(texelFetch(in_color, clamp(p, ivec2(0), last), 0).r);
      vec2 d = vec2(p) + 0.5 - params.jitter - render_pos;
      float r2 = dot(d, d);
      float w = exp2(-r2 * scale * scale * sharp);
      sum += c * w;
      weight += w;
      float b = exp2(-r2);
      m1 += c * b;
      m2 += c * c * b;
      box_weight += b;
      lo = min(lo, c);
      hi = max(hi, c);
    }
  }
  vec3 fresh = clamp(sum / max(weight, 1e-6), lo, hi);
  m1 /= box_weight;
  vec3 sigma = sqrt(max(m2 / box_weight - m1 * m1, vec3(0.0)));

  if (old_weight > 0.0 && inside > 0.0) {
    // Thin details fall between the samples of a single frame, so clamping them away on a still
    // picture causes flicker. Clamp hard only where something says the history may be wrong.
    float speed = length(guide.xy * params.display_size);
    float doubt = max(max(change, disocclusion), clamp(speed * 0.5, 0.0, 1.0));
    vec3 extent = sigma * mix(6.0, 1.25, doubt) + mix(0.02, 0.002, doubt);
    extent += kNoise * guide.w * (1.0 - change);  // this place is known to blink with the jitter
    vec3 offset = old.rgb - m1;
    vec3 ratio = abs(offset) / extent;
    float over = max(ratio.x, max(ratio.y, ratio.z));
    if (over > 1.0) {
      old.rgb = m1 + offset / over;
      old_weight *= mix(1.0, 1.0 / over, 0.75);
    }
    old_weight *= 1.0 - 0.9 * change;
    // Every frame of motion resamples the history and blurs it, so moving pixels lean on it less.
    old_weight = min(old_weight, mix(kMaxWeight, kMaxMovingWeight, clamp(speed * 0.25, 0.0, 1.0)));
  }

  weight = max(weight * inside, 1e-4);
  vec3 merged = (old.rgb * old_weight + fresh * weight) / (old_weight + weight);
  history = vec4(merged, min(old_weight + weight, kMaxWeight) / kMaxWeight);

  // Sharpen only what goes to the screen. The local mean is already here, so this costs no texture reads,
  // and staying within the neighbourhood's range avoids halos.
  vec3 crisp = clamp(merged + kSharpen * (merged - m1), min(lo, merged), max(hi, merged));
  color = untonemap(clamp(ycocg_to_rgb(crisp), 0.0, 1.0)) / params.exposure;
}
