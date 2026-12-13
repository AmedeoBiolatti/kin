// The first opening on the finite receiver-to-lamp segment owns that ray. A real lamp (link 0)
// needs a clear segment. A virtual lamp needs its own entry, approached from the front.
// Returns the fraction to that opening (1 for an ordinary path), or -1 if this path cannot contribute.
float kin_lamp_path(vec3 world, vec3 to, int link) {
    float nearest = 1.0;
    int hit = 0;
    for (int i = 0; i < int(KIN_LAMP_FRAME.portal_sun.x); ++i) {
        const vec4 plane = KIN_LAMP_FRAME.portal[i].plane;
        const float side = dot(plane, vec4(world, 1.0));
        const float along = dot(plane.xyz, to);
        if (abs(along) < 1e-6 || side * along >= 0.0) continue;
        const float t = -side / along;
        if (t >= nearest) continue;
        const vec4 at = vec4(world + t * to, 1.0);
        if (abs(dot(KIN_LAMP_FRAME.portal[i].x, at)) < KIN_LAMP_FRAME.portal[i].direction.w &&
            abs(dot(KIN_LAMP_FRAME.portal[i].y, at)) < KIN_LAMP_FRAME.portal[i].aperture.x) {
            hit = side > 1e-4 ? i + 1 : -1;
            nearest = t;
        }
    }
    return hit == link ? nearest : -1.0;
}

#ifdef KIN_LIGHTS_BINDING
// The map fills both axes. local_a gives the larger texel size for depth bias.
vec2 kin_lamp_filter_width(vec2 half_size, float depth, int layer) {
    const float width = 3.0 * depth * locals.local_a[layer].y * locals.local_b[layer].z;
    return half_size * (width / max(half_size.x, half_size.y));
}

// Filter only the inside of a shadowed image. The three-tap width at the opening is
// independent of receiver depth. Zero spacing and lamps without maps keep the exact cut.
float kin_lamp_aperture(vec3 world, vec3 to, vec4 cone) {
    const int link = int(cone.z);
    const float t = kin_lamp_path(world, to, link);
    if (t < 0.0) return 0.0;
    if (link == 0 || cone.y < 0.0) return 1.0;
    const int i = link - 1;
    const int layer = int(cone.y);
    const float depth = -dot(KIN_LAMP_FRAME.portal[i].plane, vec4(world + to, 1.0));
    const vec4 at = vec4(world + t * to, 1.0);
    const vec2 half_size = vec2(KIN_LAMP_FRAME.portal[i].direction.w, KIN_LAMP_FRAME.portal[i].aperture.x);
    const vec2 margin = half_size - abs(vec2(dot(KIN_LAMP_FRAME.portal[i].x, at), dot(KIN_LAMP_FRAME.portal[i].y, at)));
    const vec2 filter_width = kin_lamp_filter_width(half_size, depth, layer);
    if (any(lessThanEqual(filter_width, vec2(0.0)))) return 1.0;
    const vec2 coverage = smoothstep(vec2(0.0), filter_width, margin);
    return coverage.x * coverage.y;
}
#endif

#undef KIN_LAMP_FRAME
