#include "kin_features.inc.glsl"

// The nearest opening owns the ray. A straight path (link 0) needs no crossing.
// A linked path must reach its own entry first, approached from the front.
// Return the crossing parameter, the limit for a clear straight path, or -1 for a blocked path.
float kin_light_path(vec3 world, vec3 to, int link, float limit) {
    float nearest = limit;
    int hit = 0;
#ifdef KIN_LAMP_RAYS
    const int count = int(KIN_LAMP_FRAME.portal_count);
#else
    const int count = KIN_HAS_PORTALS ? int(KIN_LAMP_FRAME.portal_sun.x) : 0;
#endif
    for (int i = 0; i < count; ++i) {
#ifdef KIN_LAMP_RAYS
        // Ray portals store the same three plane equations as rows of the world-to-entry transform.
        const mat4 rows = transpose(KIN_LAMP_FRAME.portals[i].to_entry);
        const vec4 plane = rows[2], x = rows[0], y = rows[1];
        const vec2 opening = KIN_LAMP_FRAME.portals[i].opening.xy;
#else
        const vec4 plane = KIN_LAMP_FRAME.portal[i].plane;
        const vec4 x = KIN_LAMP_FRAME.portal[i].x, y = KIN_LAMP_FRAME.portal[i].y;
        const vec2 opening = vec2(KIN_LAMP_FRAME.portal[i].direction.w, KIN_LAMP_FRAME.portal[i].aperture.x);
#endif
        const float side = dot(plane, vec4(world, 1.0));
        const float along = dot(plane.xyz, to);
        if (abs(along) < 1e-6 || side * along >= 0.0) continue;
        const float t = -side / along;
        if (t >= nearest) continue;
        const vec4 at = vec4(world + t * to, 1.0);
        if (abs(dot(x, at)) < opening.x && abs(dot(y, at)) < opening.y) {
            hit = side > 1e-4 ? i + 1 : -1;
            nearest = t;
        }
    }
    return hit == link ? nearest : -1.0;
}

// A local lamp ends the segment at t = 1. The sun uses a unit direction and an unbounded path.
float kin_lamp_path(vec3 world, vec3 to, int link) {
    return kin_light_path(world, to, link, 1.0);
}

#if defined(KIN_PORTAL_SUN) && !defined(KIN_LAMP_RAYS)
// Physical openings are followed by two-link beams. Their route records occupy
// the tail of the same block so the frame uniforms still fit in 4 KiB.
float kin_sun_beam(int i, vec3 world, vec3 offset, sampler2DArrayShadow depth, bool shadows) {
    const vec4 config = KIN_LAMP_FRAME.portal_sun;
    const int count = int(config.x);
    const KinPortalSun beam = KIN_LAMP_FRAME.portal[i];
    float seen = kin_portal_sunlight(beam, world, offset, depth, config.y, config.z, shadows);
    if (seen <= 0.0 || config.w < 0.5) return seen;
    const vec3 toward = beam.direction.xyz;
    const float t = -dot(beam.plane, vec4(world, 1)) / dot(beam.plane.xyz, toward);
    const vec4 at = vec4(world + t * toward, 1);
    if (i < count) {
        // A straight continuation across a second aperture is no longer a one-link beam,
        // even for receivers that opt out of geometry shadows.
        for (int k = 0; k < int(config.w); ++k) {
            const KinPortalSun route = KIN_LAMP_FRAME.portal[7 - k];
            if (int(route.aperture.x) != i) continue;
            const vec3 exit_point = (route.shadow_matrix * at).xyz;
            const vec3 sun = mat3(route.shadow_matrix) * toward;
            if (kin_light_path(exit_point + sun * 0.001, sun, 0, 1e30) < 0.0)
                return 0.0;
            break;
        }
        return seen;
    }
    const KinPortalSun route = KIN_LAMP_FRAME.portal[7 - (i - count)];
    const int first = int(route.aperture.x), second = int(route.aperture.y);
    if (kin_light_path(world, toward, first + 1, 1e30) < 0.0) return 0.0;
    const KinPortalSun next = KIN_LAMP_FRAME.portal[second];
    const vec3 exit_point = (route.shadow_matrix * at).xyz + next.direction.xyz * 0.001;
    if (kin_light_path(exit_point, next.direction.xyz, second + 1, 1e30) < 0.0) return 0.0;
    // The second map contains the middle and final segments. Start just past the exit
    // to avoid self-shadowing on the reciprocal opening. Apply shadow strength only once.
    return min(seen, kin_portal_sunlight(next, exit_point, vec3(0), depth, config.y, config.z, shadows));
}
#endif

#ifdef KIN_LIGHTS_BINDING
// The map fills both axes. local_a gives the larger texel size for depth bias.
vec2 kin_lamp_texel(vec2 half_size, float depth, int layer) {
    return half_size * (depth * locals.local_a[layer].y / max(half_size.x, half_size.y));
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
    const vec2 filter_width = kin_lamp_texel(half_size, depth, layer) * (3.0 * locals.local_b[layer].z);
    if (any(lessThanEqual(filter_width, vec2(0.0)))) return 1.0;
    const vec2 coverage = smoothstep(vec2(0.0), filter_width, margin);
    return coverage.x * coverage.y;
}
#endif

#undef KIN_LAMP_FRAME
