#version 450
// A texture read times a vec3 constant: llvmpipe's linear path must not take it, so every build's
// frame is the general path's (auto-mobile-oss/gfxstream#7).
layout(binding = 0) uniform sampler2D texSampler;
layout(location = 0) in vec2 fragTexCoord;
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(texture(texSampler, fragTexCoord).rgb * vec3(0.8, 0.5, 0.25), 1); }
