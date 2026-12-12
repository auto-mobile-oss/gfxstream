#version 450
layout(push_constant) uniform PC { vec4 rect; vec4 color; } pc;
layout(set = 0, binding = 0) uniform UBO { vec4 tint; } ubo;
layout(location = 0) out vec4 color;
void main() { color = pc.color * ubo.tint; }
