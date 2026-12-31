#version 450
layout(location = 0) in vec3 given[2];
layout(location = 2) in vec2 missing[2];
layout(location = 5, component = 1) in float alsoMissing;
layout(location = 7) flat in ivec4 numbers;
layout(location = 0) out vec4 color;
void main() { color = vec4(given[0] + given[1], 1.0) + vec4(missing[0], missing[1]) + vec4(alsoMissing) + vec4(numbers); }
