#version 460
#define KIN_NEAR_LIGHT
#include "reflection_scene.inc.glsl"
// Probes stand about a spacing apart, so they light a window's recess or a kerb's foot as they do the open wall beside
// it. One short ray for each 2 x 2 pixels finds what is nearer: the probes' light from the blocked way goes, the light
// of what blocks it comes. near_light_resolve.comp averages the result, a factor on the probes' light.
void main() {
    const ivec2 block = ivec2(gl_GlobalInvocationID.xy), size = ivec2(p.sizes.zw);
    if (any(greaterThanEqual(block * 2, size)))
        return;
    // The nearest surface of the four, as gi_resolve.comp picks its receiver.
    ivec2 pixel = block * 2;
    float depth = texelFetch(uDepth, pixel, 0).r;
    int corner = 0;
    for (int i = 1; i < 4; ++i) {
        const ivec2 q = min(block * 2 + ivec2(i & 1, i >> 1), size - 1);
        const float d = texelFetch(uDepth, q, 0).r;
        if (d > depth) {
            depth = d;
            pixel = q;
            corner = i;
        }
    }
    vec3 ratio = vec3(1);
    receiver_depth = 0.0;
    vec2 normal = vec2(0);
    if (depth > 0.0) {
        const vec3 position = view_position(pixel, depth);
        receiver_depth = -position.z;
        vec3 n = decode_normal(texelFetch(uNormals, pixel, 0).rg);
        normal = n.xy / (abs(n.x) + abs(n.y) + abs(n.z));
        if (n.z < 0.0)
            normal = (1.0 - abs(normal.yx)) * vec2(normal.x >= 0.0 ? 1.0 : -1.0, normal.y >= 0.0 ? 1.0 : -1.0);
        const vec3 incoming = normalize(mat3(p.to_world) * position);
        if (dot(incoming, n) > 0.0)
            n = -n;
        const vec3 at = (p.to_world * vec4(position, 1)).xyz;
        const vec3 t = normalize(cross(abs(n.z) < .999 ? vec3(0, 0, 1) : vec3(0, 1, 0), n)), b = cross(n, t);
        // The probes' light by direction, fitted as in gi_resolve.comp, but a colour at a time: a wall in front of a
        // blue sky takes away blue.
        const float c = 0.5, s = 0.8660254;
        const vec3 ways[4] = vec3[4](n, c * n + s * t, c * n + s * (-0.5 * t + s * b), c * n + s * (-0.5 * t - s * b));
        vec3 e[4];
        float coverage;
        if (p.probes.counts.w > .5 && kin_gi_light(p.probes, at, n, -incoming, ways, 4, e, coverage)) {
            for (int i = 0; i < 4; ++i)
                e[i] *= p.probes.bias.z;
            vec3 along = (e[0] - (e[1] + e[2] + e[3]) / 3.0) / (1.0 - c);
            vec3 across_t = (e[1] - 0.5 * (e[2] + e[3])) * (2.0 / (3.0 * s)), across_b = (e[2] - e[3]) * (2.0 / 3.0);
            // Flatten a fit that would go negative somewhere above the surface. Its cosine-weighted mean is then exact.
            const vec3 side = sqrt(across_t * across_t + across_b * across_b);
            const vec3 low = mix(sqrt(along * along + side * side) + along, along + side, greaterThan(along, vec3(0)));
            const vec3 keep = min(vec3(1), e[0] / max(low, vec3(1e-9)));
            along *= keep;
            across_t *= keep;
            across_b *= keep;
            const vec3 mean = max(e[0] - along / 3.0, vec3(1e-9));
            const vec2 uv = fract(vec2(noise(vec2(block)), noise(vec2(block.yx) + 71.0)) +
                                  p.sizes.y * vec2(.754877666, .569840296));
            const float r = sqrt(uv.x), angle = 6.28318530718 * uv.y, z = sqrt(max(1.0 - uv.x, 0.0));
            const vec2 d = r * vec2(cos(angle), sin(angle));
            const vec3 light = max(e[0] + across_t * d.x + across_b * d.y + along * (z - 1.0), vec3(0));
            int crossings = 0;
            SpecularBounce next;
            const vec4 hit = trace_reflection_hit(at + n * p.tuning.y, t * d.x + b * d.y + n * z, 0.0, crossings, false, next);
            // Take away what the hit blocks instead of adding up what gets past: one ray is then right on average, and
            // exactly one with nothing near. A single ray may go below zero, so the clamp waits for the average.
            if (hit.w != 0.0)
                ratio -= light / mean;
            if (hit.w > 0.0)
                ratio += clamp(hit.rgb, vec3(0), vec3(65504)) / max(e[0], vec3(1e-9));
            ratio = clamp(ratio, vec3(-8), vec3(8));
        }
    }
    const uint i = uint(block.y * ((size.x + 1) / 2) + block.x) * 4u;
    result[i] = packHalf2x16(ratio.rg);
    result[i + 1u] = packHalf2x16(vec2(ratio.b, corner));
    result[i + 2u] = floatBitsToUint(receiver_depth);
    result[i + 3u] = packSnorm2x16(normal);
}
