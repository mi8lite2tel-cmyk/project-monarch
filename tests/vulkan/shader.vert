#version 450
layout(location = 0) in vec2 place;
layout(location = 1) in vec2 where;
layout(location = 0) out vec2 at;
layout(set = 0, binding = 1) uniform Turn { mat4 turn; };
void main() {
  gl_Position = turn * vec4(place, 0, 1);
  at = where;
}
