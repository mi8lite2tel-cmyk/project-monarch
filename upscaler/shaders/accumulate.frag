#version 450
#extension GL_GOOGLE_include_directive : require
// Same maths as accumulate.comp. Adreno compresses render targets, so this is the path meant for phones.
#include "accumulate.glsl"

layout(location = 0) out vec4 out_color;
layout(location = 1) out vec4 out_history;

void main() {
  vec3 color;
  accumulate(ivec2(gl_FragCoord.xy), color, out_history);
  out_color = vec4(color, 1.0);
}
