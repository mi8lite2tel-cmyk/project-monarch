#version 450
layout(location = 0) noperspective out vec2 place;
layout(location = 1) flat out uint layer;
void main() {
  gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.5, 1.0);
  place = vec2(0.2, 0.4);
  layer = gl_InstanceIndex;
}
