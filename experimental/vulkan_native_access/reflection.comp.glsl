#version 460
#extension GL_EXT_ray_query : require
#ifdef KIN_PROBE_MAPS
#extension GL_EXT_nonuniform_qualifier : require
#endif
#define KIN_REFLECTIONS
#define COUNT(field)
#include "kin_portal_ray.inc.glsl"
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;
layout(std430, set = 0, binding = 1) buffer Reflection {
    uint result[];
};
// These slots hold the probe list and optional counters in GI dispatches.
layout(std430, set = 0, binding = 2) readonly buffer KinAreaLtc { vec4 kin_area_ltc[]; };
layout(std430, set = 0, binding = 9) readonly buffer KinAreaShading { vec4 kin_area_shading[]; };
layout(set = 0, binding = 3) uniform sampler2D uDepth;
layout(set = 0, binding = 7) uniform sampler2D uNormals;
layout(set = 0, binding = 8) uniform sampler2D uGuide;
layout(set = 0, binding = 11) uniform sampler3D atlases[3];
layout(set = 0, binding = 12) uniform sampler2DArray uEnvSpecular; // layer zero is the environment
layout(set = 0, binding = 13) uniform sampler2D uEnvIrradiance;
#define uGiIrradiance atlases[0]
#define uGiMoments atlases[1]
#define uGiProbes atlases[2]
#define KIN_GI_PROBES
#include "kin_gi.inc.glsl"
const float PI = 3.14159265359;
#include "kin_brdf.inc.glsl"
struct LocalProbes {
    vec4 probes; // xy: probe count and last specular level, z: exact area emitter count, w: SSR intensity
    vec4 probe[16 * 6];
};
struct Lamp {
    vec4 at, colour, axis, cone;
};
layout(std430, set = 0, binding = 6) readonly buffer Params {
    mat4 to_world;
    vec4 unproject_xy, unproject_zw, sizes; // pixel half-angle, sample number (0 for mirror), width, height
    uvec4 batch; // x: second bounce enabled, y: valid glossy history, z: lamp count, w: material count
    vec4 sun_direction, sun_colour, ambient, ground, tuning; // sun_colour.w: angular radius
    mat4 previous;
    vec4 fog;
    uint portal_count, pyramid_word;
    ivec2 prior_grid;
    vec4 fill_direction, fill_colour; // fill_colour.w: specular multiscattering
    vec4 environment; // intensity, last specular level (zero for hemisphere), XZ rotation
    KinGiProbes probes;
    Lamp lamps[32];
    KinRayPortal portals[8];
    LocalProbes local;
} params;
#define KIN_PROBE_FRAME params.local
#include "kin_reflection_probes.inc.glsl"
#undef KIN_PROBE_FRAME
#include "kin_depth.inc.glsl"
#define p params
float receiver_depth;

int next_portal(vec3 origin, vec3 way, inout float limit) {
    int nearest = -1;
    for (uint i = 0u; i < p.portal_count; ++i) {
        float t;
        if (kin_portal_crossing(p.portals[i], origin, way, limit, t)) {
            nearest = int(i);
            limit = t;
        }
    }
    return nearest;
}

#include "ray_hit.inc.glsl"

float fog_opacity(float distance) {
    float tau = p.fog.w * max(distance - p.ambient.w, 0.0);
    return min(1.0 - exp(-tau), p.ground.w);
}

// Reuse the same closest-hit evaluator, portal budget and pixel cone across both bounces.
// Keep the first distance for the receiver's mirror filter and hybrid screen blend.
vec4 trace_reflections(vec3 origin, vec3 way) {
    vec4 first = vec4(0);
    int crossings = 0;
    vec3 weight, fallback;
    for (int bounce = 0; bounce < 2; ++bounce) {
        SpecularBounce next;
        vec4 hit = trace_reflection_hit(origin, way, first.w, crossings, bounce == 0 && p.batch.x != 0u, next);
        bool valid = hit.w > first.w && hit.w <= p.tuning.x;
        if (bounce == 0) {
            if (!valid)
                return vec4(0);
            first = hit;
            if (!any(greaterThan(next.weight, vec3(0))))
                break;
            origin = next.origin;
            way = next.way;
            weight = next.weight;
            fallback = next.fallback;
        } else {
            // The first leg fogs the entire result below. Apply only the additional opacity
            // on this leg, including when fog starts or reaches its cap partway along the path.
            if (valid && p.fog.w > 0.0) {
                float a = fog_opacity(first.w);
                float extra = (fog_opacity(hit.w) - a) / max(1.0 - a, 1e-6);
                hit.rgb = mix(hit.rgb, p.fog.rgb, extra);
            }
            first.rgb += valid ? weight * hit.rgb : fallback;
        }
    }
    first.rgb = clamp(first.rgb, vec3(0), vec3(65504));
    if (p.fog.w > 0.0)
        first.rgb = mix(first.rgb, p.fog.rgb, fog_opacity(first.w));
    return first;
}

// Heitz visible GGX normals. Stretch the view, sample the projected visible
// hemisphere, then undo the stretch. The material pass already applies the
// integrated specular BRDF, so the estimate below averages incident radiance.
vec3 glossy_direction(vec3 n, vec3 view, float roughness, ivec2 pixel) {
    vec3 t = normalize(cross(abs(n.z) < .999 ? vec3(0,0,1) : vec3(0,1,0), n));
    mat3 basis = mat3(t, cross(n, t), n);
    float alpha = roughness * roughness;
    vec3 stretch = vec3(alpha, alpha, 1);
    vec3 v = normalize(stretch * (transpose(basis) * view));
    vec3 x = v.z < .99999 ? normalize(vec3(-v.y, v.x, 0)) : vec3(1,0,0);
    vec3 y = cross(v, x);

    // Independent per-pixel rotations of a two-dimensional R2 sequence.
    vec2 uv = fract(vec2(noise(vec2(pixel)), noise(vec2(pixel.yx) + 71.0)) +
                    p.sizes.y * vec2(.754877666, .569840296));
    float angle = 6.28318530718 * uv.y;
    vec2 d = sqrt(uv.x) * vec2(cos(angle), sin(angle));
    d.y = mix(sqrt(max(0.0, 1.0 - d.x * d.x)), d.y, .5 + .5 * v.z);
    vec3 h = x * d.x + y * d.y + v * sqrt(max(0.0, 1.0 - dot(d, d)));
    return reflect(-view, basis * normalize(stretch * vec3(h.xy, max(h.z, 1e-6))));
}

// Share only within a surface. The anchor always traces, even at a
// roughness boundary. A partial quad at the edge may have no anchor.
bool needs_ray(ivec2 pixel, ivec2 anchor, vec3 guide, float depth) {
    if (guide.b < .18 || all(equal(pixel, anchor))) return true;
    if (guide.b < .32 && all(notEqual(pixel, anchor))) return true;
    if (any(greaterThanEqual(anchor, ivec2(p.sizes.zw)))) return true;
    vec3 other = texelFetch(uGuide, anchor, 0).rgb;
    float z = texelFetch(uDepth, anchor, 0).r;
    if (z <= 0.0 || other.b >= p.tuning.w) return true;
    return abs(-view_position(anchor, z).z - depth) > .012 * depth ||
           distance(other.xy, guide.xy) > .015 || abs(other.b - guide.b) > .025;
}

// The preceding SSR pass wrote one record per invocation. Read only our own record and the
// disjoint, read-only picture after all records. The next pass can then reuse that picture's space.
// Depth-test each tap before interpolating so a disocclusion cannot drag foreground colour along.
vec4 screen_hit(uint i, vec3 position, vec3 way, out float distance) {
    distance = 0.0;
    float share = unpackHalf2x16(result[i + 1u]).x;
    if (share <= 0.0) return vec4(0);
    distance = uintBitsToFloat(result[i]);
    vec4 clip = p.previous * vec4(position + way * distance, 1.0);
    if (clip.w <= 1e-4) return vec4(0);
    vec2 uv = clip.xy / clip.w * vec2(.5, -.5) + .5;
    vec2 edge = min(uv, 1.0 - uv);
    if (min(edge.x, edge.y) <= 0.0) return vec4(0);
    // A portal may render a different part of the same target each frame.
    // Its previous picture starts after the full trace allocation, at its own grid size.
    ivec2 grid = p.prior_grid;
    vec2 at = uv * vec2(grid) - .5;
    ivec2 base = ivec2(floor(at));
    vec2 f = fract(at);
    float tolerance = .05 + .03 * clip.w;
    vec4 sum = vec4(0);
    for (int k = 0; k < 4; ++k) {
        ivec2 offset = ivec2(k & 1, k >> 1);
        ivec2 q = clamp(base + offset, ivec2(0), grid - 1);
        uint word = p.pyramid_word + uint(q.y * grid.x + q.x) * 2u;
        vec4 tap = vec4(unpackHalf2x16(result[word]), unpackHalf2x16(result[word + 1u]));
        vec2 weights = mix(1.0 - f, f, vec2(offset));
        if (tap.w > 0.0)
            sum += vec4(tap.rgb, 1.0) * weights.x * weights.y *
                   (1.0 - smoothstep(tolerance, 2.0 * tolerance, abs(tap.w - clip.w)));
    }
    // The material applies intensity once to the final result.
    float confidence = min(share / max(p.local.probes.w, 1e-5), 1.0) * smoothstep(0.0, .5, sum.w) *
                       smoothstep(0.0, .13, min(edge.x, edge.y));
    return vec4(sum.rgb / max(sum.w, 1e-5), confidence);
}

void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 anchor = pixel;
    if (p.batch.y != 0u) {
        // A rotating corner per 2x2 quad, plus its diagonal for medium
        // roughness. Group those two sets in the first 32 lanes of the tile.
        int lane = int(gl_LocalInvocationIndex);
        ivec2 quad = ivec2(gl_WorkGroupID.xy) * 8 + ivec2(lane & 3, (lane >> 2) & 3) * 2;
        int phase = int(p.sizes.y);
        ivec2 rotation = ivec2(phase ^ (phase >> 1), phase >> 1) & 1;
        ivec2 corner = ivec2((lane >> 4) ^ (lane >> 5), lane >> 4) & 1;
        anchor = quad + rotation;
        pixel = quad + (corner ^ rotation);
    }
    ivec2 size = ivec2(p.sizes.zw);
    if (any(greaterThanEqual(pixel, size)))
        return;
    uint i = uint(pixel.y * size.x + pixel.x) * 3u;
    float depth = texelFetch(uDepth, pixel, 0).r;
    vec4 hit = vec4(0);
    receiver_depth = 0;
    if (depth > 0.0) {
        vec3 position = view_position(pixel, depth);
        receiver_depth = -position.z;
        vec3 n = decode_normal(texelFetch(uNormals, pixel, 0).rg);
        vec3 incoming = normalize(mat3(p.to_world) * position);
        if (dot(incoming, n) > 0.0)
            n = -n;
        vec3 origin = (p.to_world * vec4(position, 1)).xyz + n * p.tuning.y;
        bool glossy = p.sizes.y > 0.0;
        vec3 guide = glossy ? texelFetch(uGuide, pixel, 0).rgb : vec3(0);
        float roughness = guide.b;
        if (!glossy || (roughness < p.tuning.w && needs_ray(pixel, anchor, guide, receiver_depth))) {
            vec3 way = roughness <= .06 ? reflect(incoming, n) : glossy_direction(n, -incoming, roughness, pixel);
            float cosine = dot(way, n);
            if (cosine > 0.0) {
                float distance = 0.0;
                vec4 screen = vec4(0);
                // Screen distances follow the mirror direction, never a stochastic GGX sample.
                // Keep sharp screen detail and let the rough lobe use its own ray and history.
                if (p.pyramid_word != 0u && roughness < .18) {
                    screen = screen_hit(i, origin - n * p.tuning.y, reflect(incoming, n), distance);
                    screen.a *= 1.0 - smoothstep(.06, .18, roughness);
                }
                // SSR can keep foreground detail. A picture at or behind a portal belongs to the camera's ray.
                if (screen.a > 0.0 && p.portal_count > 0u) {
                    float limit = distance + p.tuning.z;
                    if (next_portal(origin, reflect(incoming, n), limit) >= 0)
                        screen = vec4(0);
                }
                if (screen.a < .999)
                    hit = trace_reflections(origin, way);
                if (screen.a > 0.0) {
                    if (hit.w > 0.0)
                        hit = mix(hit, vec4(screen.rgb, distance), screen.a);
                    else if (screen.a >= .5)
                        hit = vec4(screen.rgb, distance);
                }
                if (glossy) {
                    // Smith G1 for the outgoing direction after visible-normal sampling.
                    // A negative weight is a miss. It still contributes to the denominator.
                    float a = roughness * roughness;
                    float g = 2.0 * cosine / (cosine + sqrt(a*a + (1.0-a*a)*cosine*cosine));
                    hit.w = hit.w > 0.0 ? g : -g;
                }
            }
        }
    }
    // The fourth half is mirror distance or signed sample weight.
    result[i] = packHalf2x16(hit.rg);
    result[i + 1u] = packHalf2x16(hit.ba);
    result[i + 2u] = floatBitsToUint(receiver_depth);
}
