#version 450
// A texture read and nothing else: the shape llvmpipe's linear path takes (auto-mobile-oss/gfxstream#6).
layout(binding = 0) uniform sampler2D texSampler;
layout(location = 0) in vec2 fragTexCoord;
layout(location = 0) out vec4 outColor;
void main() { outColor = texture(texSampler, fragTexCoord); }
