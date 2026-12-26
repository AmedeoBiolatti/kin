#version 450 core
// A surface material's base colour over its UV square, for its stand-in in the GI scene (gpu_gi3d.cpp,
// bake_gi_proxy): the material drawn unlit (its base colour plus its emission) less the same drawn lit by nothing (its
// emission alone). With no emission or cutout the second draw supplies the finish instead.
#include "kin_srgb.inc.glsl"

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 FragColor;

layout(set = 2, binding = 0) uniform sampler2D uUnlit;
layout(set = 2, binding = 1) uniform sampler2D uEmission;

layout(std140, set = 3, binding = 0) uniform Proxy {
    vec4 flags; // x: write encoded base colour, y: 1 normal/roughness/metallic, 2 occlusion/coat, 3 base/metal share
};

void main() {
    const ivec2 at = ivec2(gl_FragCoord.xy);
    const vec4 unlit = texelFetch(uUnlit, at, 0);
    if (flags.y > 2.5) {
        const vec2 rm = clamp(texelFetch(uEmission, at, 0).gb, 0.0, 1.0);
        const vec3 base = clamp(unlit.rgb, 0.0, 1.0);
        FragColor = vec4(flags.x > 0.5 ? encode(base) : base, rm.y * (1.0 - rm.x * rm.x));
        return;
    }
    if (flags.y > 1.5) {
        const vec4 orm = texelFetch(uEmission, at, 0);
        float specular = unlit.g < -1.5 ? -2.0 - unlit.g : 0.5;
        FragColor = vec4(orm.r, 1.0 - unlit.a, orm.a, specular);
        return;
    }
    if (flags.y > 0.5) {
        // Normal and ORM draws reuse the same scratch targets. The bake square has U along +X, V along +Z
        // and faces +Y. Kin's normal maps subtract the bitangent, so tangent XY is world (X, -Z).
        FragColor = vec4(unlit.x, -unlit.z, texelFetch(uEmission, at, 0).gb);
        return;
    }
    const vec3 base = clamp(unlit.rgb - texelFetch(uEmission, at, 0).rgb, 0.0, 1.0);
    FragColor = vec4(flags.x > 0.5 ? encode(base) : base, clamp(unlit.a, 0.0, 1.0));
}
