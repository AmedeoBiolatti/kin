// Shared shadow sampling. The caller supplies frame, locals, vWorld,
// material.params.z and shadow_offset_normal(n).
#include "kin_features.inc.glsl"

// Keep the larger filter out of the plain mesh pipelines. Even a uniform
// branch around it increases their register pressure on some GPUs.
#ifdef KIN_LIGHTS
// A stationary disk keeps the pattern independent of camera motion and TAA.
const vec2 sun_disk[16] = vec2[16](
    vec2(0.1592, 0.0769), vec2(-0.2933, 0.0880),
    vec2(0.2024, -0.3395), vec2(0.0948, 0.4580),
    vec2(-0.4301, -0.3103), vec2(0.5823, -0.0682),
    vec2(-0.4167, 0.4823), vec2(-0.0199, -0.6844),
    vec2(0.5077, 0.5229), vec2(-0.7692, -0.0451),
    vec2(0.6283, -0.5113), vec2(-0.1234, 0.8388),
    vec2(-0.4958, -0.7317), vec2(0.8936, 0.2126),
    vec2(-0.8317, 0.4631), vec2(0.3107, -0.9339));

// A blocker at distance d casts a penumbra of radius d * tan(sun_angle / 2).
// Estimate the distance in four bands with the existing comparison sampler.
// Raising the reference rejects nearer blockers in reverse Z. Probing on
// both sides finds blockers even on the lit side of a shadow edge.
float soft_sun(int k, vec2 uv, float ref, vec2 gradient) {
    vec2 scale = frame.cascade_bias[k].zw;
    float unit = 1.0 / max(max(scale.x, scale.y), 1e-6);
    float bands = 0.0;
    for (int i = 0; i < 4; ++i) {
        float separation = (2.5 + 2.0 * float(i)) * unit;
        vec2 step_uv = scale * separation * frame.shadow.z;
        vec2 a = vec2(step_uv.x, 0.0), b = vec2(0.0, step_uv.y);
        float z = ref + separation;
        vec2 dz = gradient * step_uv;
        float x = min(texture(uShadow, vec4(uv + a, float(k), z + dz.x)),
                      texture(uShadow, vec4(uv - a, float(k), z - dz.x)));
        float y = min(texture(uShadow, vec4(uv + b, float(k), z + dz.y)),
                      texture(uShadow, vec4(uv - b, float(k), z - dz.y)));
        bands += 1.0 - min(x, y);
    }
    if (bands <= 0.0) return -1.0; // keep the original contact filter
    vec2 radius = max(vec2(1.0), scale * unit * (1.5 + 2.0 * bands)) * frame.shadow.z;
    float lit = 0.0;
    for (int i = 0; i < 16; ++i) {
        vec2 tap = sun_disk[i] * radius;
        lit += texture(uShadow, vec4(uv + tap, float(k), ref + dot(gradient, tap)));
    }
    return lit / 16.0;
}
#endif

bool sun_derivatives() {
#ifdef KIN_LIGHTS
    return frame.shadow.y > 0.5 || (KIN_HAS_SOFT_SUN && frame.shadow.w > 0.0);
#else
    return frame.shadow.y > 0.5;
#endif
}

// The share of the sun one cascade lets through: comparisons against its
// layer of the shadow map, from a point pushed a little off the surface (no
// self-shadowing acne). Reverse Z: the map keeps the depth nearest the sun,
// the greatest. -1 where the point is outside the cascade's map.
float cascade_light(int k, vec3 n, vec3 world_dx, vec3 world_dy) {
    const vec3 offset_normal = shadow_offset_normal(n);
    const vec4 clip = frame.shadow_matrix[k] * vec4(vWorld + offset_normal * frame.cascade_bias[k].y, 1.0);
    const vec3 ndc = clip.xyz / clip.w;
    const vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0 || ndc.z < 0.0 || ndc.z > 1.0) {
        return -1.0;
    }
    vec2 gradient = vec2(0.0);
    if (sun_derivatives()) {
        // Directional maps are orthographic. Transform world derivatives with
        // the selected matrix rather than differentiating across cascade IDs.
        const vec3 dx = (frame.shadow_matrix[k] * vec4(world_dx, 0.0)).xyz;
        const vec3 dy = (frame.shadow_matrix[k] * vec4(world_dy, 0.0)).xyz;
        const vec2 ux = dx.xy * vec2(0.5, -0.5), uy = dy.xy * vec2(0.5, -0.5);
        const float determinant = ux.x * uy.y - ux.y * uy.x;
        if (abs(determinant) > 1e-12) {
            gradient = vec2(dx.z * uy.y - dy.z * ux.y, ux.x * dy.z - uy.x * dx.z) / determinant;
        }
    }
#ifdef KIN_LIGHTS
    if (KIN_HAS_SOFT_SUN && frame.shadow.w > 0.0) {
        // Fractional disk offsets have independent bilinear phases.
        float bias = frame.shadow.z * (abs(gradient.x) + abs(gradient.y));
        float lit = soft_sun(k, uv, ndc.z + frame.cascade_bias[k].x + bias, gradient);
        if (lit >= 0.0) return lit;
        if (frame.shadow.y < 0.5) gradient = vec2(0.0);
    }
#endif
    // Bilinear comparisons span two texel centers on each axis. Their reach
    // depends on subtexel phase and can approach a full texel, not just half.
    // All integer-offset PCF taps share this phase. Bound the greatest plane
    // depth at their four centers without lifting the whole receiver.
    const vec2 phase = fract(uv / frame.shadow.z - 0.5);
    const float filter_bias = frame.shadow.z * (dot(max(gradient, vec2(0.0)), 1.0 - phase)
                                               + dot(max(-gradient, vec2(0.0)), phase));
    const float ref = ndc.z + frame.cascade_bias[k].x + filter_bias;
    float lit = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const vec2 tap = vec2(x, y) * frame.shadow.z;
            lit += texture(uShadow, vec4(uv + tap, float(k), ref + dot(gradient, tap)));
        }
    }
    return lit / 9.0;
}

// How much of the sun reaches here. With cascades, the one whose slice of
// the view holds this depth, faded into the next over the last tenth of its
// range (so the border isn't a visible seam); one map is just cascade 0.
float sunlight(vec3 n, vec3 world_dx, vec3 world_dy) {
    // The ordinary world-space sun stops at a portal; its transported path is shaded separately.
#ifdef KIN_PORTAL_SUN
    for (int i = 0; i < (KIN_HAS_PORTALS ? int(frame.portal_sun.x) : 0); ++i) {
        if (kin_portal_crossing(frame.portal[i], vWorld, frame.sun_direction.xyz, false)) {
            return 0.0;
        }
    }
#endif
    if (frame.flags.z < 0.5 || material.params.z < 0.5) {
        return 1.0;
    }
    const int count = int(frame.shadow.x);
    if (count <= 1) {
        const float one = cascade_light(0, n, world_dx, world_dy);
        return one < 0.0 ? 1.0 : one;
    }
    const float depth = dot(vWorld - frame.eye.xyz, frame.cascade_forward.xyz);
    int k = 0;
    for (int i = 0; i < count - 1; ++i) {
        k += depth > frame.cascade_end[i] ? 1 : 0;
    }
    float lit = cascade_light(k, n, world_dx, world_dy);
    if (k < count - 1 && depth > frame.cascade_blend[k]) {
        const float t = clamp((depth - frame.cascade_blend[k]) / max(frame.cascade_end[k] - frame.cascade_blend[k], 1e-4), 0.0, 1.0);
        const float next = cascade_light(k + 1, n, world_dx, world_dy);
        // Outside one's map (its fit stops at the area), the other's word stands.
        lit = lit < 0.0 ? next : next < 0.0 ? lit : mix(lit, next, t);
    }
    return lit < 0.0 ? 1.0 : lit;
}

// Custom surface shaders can sample sunlight directly. Call outside varying
// branches so receiver-plane derivatives are defined across the pixel quad.
float sunlight(vec3 n) {
    vec3 world_dx = vec3(0.0), world_dy = vec3(0.0);
    if (sun_derivatives()) { world_dx = dFdx(vWorld); world_dy = dFdy(vWorld); }
    return sunlight(n, world_dx, world_dy);
}

#ifdef KIN_LIGHTS
// The clipped pixel in portal shadow texels. A plain lamp keeps its regular PCF grid.
struct KinShadowFootprint {
    vec2 span;
    vec2 offset;
    vec2 radius;
    vec2 ramp;
    vec2 gradient; // reciprocal depth per texel along the opening axes
};
const KinShadowFootprint kin_plain_shadow = KinShadowFootprint(vec2(0), vec2(0), vec2(0), vec2(0), vec2(0));

// The share of a local light's shadow map that lets this surface point's light through (a spot's map, or a face of a
// point light's cube; `layer` is the map's index, locals.local_c its place in the array): comparisons in the layer's corner of the array, from a point pushed a little off the surface,
// the reference moved toward the light by a bias of texels that grows with the surface's slope to it. Reverse Z, a
// perspective depth: depth(d) = near (far / d - 1) / (far - near). -1 where the point is outside the map's view.
// `offset_normal` is shadow_offset_normal's: the push and the slope are the mesh's own, not a normal map's.
float local_light_at(int layer, vec3 offset_normal, vec3 l, vec3 world, KinShadowFootprint pixel) {
    const vec4 a = locals.local_a[kin_local_light(layer)];
    const vec4 b = locals.local_b[kin_local_light(layer)];
    const vec4 centre = kin_local_clip(layer, world);
    const float texel_world = centre.w * a.y;
    // A sideways normal offset can move a subpixel sample outside the slit.
    // Keep that sample in the opening and apply its bias in depth only.
    const bool projected = any(greaterThan(pixel.span, vec2(0.0)));
    const vec4 clip = projected ? centre : kin_local_clip(layer, world + offset_normal * (b.y * texel_world));
    if (clip.w <= a.z) {
        return -1.0;
    }
    const vec2 ndc = clip.xy / clip.w;
    const vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0 || clip.w > a.w) {
        return -1.0;
    }
    const float n_l = clamp(dot(offset_normal, l), 0.0, 1.0);
    const float slope = min(sqrt(max(1.0 - n_l * n_l, 0.0)) / max(n_l, 0.05), 12.0);
    float bias = texel_world * b.x * (1.0 + slope);
    if (projected) bias += texel_world * b.y * n_l;
    const float d = max(clip.w - bias, a.z);
    const vec2 gradient = pixel.gradient * (a.z * a.w / (a.w - a.z));
    const float ref = a.z * (a.w / d - 1.0) / (a.w - a.z) + dot(gradient, pixel.offset);
    const float texel = locals.local.x;
    // (The map is a square of its layer from c.xy, a.x of its side: the taps are kept inside it.)
    const vec4 c = locals.local_c[layer];
    const vec2 base = c.xy + uv * a.x;
    const vec2 lo = c.xy + vec2(0.5 * texel), hi = c.xy + vec2(a.x - 0.5 * texel);
    // A portal slit can project many map texels onto one pixel.
    const vec2 spread = max(pixel.span / 3.0 - b.z, vec2(0.0));
    // A long, nearly rectangular footprint can use equal weights like
    // ordinary PCF. Leave at least half a texel at each end of the slit
    // so the bilinear filter cannot pick up light past a blocking edge.
    const float span = max(pixel.span.x, pixel.span.y);
    const float ramp = max(pixel.ramp.x, pixel.ramp.y);
    const bool slit = span >= 24.0 * max(b.z, 1.0) && ramp < 3.0 &&
                      max(pixel.radius.x, pixel.radius.y) > 4.0 * min(pixel.radius.x, pixel.radius.y);
    float equal_weight = 0.0;
    if (slit || all(equal(spread, vec2(0.0)))) {
        const vec2 major = pixel.span.x > pixel.span.y ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
        const vec2 along = slit ? major * (span / 24.0) : vec2(0.0, b.z);
        const vec2 across = slit ? major.yx * (b.z + spread) : vec2(b.z, 0.0);
        const vec2 tap_gradient = slit ? gradient : vec2(0.0);
        const int rows = slit ? 8 : 3;
        float lit = 0.0;
        for (int y = 0; y < rows; ++y) {
            for (int x = -1; x <= 1; ++x) {
                // Stagger the three columns to cover 24 distinct positions
                // along the slit, centred on the visible interval.
                const float v = slit ? float(3 * y + x) - 10.5 : float(y - 1);
                const vec2 tap = along * v + across * float(x);
                const vec2 q = clamp(base + tap * texel, lo, hi);
                lit += texture(uLocalShadow, vec4(q, c.z, ref - dot(tap_gradient, tap)));
            }
        }
        if (!slit) return lit / 9.0;
        // Rolling a slit moves the corners across the pixel. Fade into
        // the weighted grid instead of moving all the samples at once.
        equal_weight = lit / 24.0;
        if (ramp <= 0.5) return equal_weight;
    }
    // Let the wider interval choose the grid. Opening the ends of a slit
    // should leave the samples across its width in place.
    const float widest = max(spread.x, spread.y);
    const float spacing = max(b.z, 1e-5);
    const float blend = smoothstep(0.0, spacing, widest);
    // The stagger couples the two axes. Fade in the short axis's corner
    // weights gradually, until its spread reaches a third of the longer one.
    const vec2 taper = smoothstep(vec2(0.0), vec2(max(spacing, widest / 3.0)), spread);
    const int first = blend == 1.0 ? 5 : 3;
    const int last = blend == 0.0 ? 3 : 5;
    const vec2 inv_ramp = 1.0 / max(pixel.ramp, vec2(1e-6));
    float result = 0.0;
    for (int side = first; side <= last; side += 2) {
        const float outer = 0.5 * float(side - 1);
        const vec2 step_size = spread * (3.0 / float(side));
        float lit = 0.0, total = 0.0;
        for (int y = 0; y < side; ++y) {
            for (int x = 0; x < side; ++x) {
                const vec2 axis = vec2(x, y) - outer;
                // Swap the inner and outer offsets on the 5x5 grid. Each
                // axis still has 25 distinct positions, but an oblique strip
                // no longer crosses a whole straight row at once.
                const vec2 across = vec2(axis.y, -axis.x);
                const vec2 stagger = side == 5 ? 3.0 * sign(across) - across : across;
                const vec2 tap = axis * (b.z / outer) + (axis + stagger / float(side)) * step_size;
                const vec2 q = clamp(base + tap * texel, lo, hi);
                // Both map axes run opposite the opening axes.
                const vec2 d = pixel.radius - abs(pixel.offset - tap);
                const vec2 density = mix(vec2(1.0), clamp(d * inv_ramp, 0.0, 1.0), taper);
                const float weight = density.x * density.y;
                lit += weight * texture(uLocalShadow, vec4(q, c.z, ref - dot(gradient, tap)));
                total += weight;
            }
        }
        result += (side == 3 ? 1.0 - blend : blend) * lit / max(total, 1e-6);
    }
    return slit ? mix(equal_weight, result, smoothstep(0.5, 3.0, ramp)) : result;
}

float local_light(int layer, vec3 offset_normal, vec3 l) {
    return local_light_at(layer, offset_normal, l, vWorld, kin_plain_shadow);
}

// Its share of the light, with the shadow faded out toward `b.w` from the light (1: no shadow, or not in the map's view).
float local_shadow_at(int layer, vec3 offset_normal, vec3 l, float distance, vec3 world, KinShadowFootprint pixel) {
    float lit = local_light_at(layer, offset_normal, l, world, pixel);
    if (lit < 0.0) {
        return 1.0;
    }
    const float end = locals.local_b[kin_local_light(layer)].w;
    return mix(lit, 1.0, smoothstep(0.8 * end, end, distance));
}

float local_shadow(int layer, vec3 offset_normal, vec3 l, float distance) {
    return local_shadow_at(layer, offset_normal, l, distance, vWorld, kin_plain_shadow);
}

// A point light's: the face its direction from the light falls in (the axis it is longest along), its layer of the
// cube whose first is `first` (-1: no shadow).
float point_light_shadow_from(float first, vec3 offset_normal, vec3 toward, float distance) {
    if (first < 0.0) {
        return 1.0;
    }
    const vec3 from_light = -toward;
    const vec3 m = abs(from_light);
    int face;
    if (m.x >= m.y && m.x >= m.z) {
        face = from_light.x < 0.0 ? 1 : 0;
    } else if (m.y >= m.z) {
        face = from_light.y < 0.0 ? 3 : 2;
    } else {
        face = from_light.z < 0.0 ? 5 : 4;
    }
    return local_shadow(int(first) + face, offset_normal, toward, distance);
}

// The point light `i` of frame.lights'.
float point_light_shadow(int i, vec3 offset_normal, vec3 toward, float distance) {
    return point_light_shadow_from(locals.point_shadow[i].x, offset_normal, toward, distance);
}

// One of the moon's cascades, as cascade_light is the sun's; -1 outside its map.
float moon_cascade_light(int k, vec3 offset_normal) {
    const vec4 clip = locals.moon_matrix[k] * vec4(vWorld + offset_normal * locals.moon_bias[k].y, 1.0);
    const vec3 ndc = clip.xyz / clip.w;
    const vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0 || ndc.z < 0.0 || ndc.z > 1.0) {
        return -1.0;
    }
    const float ref = ndc.z + locals.moon_bias[k].x;
    float lit = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            lit += texture(uMoonShadow, vec4(uv + vec2(x, y) * locals.moon.x, float(k), ref));
        }
    }
    return lit / 9.0;
}

// How much of the moon reaches here: its cascade for this depth, faded into the next as the sun's are, then by its strength.
float moonlight(vec3 offset_normal) {
    const int count = int(locals.counts.y);
    if (count < 1 || material.params.z < 0.5) {
        return 1.0;
    }
    const float depth = dot(vWorld - frame.eye.xyz, frame.cascade_forward.xyz);
    int k = 0;
    for (int i = 0; i < count - 1; ++i) {
        k += depth > locals.moon_end[i] ? 1 : 0;
    }
    float lit = moon_cascade_light(k, offset_normal);
    if (k < count - 1 && depth > locals.moon_blend[k]) {
        const float t = clamp((depth - locals.moon_blend[k]) / max(locals.moon_end[k] - locals.moon_blend[k], 1e-4), 0.0, 1.0);
        const float next = moon_cascade_light(k + 1, offset_normal);
        lit = lit < 0.0 ? next : next < 0.0 ? lit : mix(lit, next, t);
    }
    return lit < 0.0 ? 1.0 : mix(1.0, lit, locals.counts.z);
}
#endif
