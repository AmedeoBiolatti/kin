// gi_surface estimates a horizon rise toward the blocker in world space. The first channel
// is probe support. Read the half-size texel for this depth pixel.
layout(set = 0, binding = 2) uniform sampler2D uGiContacts;

vec3 gi_contact(ivec2 at) {
    if (params.detail.y == 0.0) return vec3(0.0);
    const vec4 contact = texelFetch(uGiContacts, at / 2, 0);
    return mat3(params.view) * contact.yzw * contact.x;
}

// Project onto the slice tangent. Only relax the side facing the blocker.
void remove_gi_contact(vec3 blocked, vec3 n, vec3 axis, float low0, float low1,
                       inout float detail0, inout float detail1) {
    const float overlap = dot(blocked, cross(n, axis));
    detail0 = mix(detail0, low0, max(0.0, overlap));
    detail1 = mix(detail1, low1, max(0.0, -overlap));
}
