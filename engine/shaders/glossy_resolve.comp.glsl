#version 450 core
// One visible-GGX sample per pixel. Filter hit colour and its coverage
// together so a neighbouring miss fades to that receiver's own environment.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D uGuide;
layout(set = 0, binding = 1) uniform sampler2D uMotion;
layout(std430, set = 0, binding = 2) readonly buffer Trace { uint rays[]; };
layout(std430, set = 0, binding = 3) readonly buffer Prior { uvec4 history[]; };
layout(std430, set = 1, binding = 0) writeonly buffer Output { uvec4 result[]; };
layout(set = 2, binding = 0) uniform Params {
    vec4 size; // width, height, history valid, roughness limit
    vec4 jitter; // previous minus current, in pixels
} p;

uint index_at(ivec2 q) { return uint(q.y * int(p.size.x) + q.x); }
vec4 pair(uvec2 words) { return vec4(unpackHalf2x16(words.x), unpackHalf2x16(words.y)); }
vec4 sample_at(uint i) { return pair(uvec2(rays[3u*i], rays[3u*i+1u])); }
float depth_at(uint i) { return uintBitsToFloat(rays[3u*i+2u]); }

void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = ivec2(p.size.xy);
    if (any(greaterThanEqual(pixel, size))) return;
    uint i = index_at(pixel);
    vec3 guide = texelFetch(uGuide, pixel, 0).rgb;
    float depth = depth_at(i);
    float r = guide.b;
    if (depth <= 0.0 || r >= p.size.w) {
        result[i] = uvec4(0);
        return;
    }
    vec4 sum = vec4(0);
    float weight = 0.0;
    float radius = smoothstep(.06, .30, r);
    // A mirror is a single unfiltered hit. Rough receivers use a wider
    // kernel and reject taps on a different surface.
    int extent = r <= .06 ? 0 : (r < .18 ? 1 : 2);
    for (int y = -extent; y <= extent; ++y) {
        for (int x = -extent; x <= extent; ++x) {
            ivec2 q = pixel + ivec2(x, y);
            if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, size))) continue;
            uint j = index_at(q);
            vec3 diff = texelFetch(uGuide, q, 0).rgb - guide;
            float dz = abs(depth_at(j) - depth) / depth;
            float edge = 1.0 - smoothstep(.008, .04, dz);
            edge *= 1.0 - smoothstep(.012, .055, length(diff.xy));
            edge *= 1.0 - smoothstep(.025, .09, abs(diff.z));
            vec4 s = sample_at(j);
            float w = edge * exp2(-float(x*x+y*y) / (.15 + 3.8 * radius)) * abs(s.w);
            weight += w;
            if (s.w > 0.0) sum += vec4(s.rgb, 1) * w;
        }
    }
    vec4 current = sum / max(weight, 1e-6);
    float count = 1.0;
    if (r > .06 && p.size.z > 0.0) {
        vec4 mv = texelFetch(uMotion, pixel, 0);
        vec2 shift = mv.ba * p.size.xy;
        // A still pixel keeps its own history. Rounding the jitter's steps to whole pixels does not cancel over its
        // period: a wide jitter would drag the history across the surface, a few pixels every eight frames.
        bool still = dot(shift, shift) < 1e-4;
        ivec2 q = still ? pixel : ivec2(floor(vec2(pixel) + .5 - shift + p.jitter.xy));
        // TAA marks independent movement in normal.y and unmatched copies with a large velocity.
        if (mv.g < 2.0 && all(greaterThanEqual(q, ivec2(0))) && all(lessThan(q, size))) {
            uvec4 old = history[index_at(q)];
            vec4 meta = unpackUnorm4x8(old.w);
            if (abs(uintBitsToFloat(old.z) - depth) < .035 * depth &&
                distance(meta.xy, guide.xy) < .025 && abs(meta.b - r) < .015 && meta.a > 0.0) {
                vec4 past = pair(old.xy);
                // Limit trails after a view or light change. Bright incoming
                // radiance can be sparse, so avoid clipping to a single sample.
                float limit = still ? 64.0 : mix(20.0, 4.0, smoothstep(.25, 6.0, length(shift)));
                if (abs(current.a - past.a) > .6 || weight < 1e-5) limit = 2.0;
                count = min(limit, round(meta.a * 64.0) + 1.0);
                current = mix(past, current, 1.0 / count);
            }
        }
    }
    result[i] = uvec4(packHalf2x16(current.rg), packHalf2x16(current.ba),
                      floatBitsToUint(depth), packUnorm4x8(vec4(guide, count / 64.0)));
}
