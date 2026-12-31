#version 450
#extension GL_ARB_shader_viewport_layer_array : enable
layout(location = 0) noperspective in vec2 place;
layout(location = 0) out vec4 color;
void main() { color = vec4(place, float(gl_Layer + 1) * 0.2, 1.0); }
