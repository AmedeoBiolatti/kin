#version 460
#extension GL_EXT_ray_query : require
#ifdef KIN_PROBE_MAPS
#extension GL_EXT_nonuniform_qualifier : require
#endif
#define KIN_REFLECTIONS
#define COUNT(field)
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;
layout(std430, set = 0, binding = 1) writeonly buffer Reflection {
    uint result[];
};
layout(set = 0, binding = 3) uniform sampler2D uDepth;
layout(set = 0, binding = 7) uniform sampler2D uNormals;
layout(set = 0, binding = 8) uniform sampler2D uGuide;
layout(std430, set = 0, binding = 6) readonly buffer Params {
    mat4 to_world;
    vec4 unproject_xy, unproject_zw, sizes; // pixel half-angle, sample number (0 for mirror), width, height
    uvec4 batch; // y: valid glossy history, w: material count
    vec4 sun_direction, sun_colour, ambient, ground, tuning;
} params;
#include "kin_depth.inc.glsl"
#define p params
float receiver_depth;
#include "ray_hit.inc.glsl"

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
                Indirect unused;
                hit = trace_ray(origin, way, false, unused);
                if (!(hit.w > 0.0 && hit.w <= p.tuning.x))
                    hit = vec4(0);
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
