#version 450 core
// Reconstruct visibility holes from nearby, connected parts of the receiver plane. Window/readiness coverage is
// retained: borrowing light cannot extend a GI window or make untraced probes ready. Raw resolve history stays raw.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D uDepth;
layout(set = 0, binding = 1) uniform sampler2D uNormals;
layout(set = 0, binding = 2) uniform sampler2D uLight;
layout(set = 0, binding = 3) uniform sampler2D uSlope;
layout(set = 0, binding = 4) uniform sampler2D uCoverage; // visible share, domain/readiness share
layout(set = 1, binding = 0, rgba16f) uniform writeonly image2D uSurfaceLight;
layout(set = 1, binding = 1, rgba16f) uniform writeonly image2D uSurfaceSlope;
layout(set = 1, binding = 2, r16f) uniform writeonly image2D uSurfaceCoverage;
layout(std140, set = 2, binding = 0) uniform Params {
    mat4 to_world;
    vec4 unproject_xy;
    vec4 unproject_zw;
    vec4 sizes;
    vec4 repair; // x: repair radius, y: plane tolerance, z: optional smoothing radius (world units)
} params;
#include "kin_depth.inc.glsl"

bool receiver(ivec2 q, out vec3 p, out vec3 n) {
    if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(params.sizes.xy)))) return false;
    const ivec2 last = ivec2(params.sizes.zw) - 1;
    ivec2 at = min(q * 2, last);
    float depth = texelFetch(uDepth, at, 0).r;
    for (int i = 1; i < 4; ++i) {
        const ivec2 candidate = min(q * 2 + ivec2(i & 1, i >> 1), last);
        const float d = texelFetch(uDepth, candidate, 0).r;
        if (d > depth) { depth = d; at = candidate; }
    }
    if (depth <= 0.0) return false;
    p = (params.to_world * vec4(view_position(at, depth), 1.0)).xyz;
    n = decode_normal(texelFetch(uNormals, at, 0).rg);
    return true;
}

bool same_surface(ivec2 q, vec3 p, vec3 n, float radius) {
    vec3 there, normal;
    if (!receiver(q, there, normal)) return false;
    const vec3 offset = there - p;
    return dot(n, normal) > 0.98 && abs(dot(offset, n)) <= params.repair.y &&
           dot(offset, offset) <= radius * radius;
}

bool same_surface(ivec2 q, vec3 p, vec3 n) {
    return same_surface(q, p, n, params.repair.x);
}

const ivec2 directions[8] = ivec2[8](ivec2(1, 0), ivec2(1, 1), ivec2(0, 1), ivec2(-1, 1),
                                     ivec2(-1, 0), ivec2(-1, -1), ivec2(0, -1), ivec2(1, -1));

// The half-resolution irradiance is still a sparse probe estimate. Sample on eight spokes, stopping at
// discontinuities. The inner sample also checks the path to the outer one. A well-supported dark surface
// must stay dark even when it is on the same plane as a bright one.
void filter_light(ivec2 xy, vec3 p, vec3 n, float pixels, inout vec3 light, inout vec4 slope) {
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    const float centre = dot(light, luma);
    if (pixels < 3.0 || centre <= 1e-6) return;
    vec3 sum = light;
    vec4 gradient = slope * centre;
    float total = 1.0;
    for (int i = 0; i < 8; ++i) {
        const vec2 direction = normalize(vec2(directions[i]));
        for (int j = 1; j <= 2; ++j) {
            // Leave room for rounding before the world-space cutoff, and check intervening geometry.
            const ivec2 step_xy = ivec2(round(direction * (pixels * (0.45 * float(j)))));
            const ivec2 q = xy + step_xy;
            if (!same_surface(q, p, n, params.repair.z)) break;
            if (pixels > 8.0 && !same_surface(xy + step_xy * (2 * j - 1) / (2 * j), p, n, params.repair.z)) break;
            const vec2 shares = texelFetch(uCoverage, q, 0).rg;
            if (shares.r < 0.98 * shares.g || shares.g <= 0.001) break;
            const vec4 sample_light = texelFetch(uLight, q, 0);
            if (sample_light.a <= 0.0) break;
            const float value = dot(sample_light.rgb, luma);
            // Raw irradiance is unpremultiplied. Give partially traced donors their available share only.
            const float weight = shares.g * smoothstep(0.2, 0.6, min(centre, value) / max(centre, value));
            if (weight <= 0.0) break;
            sum += weight * sample_light.rgb;
            // Each directional fit is relative to its own brightness. Combine the absolute gradients.
            gradient += weight * value * texelFetch(uSlope, q, 0);
            total += weight;
        }
    }
    light = sum / total;
    slope = gradient / dot(sum, luma);
}

void main() {
    const ivec2 xy = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(xy, ivec2(params.sizes.xy)))) return;
    vec4 light = texelFetch(uLight, xy, 0), slope = texelFetch(uSlope, xy, 0);
    const vec2 shares = texelFetch(uCoverage, xy, 0).rg;
    // Low visibility is evidence of occlusion, not missing sky coverage. Even when no safe donor exists, keep the
    // conservative probe estimate rather than admitting unoccluded environment light. Only domain/readiness fades.
    const float coverage = shares.g;
    const float confidence = shares.g > 0.001 ? clamp(shares.r / shares.g, 0.0, 1.0) : 1.0;
    vec3 p, n;
    if (params.repair.z > 0.0 && light.a > 0.0 && coverage > 0.001 && confidence >= 0.98 && receiver(xy, p, n)) {
        // Project a world radius to half-size texels. Linear depth scales the footprint only in perspective.
        const float scale = params.unproject_zw.z == 0.0 ? 1.0 : light.a;
        const float pixels = params.repair.z * params.sizes.z / (4.0 * abs(params.unproject_xy.x) * scale);
        filter_light(xy, p, n, min(pixels, 64.0), light.rgb, slope);
    } else if (light.a > 0.0 && confidence < 0.98 && receiver(xy, p, n)) {
        // Stop at the nearest ring with reliable lighting. The world-space bound keeps this local at every FOV and
        // resolution; intermediate receivers reject a shortcut across a silhouette or a gap between objects.
        for (int radius = 1; radius <= 64; radius *= 2) {
            vec3 sum = vec3(0.0);
            vec4 sum_slope = vec4(0.0);
            float total = 0.0;
            for (int i = 0; i < 8; ++i) {
                const ivec2 offset = directions[i] * radius, q = xy + offset;
                if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(params.sizes.xy)))) continue;
                const vec2 its = texelFetch(uCoverage, q, 0).rg;
                if (its.g <= 0.001 || its.r < 0.98 * its.g || !same_surface(q, p, n)) continue;
                if (radius > 1 && !same_surface(xy + offset / 2, p, n)) continue;
                if (radius > 3 && (!same_surface(xy + offset / 4, p, n) ||
                                  !same_surface(xy + offset * 3 / 4, p, n))) continue;
                const vec4 value = texelFetch(uLight, q, 0);
                if (value.a <= 0.0) continue;
                const float weight = ((i & 1) == 0 ? 1.0 : 0.5);
                sum += weight * value.rgb;
                sum_slope += weight * texelFetch(uSlope, q, 0);
                total += weight;
            }
            if (total > 0.0) {
                const float amount = 1.0 - smoothstep(0.85, 0.98, confidence);
                light.rgb = mix(light.rgb, sum / total, amount);
                slope = mix(slope, sum_slope / total, amount);
                break;
            }
        }
    }
    imageStore(uSurfaceLight, xy, light);
    imageStore(uSurfaceSlope, xy, slope);
    imageStore(uSurfaceCoverage, xy, vec4(coverage));
}
