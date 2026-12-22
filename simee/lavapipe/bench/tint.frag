#version 450
// A texture read times a vec3 constant: the patches let only plain texture copies take llvmpipe's
// linear path, so every build's frame is the general path's (auto-mobile-oss/gfxstream#7).
layout(binding = 0) uniform sampler2D texSampler;
layout(location = 0) in vec2 fragTexCoord;
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(texture(texSampler, fragTexCoord).rgb * vec3(0.8, 0.5, 0.25), 1); }
