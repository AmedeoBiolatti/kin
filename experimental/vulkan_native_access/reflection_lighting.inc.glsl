// The same equirectangular convention as kin_material. Directions are in the final room's world space.
vec2 environment_uv(vec3 d) {
    vec2 turn = p.environment.zw;
    vec2 xz = vec2(dot(turn, d.xz), dot(turn, vec2(d.z, -d.x)));
    float longitude = dot(xz, xz) > 0.0 ? atan(xz.y, xz.x) : 0.0;
    return vec2(0.5 + longitude / (2.0 * PI), 0.5 - asin(clamp(d.y, -1.0, 1.0)) / PI);
}

vec3 ambient_light(vec3 d) {
    if (p.environment.y > 0.0)
        return textureLod(uEnvIrradiance, environment_uv(d), 0.0).rgb * p.environment.x;
    return mix(p.ground.rgb, p.ambient.rgb, d.y * .5 + .5);
}

// Estimate kin_reflection_footprint without screen derivatives. Project the triangle onto the plane
// perpendicular to the ray, then measure the RMS change of its smooth normal across a pixel.
float environment_footprint(vec3 ab, vec3 ac, vec3 db, vec3 dc, vec3 normal, vec3 way, float distance) {
    float norm2 = dot(normal, normal);
    if (norm2 < 1e-12 || dot(db, db) + dot(dc, dc) == 0.0)
        return 0.0;
    // Differentiate the normalized interpolant, including nonuniform instance scale.
    db -= normal * (dot(normal, db) / norm2);
    dc -= normal * (dot(normal, dc) / norm2);
    // u/det and v/det are the gradients of the two barycentric coordinates on that plane.
    vec3 u = cross(way, ac), v = cross(ab, way);
    float det = dot(ab, u);
    float slope2 = dot(db, db) * dot(u, u) + dot(dc, dc) * dot(v, v) + 2.0 * dot(db, dc) * dot(u, v);
    float width = 2.0 * (receiver_depth + distance) * p.sizes.x;
    float turn = width * sqrt(max(slope2, 0.0) / max(2.0 * det * det * norm2, 1e-30));
    return sqrt(min(2.0 * turn, 1.0)); // the reflected direction turns twice as far as the normal
}

// The continuing ray carries only the part of the specular response it can replace.
struct SpecularBounce {
    vec3 origin, way;
    vec3 weight, fallback; // fallback already includes the separate base and coat weights
};

vec3 reflected_sky(vec3 mirror, vec3 bent, float blur) {
    if (p.environment.y > 0.0)
        return textureLod(uEnvSpecular, vec3(environment_uv(mirror), 0.0), blur * p.environment.y).rgb *
               p.environment.x;
    return ambient_light(bent);
}

// A weak dielectric highlight does not warrant another query, but its grazing reflection can.
vec3 continuation(vec3 response, float blur) {
    float strength = max(max(response.r, response.g), response.b);
    return response * (1.0 - smoothstep(.06, .18, blur)) * smoothstep(.05, .15, strength);
}

#include "kin_area_specular.inc.glsl"
#define kin_area_emitters kin_area_shading
float kin_area_strength(uint emitter) { return 1.0; } // gi_area applied this frame's strength before upload
#include "kin_area_emitter.inc.glsl"
#undef kin_area_emitters

// Four visibility rays per polygon. As in kin_area_light, normalize the quadrature by its
// unshadowed result, so an unobstructed polygon always gives its exact clipped form factor.
float area_visibility(KinAreaEmitter m, vec3 hit, vec3 n, vec3 shading) {
    vec3 origin = hit + n * p.tuning.y;
    float total = 0.0, visible = 0.0;
    for (int i = 0; i < 4; ++i) {
        // Two Gauss nodes per axis. The first coordinate of a triangle uses weight t.
        bool near_edge = i < 2;
        float u = near_edge ? 0.211324871 : 0.788675129;
        float v = (i & 1) == 0 ? 0.211324871 : 0.788675129;
        float weight = 1.0;
        if (m.triangle) {
            u = near_edge ? 0.355051011 : 0.844948947;
            v *= u;
            weight = near_edge ? 0.181958616 : 0.318041384;
        }
        vec3 sample_point = m.P0 + u * m.P1 + v * m.P2;
        vec3 d = sample_point - hit;
        float d2 = max(dot(d, d), 1e-12);
        weight *= max(dot(shading, d), 0.0) * abs(dot(m.ne, d)) / (d2 * d2);
        if (weight <= 0.0)
            continue;
        vec3 segment = sample_point - origin;
        float len = length(segment);
        total += weight;
        float seen = len > 2.0 * p.tuning.z ? visibility(hit, n, segment / len, len - p.tuning.z) : 1.0;
        visible += weight * seen;
    }
    return total > 0.0 ? visible / total : 1.0;
}

vec3 area_lighting(Surface s, vec3 hit, vec3 n, float roughness, vec3 dielectric, float coverage) {
    uint count = uint(p.local.probes.z);
    float intensity = p.probes.bias.z;
    vec3 direct = vec3(0);
    for (uint e = 0u; e < count; ++e) {
        KinAreaEmitter emitter = kin_area_load(e);
        if (kin_area_wants(emitter, hit, s.n)) {
            float form = kin_area_form_factor(emitter, hit, s.n);
            if (form > 0.0)
                direct += emitter.radiance * (form * area_visibility(emitter, hit, n, s.n));
        }
    }
    direct *= intensity * coverage;
    // Match the main view's aggregate visibility for the LTC highlights.
    return s.diffuse * (vec3(1) - dielectric) * direct +
           kin_area_specular(s, s.n, roughness, direct, hit, count, intensity);
}

#define KIN_LAMP_FRAME params
#define KIN_LAMP_RAYS
#include "kin_portal_lamp.inc.glsl"
#undef KIN_LAMP_RAYS

// The start is already biased. Stop short of the opening or the physical lamp.
bool light_segment_clear(vec3 start, vec3 segment) {
    float len = length(segment);
    return len <= 2.0 * p.tuning.z || visibility(start, vec3(0), segment / len, len - p.tuning.z) > 0.0;
}

// Trace the prescribed path, including the final segment. The aperture test uses the
// true receiver, independently of shadow bias and whether geometry shadows are enabled.
// For finite lights the target is unfolded into the receiver's room, for the sun it is a direction.
float direct_path(vec3 hit, vec3 n, vec3 target, int first, int second, bool sun, float strength) {
    vec3 start = hit + n * p.tuning.y;
    float remaining = p.tuning.x;
    float seen = 1.0;
    for (int step = 0; step < 3; ++step) {
        int link = step == 0 ? first : (step == 1 ? second : 0);
        vec3 ray = sun ? target : target - hit;
        float crossing = kin_light_path(hit, ray, link, sun ? 1e30 : 1.0);
        if (crossing < 0.0)
            return 0.0;
        if (link == 0) {
            if (strength > 0.0 && seen == 1.0) {
                if (sun) {
                    if (remaining > p.tuning.z && visibility(start, vec3(0), target, remaining) == 0.0)
                        return 1.0 - strength;
                } else if (!light_segment_clear(start, target - start))
                    return 0.0;
            }
            return seen;
        }
        KinRayPortal portal = p.portals[link - 1];
        vec4 plane = transpose(portal.to_entry)[2];
        vec3 entry = hit + crossing * ray;
        float side = dot(plane, vec4(start, 1));
        vec3 biased_ray = sun ? target : target - start;
        vec3 segment = side > 0.0 ? biased_ray * (-side / dot(plane.xyz, biased_ray)) : vec3(0);
        float len = length(segment);
        if (strength > 0.0 && seen == 1.0 && (!sun || remaining > p.tuning.z)) {
            if (sun && len > remaining)
                segment = target * remaining;
            if (!light_segment_clear(start, segment))
                seen = 1.0 - strength;
        }
        remaining -= len;
        vec3 biased_entry = side > 0.0 ? start + biased_ray * (-side / dot(plane.xyz, biased_ray)) : entry;
        start = (portal.through * vec4(biased_entry, 1)).xyz;
        hit = (portal.through * vec4(entry, 1)).xyz;
        target = (portal.through * vec4(target, sun ? 0.0 : 1.0)).xyz;
        vec3 outgoing = sun ? target : target - hit;
        if (!sun && length(outgoing) <= 2.0 * p.tuning.z)
            return step == 0 && second != 0 ? 0.0 : seen;
        hit += normalize(outgoing) * p.tuning.z; // beyond the reciprocal opening
    }
    return 0.0;
}

// Use the incident ray in the final room as the view.
vec3 reflected_lighting(Material m, vec3 hit, vec3 n, vec3 shading, vec3 to_eye, float footprint,
                        vec4 layers, bool can_continue, out SpecularBounce next) {
    float occlusion = clamp(layers.x, 0.0, 1.0);
    float coat = layers.y;
    float coat_roughness = clamp(layers.z, 0.045, 1.0);
    vec3 base = m.albedo_side.rgb;
    float metallic = clamp(m.mask.w, 0.0, 1.0);
    float roughness = clamp(m.emission.w, 0.045, 1.0);
    float dielectric_f0 = 0.08 * layers.w;
    vec3 f0 = mix(vec3(dielectric_f0), base, metallic);
    float nv = clamp(dot(shading, to_eye), 0.0, 1.0);
    vec2 ab = environment_brdf(roughness, nv);
    bool multi = p.fill_colour.w > 0.5;
    vec3 boost = multi ? vec3(1) + f0 * (1.0 / max(ab.x + ab.y, 1e-3) - 1.0) : vec3(1);
    Surface s = Surface(shading, to_eye, nv, roughness * roughness, base * (1.0 - metallic), f0, boost,
                        vec3(0), coat, coat_roughness * coat_roughness, dielectric_f0, 0.0, vec2(1));

    // The GGX mip already accounts for roughness. Only the broader probe lookup bends toward the normal.
    vec3 mirror = reflect(-to_eye, shading);
    vec3 r = mix(mirror, shading, s.alpha);
    r = dot(r, r) > 1e-12 ? normalize(r) : shading;
    vec3 around = ambient_light(shading);
    float blur = max(roughness, footprint);
    vec3 above = reflected_sky(mirror, r, blur);
    float coat_blur = max(coat_roughness, footprint);
    vec3 coat_above = vec3(0);
    if (coat > 0.0) {
        vec3 bent = mix(mirror, shading, s.coat_alpha);
        bent = dot(bent, bent) > 1e-12 ? normalize(bent) : shading;
        coat_above = reflected_sky(mirror, bent, coat_blur);
    }
    // Match raster precedence: GI replaces local diffuse, local reflections replace GI specular.
    if (p.local.probes.x > 0.5) {
        vec4 diffuse = kin_probe_irradiance(hit, shading);
        around = diffuse.rgb + around * (1.0 - diffuse.a);
    }
    float coverage = 0.0;
    if (p.probes.counts.w > .5) {
        vec3 irradiance[4];
        if (kin_gi_light(p.probes, hit, shading, to_eye, vec3[4](shading, r, shading, shading),
                         2, irradiance, coverage)) {
            around = mix(around, irradiance[0] * p.probes.bias.z, coverage);
            // Match the raster GI resolve. Keep sharp reflections only where the probes see the sky,
            // plus what they see brighter than it.
            vec3 traced = irradiance[1] * p.probes.bias.z;
            vec3 open = ambient_light(r);
            vec3 seen = clamp(traced / max(open, vec3(1e-6)), 0.0, 1.0);
            vec3 surfaces = max(traced - open, vec3(0));
            float smooth_share = (1.0 - roughness) * (1.0 - roughness);
            above = mix(above, mix(traced, above * seen + surfaces, smooth_share), coverage);
            if (coat > 0.0) {
                float coat_smooth = (1.0 - coat_roughness) * (1.0 - coat_roughness);
                coat_above = mix(coat_above, mix(traced, coat_above * seen + surfaces, coat_smooth), coverage);
            }
        }
    }
    if (p.local.probes.x > 0.5) {
        float own;
        vec4 local = kin_probe_reflection(hit, mirror, blur * p.local.probes.y, own);
        above = local.rgb + above * (1.0 - local.a);
        if (coat > 0.0) {
            vec4 coated = kin_probe_reflection(hit, mirror, coat_blur * p.local.probes.y, own);
            coat_above = coated.rgb + coat_above * (1.0 - coated.a);
        }
    }
    vec3 dielectric = multi ? sky_reflectance(vec3(dielectric_f0), ab) : vec3(dielectric_f0 * ab.x + ab.y);
    vec3 metal = multi ? sky_reflectance(base, ab) : base * ab.x + ab.y * fresnel_edge(base);
    // Match kin_coated. Occlusion applies only to indirect light, including a continuing ray.
    float under = 1.0 - coat * fresnel(vec3(0.04), nv).x;
    vec3 specular = under * mix(dielectric, metal, metallic);
    vec3 coat_specular = vec3(0);
    if (coat > 0.0)
        coat_specular = coat * sky_reflectance(vec3(0.04), environment_brdf(coat_roughness, nv));
    next.weight = vec3(0);
    if (can_continue && nv > 0.0 && dot(mirror, n) > 0.0 && (blur < .18 || (coat > 0.0 && coat_blur < .18))) {
        // Both lobes point along the same mirror ray but see different mip levels on a miss.
        vec3 base_ray = continuation(specular, blur);
        vec3 coat_ray = continuation(coat_specular, coat_blur);
        next.weight = occlusion * (base_ray + coat_ray);
        next.fallback = occlusion * (base_ray * above + coat_ray * coat_above);
        next.origin = hit + n * p.tuning.y;
        next.way = mirror;
        specular -= base_ray;
        coat_specular -= coat_ray;
    }
    vec3 diffuse = under * s.diffuse * (vec3(1) - dielectric) * around;
    vec3 light = occlusion * (diffuse + specular * above + coat_specular * coat_above);

    if (p.local.probes.z > 0.0 && coverage > 0.0 && p.probes.bias.z > 0.0)
        light += area_lighting(s, hit, n, roughness, dielectric, coverage);

    vec3 sun = p.sun_direction.xyz;
    if (any(greaterThan(p.sun_colour.rgb, vec3(0)))) {
        Surface disc = s;
        disc.alpha = max(s.alpha, p.sun_colour.w);
        disc.coat_alpha = max(s.coat_alpha, p.sun_colour.w);
        // A zero index denotes the straight path. Only unfold second openings
        // whose fronts can face the first exit, as precomputed for this view.
        for (int i = 0; i <= int(p.portal_count); ++i) {
            uint candidates = i == 0 ? 0u : uint(p.portals[i - 1].opening.z);
            int second = 0;
            for (;;) {
                vec3 toward = sun;
                if (second != 0)
                    toward = transpose(mat3(p.portals[second - 1].through)) * toward;
                if (i != 0)
                    toward = transpose(mat3(p.portals[i - 1].through)) * toward;
                if (dot(shading, toward) > 0.0) {
                    float seen = direct_path(hit, n, toward, i, second, true, p.sun_direction.w);
                    if (seen > 0.0)
                        light += shade(disc, toward, p.sun_colour.rgb * seen);
                }
                if (candidates == 0u)
                    break;
                second = findLSB(candidates) + 1;
                candidates &= candidates - 1u;
            }
        }
    }
    vec3 fill = p.fill_direction.xyz;
    if (dot(shading, fill) > 0.0 && any(greaterThan(p.fill_colour.rgb, vec3(0)))) {
        float seen = 1.0;
        if (p.fill_direction.w > 0.0)
            seen = mix(1.0, visibility(hit, n, fill, p.tuning.x), p.fill_direction.w);
        light += shade(s, fill, p.fill_colour.rgb * seen);
    }
    for (uint j = 0; j < p.batch.z; ++j) {
        Lamp lamp = p.lamps[j];
        vec3 to = lamp.at.xyz - hit;
        float d2 = dot(to, to);
        float r2 = d2 / (lamp.at.w * lamp.at.w);
        if (r2 >= 1.0 || dot(to, shading) <= 0.0)
            continue;
        vec3 toward = to * inversesqrt(max(d2, 1e-12));
        float window = 1.0 - r2 * r2;
        if (lamp.axis.w > -1.5)
            window *= clamp((dot(-toward, lamp.axis.xyz) - lamp.axis.w) * lamp.cone.x, 0.0, 1.0);
        if (window <= 0.0)
            continue;
        // The virtual position already accounts for the complete distance and rotated cone.
        float strength = lamp.cone.y > 0.0 && d2 < lamp.cone.y * lamp.cone.y ? 1.0 : 0.0;
        if (direct_path(hit, n, lamp.at.xyz, int(lamp.cone.z), int(lamp.cone.w), false, strength) <= 0.0)
            continue;
        Surface local = s;
        float span = sqrt(clamp(lamp.colour.w / max(d2, 1e-8), 0.0, 1.0));
        local.alpha = max(s.alpha, span);
        local.coat_alpha = max(s.coat_alpha, span);
        light += shade(local, toward, lamp.colour.rgb * (window * window / max(d2, lamp.colour.w)));
    }
#ifdef KIN_NEAR_LIGHT
    // The receiver already gets an exact emitter's light from the area lights. Those have no maps.
    if (p.local.probes.z > 0.0 && (m.maps.x | m.maps.y) == 0u)
        return light;
#endif
    return m.emission.rgb + light;
}
