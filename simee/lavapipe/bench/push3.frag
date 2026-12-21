#version 450
// A solid color from a vec3 push constant: llvmpipe's linear path used to draw it as stripes
// (simee/lavapipe/patches/0003).
layout(push_constant) uniform Push { vec3 color; };
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(color, 1); }
