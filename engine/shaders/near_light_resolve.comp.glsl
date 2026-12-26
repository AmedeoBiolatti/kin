#version 450 core
// near_light.comp's rays, one a receiver, averaged over the receiver's own surface and over time, then applied to the
// probes' resolved light, at half the view's size.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D uLight;   // gi_surface.comp's: rgb, a: the depth along the view
layout(set = 0, binding = 1) uniform sampler2D uNormals; // the pre-pass's, with its velocity in ba
// A receiver's: the factor (three halves), which of its 2 x 2 pixels it is, its depth along the view and its normal.
layout(std430, set = 0, binding = 2) readonly buffer Trace { uvec4 rays[]; };
layout(std430, set = 0, binding = 3) readonly buffer Prior { uvec4 history[]; }; // the same, with a sample count for the pixel
layout(set = 1, binding = 0, rgba16f) uniform writeonly image2D uNearLight;
layout(std430, set = 1, binding = 1) writeonly buffer Output { uvec4 result[]; };
layout(std140, set = 2, binding = 0) uniform Params {
    mat4 to_world;
    vec4 unproject_xy, unproject_zw;
    vec4 sizes;  // xy: the result's size, zw: the view's
    vec4 jitter; // xy: the last frame's less this one's, in pixels; z: 1 with a history
} params;
#include "kin_depth.inc.glsl"

const int reach = 5; // texels each way, every other one

uint index_at(ivec2 q) { return uint(q.y * int(params.sizes.x) + q.x); }
vec4 factor(uvec4 v) { return vec4(unpackHalf2x16(v.x), unpackHalf2x16(v.y)); }

// The way a pixel looks, one unit deep (the view is in perspective).
vec3 look(ivec2 texel, float corner) {
    const int i = int(corner);
    const vec3 at = view_position(min(texel * 2 + ivec2(i & 1, i >> 1), ivec2(params.sizes.zw) - 1), 0.5);
    return at / -at.z;
}

void main() {
    const ivec2 xy = ivec2(gl_GlobalInvocationID.xy), size = ivec2(params.sizes.xy);
    if (any(greaterThanEqual(xy, size)))
        return;
    const vec4 light = texelFetch(uLight, xy, 0);
    const uvec4 own = rays[index_at(xy)];
    const float depth = uintBitsToFloat(own.z);
    if (depth <= 0.0 || light.a <= 0.0) { // nothing drawn, or no probes' light on it
        imageStore(uNearLight, xy, light);
        result[index_at(xy)] = uvec4(0);
        return;
    }
    const vec4 centre = factor(own);
    const vec2 facing = unpackSnorm2x16(own.w);
    const vec3 normal = transpose(mat3(params.to_world)) * decode_normal(facing);
    const float plane = dot(normal, look(xy, centre.a)) * depth;
    vec3 sum = vec3(0.0), squares = vec3(0.0);
    float total = 0.0, total2 = 0.0;
    for (int y = -reach; y <= reach; ++y) {
        for (int x = -reach; x <= reach; ++x) {
            const ivec2 q = xy + ivec2(x, y);
            if (((x + y) & 1) != 0 || any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, size)))
                continue;
            const uvec4 tap = rays[index_at(q)];
            const vec4 value = factor(tap);
            const float there = uintBitsToFloat(tap.z);
            // How far off this receiver's plane it is, over the depth.
            const float off = there * dot(normal, look(q, value.a)) - plane;
            const float edge = max(abs(dot(normal, look(q, value.a))), 0.02) * depth;
            const float weight = there <= 0.0 ? 0.0
                                              : exp(-float(x * x + y * y) / float(reach * reach + 1)) *
                                                    (1.0 - smoothstep(0.002, 0.006, abs(off) / edge)) *
                                                    (1.0 - smoothstep(0.02, 0.08, distance(unpackSnorm2x16(tap.w), facing)));
            sum += weight * value.rgb;
            squares += weight * value.rgb * value.rgb;
            total += weight;
            total2 += weight * weight;
        }
    }
    vec3 now = sum / total; // (its own ray always counts)
    float count = 1.0;
    if (params.jitter.z > 0.5) {
        const int corner = int(centre.a);
        const ivec2 pixel = min(xy * 2 + ivec2(corner & 1, corner >> 1), ivec2(params.sizes.zw) - 1);
        const vec4 motion = texelFetch(uNormals, pixel, 0);
        const vec2 shift = motion.ba * params.sizes.zw;
        // A still receiver keeps its own texel, as in glossy_resolve.comp: rounding the jitter's steps would drift.
        const bool still = dot(shift, shift) < 1e-4;
        const ivec2 from = still ? xy : ivec2(floor((vec2(pixel) + 0.5 - shift + params.jitter.xy) * 0.5));
        const ivec2 beside[5] = ivec2[5](ivec2(0), ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
        // (Independent motion without a match is marked in the normal, as temporal anti-aliasing reads it.)
        for (int i = 0; i < 5 && motion.g < 2.0; ++i) {
            const ivec2 q = from + beside[i];
            if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, size)))
                continue;
            const uvec4 old = history[index_at(q)];
            if (abs(uintBitsToFloat(old.z) - depth) > 0.035 * depth || distance(unpackSnorm2x16(old.w), facing) > 0.08)
                continue;
            const vec4 past = factor(old);
            // Something moving near by changes the rays at once: keep no more of the past than their noise explains.
            const vec3 noise = sqrt(max(squares / total - now * now, vec3(0.0)) * total2) / total;
            const float limit = still ? 96.0 : mix(32.0, 12.0, smoothstep(0.25, 6.0, length(shift)));
            count = min(limit, past.a + 1.0);
            now = mix(clamp(past.rgb, now - 0.1 - 5.0 * noise, now + 0.1 + 5.0 * noise), now, 1.0 / count);
            break;
        }
    }
    result[index_at(xy)] = uvec4(packHalf2x16(now.rg), packHalf2x16(vec2(now.b, count)), own.zw);
    imageStore(uNearLight, xy, vec4(min(light.rgb * max(now, vec3(0.0)), vec3(65000.0)), light.a));
}
