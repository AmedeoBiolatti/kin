#version 450 core
// Each copy's light from the baked probes, once a copy (Scene3D::baked_probes_per_copy): for a copy whose bounding sphere
// is no larger than `P.lo.w`, the eight probes round its middle, each weighed trilinearly and by whether it can see the
// middle (Chebyshev's inequality, as kin_baked_probes weighs them for a pixel, without the pixel's facing and its shift
// along the normal, which a copy has not one of), their red, green and blue a + b.n averaged, and how far the middle is
// inside the grid. Four vec4 a copy, by its row: the three, then (cover, 0, 0, 0); a larger copy gets a cover of -1 and
// its pixels take the probes themselves.
layout(local_size_x = 64) in;

// uBakedProbes: six grids along z: red's, green's and blue's a + b.n, then each probe's visibility, its x, y and z ways'
// mean and mean square distance to what its rays met (+ in xy, - in zw).
layout(set = 0, binding = 0) uniform sampler3D uBakedProbes;
layout(std430, set = 0, binding = 1) readonly buffer Spheres {
    vec4 spheres[]; // each copy's bounding sphere in the world: centre, radius
};
layout(std430, set = 1, binding = 0) writeonly buffer Copies {
    vec4 copies[];
};
layout(std140, set = 2, binding = 0) uniform Params {
    vec4 lo;     // xyz the grid's corner, w the largest radius made once a copy
    vec4 size;   // xyz the grid's size
    uvec4 count; // xyz probes along each axis, w the rows
    uvec4 at;    // x the first row's sphere in Spheres
} P;

void main() {
    const uint row = gl_GlobalInvocationID.x;
    if (row >= P.count.w) {
        return;
    }
    const vec4 sphere = spheres[P.at.x + row];
    if (!(sphere.w <= P.lo.w)) { // (larger, or no bound: NaN, infinite)
        copies[4u * row + 3u] = vec4(-1.0);
        return;
    }
    const vec3 lo = P.lo.xyz, size = P.size.xyz;
    const ivec3 count = ivec3(P.count.xyz);
    const vec3 spacing = size / max(vec3(count - 1), vec3(1.0));
    const vec3 q = sphere.xyz;
    const vec3 margin = min(q - lo, lo + size - q) / (0.5 * spacing);
    const float cover = clamp(1.0 + min(margin.x, min(margin.y, margin.z)), 0.0, 1.0);
    const vec3 g = clamp((q - lo) / max(size, vec3(1e-6)), 0.0, 1.0) * vec3(count - 1);
    const ivec3 base = clamp(ivec3(floor(g)), ivec3(0), max(count - 2, ivec3(0)));
    const vec3 f = clamp(g - vec3(base), 0.0, 1.0);
    vec4 r = vec4(0.0), gr = vec4(0.0), b = vec4(0.0);
    float total = 0.0;
    for (int i = 0; i < 8; ++i) {
        const ivec3 o = ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        const ivec3 c = min(base + o, count - 1);
        const vec3 t = mix(1.0 - f, f, vec3(o));
        const vec3 to = q - (lo + vec3(c) * spacing);
        const float dist = length(to);
        const vec3 d = dist > 1e-4 ? to / dist : vec3(0.0, 1.0, 0.0);
        const vec4 vx = texelFetch(uBakedProbes, ivec3(c.xy, c.z + 3 * count.z), 0);
        const vec4 vy = texelFetch(uBakedProbes, ivec3(c.xy, c.z + 4 * count.z), 0);
        const vec4 vz = texelFetch(uBakedProbes, ivec3(c.xy, c.z + 5 * count.z), 0);
        const vec2 mx = to.x >= 0.0 ? vx.xy : vx.zw, my = to.y >= 0.0 ? vy.xy : vy.zw, mz = to.z >= 0.0 ? vz.xy : vz.zw;
        const vec3 mean = vec3(mx.x, my.x, mz.x), mean2 = vec3(mx.y, my.y, mz.y);
        const vec3 variance = abs(mean2 - mean * mean) + 1e-4;
        const vec3 beyond = max(abs(to) - mean, vec3(0.0));
        const vec3 chebyshev = variance / (variance + beyond * beyond);
        const vec3 e = pow(chebyshev, d * d);
        const float seen = e.x * e.y * e.z;
        const float w = t.x * t.y * t.z * max(seen * seen * seen, 1e-4);
        r += w * texelFetch(uBakedProbes, c, 0);
        gr += w * texelFetch(uBakedProbes, ivec3(c.xy, c.z + count.z), 0);
        b += w * texelFetch(uBakedProbes, ivec3(c.xy, c.z + 2 * count.z), 0);
        total += w;
    }
    const float scale = 1.0 / max(total, 1e-8);
    copies[4u * row + 0u] = r * scale;
    copies[4u * row + 1u] = gr * scale;
    copies[4u * row + 2u] = b * scale;
    copies[4u * row + 3u] = vec4(cover, 0.0, 0.0, 0.0);
}
