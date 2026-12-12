#version 450
// A quad at pc.rect (x, y, w, h in clip space), its corners from the vertex buffer.
layout(push_constant) uniform PC { vec4 rect; vec4 color; } pc;
layout(location = 0) in vec2 corner;
void main() { gl_Position = vec4(pc.rect.xy + corner * pc.rect.zw, 0.0, 1.0); }
