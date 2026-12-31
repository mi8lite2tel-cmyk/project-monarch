#version 450
layout(location = 0) out vec3 given[2];
void main() {
  gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.5, 1.0);
  given[0] = vec3(1.0, 0.0, 0.0);
  given[1] = vec3(0.0, 0.4, 0.0);
}
