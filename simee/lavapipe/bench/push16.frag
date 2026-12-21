#version 450
// A solid color from a push constant that is not the first: llvmpipe's linear path used to read
// offset 0 whatever the offset (simee/lavapipe/patches/0003).
layout(push_constant) uniform Push { vec4 other; vec4 color; };
layout(location = 0) out vec4 outColor;
void main() { outColor = color; }
