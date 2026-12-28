#version 450
layout(location = 0) in vec2 at;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 2) uniform sampler2D picture;
void main() { color = texture(picture, at); }
