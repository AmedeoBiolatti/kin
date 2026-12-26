#version 450 core
// A game-owned replacement for the stock bloom chain. The view still meters the original image.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 glow;
layout(set = 2, binding = 0) uniform sampler2D camera;
layout(set = 3, binding = 0) uniform Settings { vec4 params; };

void main() {
    vec2 stepUV = vec2(params.x / float(textureSize(camera, 0).x), 0.0);
    vec3 streak = vec3(0);
    for (int i = -4; i <= 4; ++i) {
        vec3 radiance = texture(camera, uv + i * stepUV).rgb;
        streak += max(radiance - vec3(params.y), vec3(0)) * float(5 - abs(i));
    }
    glow = vec4(streak * (params.z / 25.0), 1.0);
}
