#version 450 core
// How much of a scattering surface's spread light a decal covers (Material3D::subsurface, Scene3D::draw_decal): the
// spread light is added over the decals, so where one covers the surface it is taken out first. Blended premultiplied
// over _sss_scattered with no colour of its own: what is there times 1 - the decal's alpha. Not on a material that
// receives no decals (its light's mask is negative).
layout(location = 0) flat in mat4 dToDecal;
layout(location = 4) flat in mat4 dToWorld;
layout(location = 8) flat in vec4 dColour;
layout(location = 10) flat in vec4 dFade;
layout(location = 12) flat in vec3 dAxisY;
layout(set = 2, binding = 0) uniform sampler2D uBase;
layout(set = 2, binding = 1) uniform sampler2D uDepth;   // the pre-pass's
layout(set = 2, binding = 2) uniform sampler2D uNormals; // and its normals
layout(set = 2, binding = 3) uniform sampler2D uLight;   // the scattering materials' light, its mask in alpha
layout(std140, set = 3, binding = 0) uniform Params {
    vec4 size; // xy: 1 / the view's size
} params;
layout(location = 0) out vec4 FragColor;

#include "kin_decal_place.inc.glsl"

void main() {
    const ivec2 p = ivec2(gl_FragCoord.xy);
    const float depth = texelFetch(uDepth, p, 0).r;
    if (depth <= 0.0 || texelFetch(uLight, p, 0).a < 0.5) {
        discard;
    }
    const vec2 at = gl_FragCoord.xy * params.size.xy;
    const vec4 w = dToWorld * vec4(at.x * 2.0 - 1.0, 1.0 - at.y * 2.0, depth, 1.0);
    const vec3 local = (dToDecal * vec4(w.xyz / w.w, 1.0)).xyz;
    if (any(greaterThan(abs(local), vec3(0.5)))) {
        discard;
    }
    // (decal.frag's fades.)
    const float facing = dot(decal_normal(texelFetch(uNormals, p, 0).rg), dAxisY);
    float fade = facing > 0.0 ? (dFade.x > 0.0 ? clamp(facing / dFade.x, 0.0, 1.0) : 1.0) : 0.0;
    if (dFade.y > 0.0) {
        fade *= clamp((0.5 - abs(local.y)) / (0.5 * dFade.y), 0.0, 1.0);
    }
    FragColor = vec4(0.0, 0.0, 0.0, textureLod(uBase, local.xz + 0.5, 0.0).a * dColour.a * fade);
}
