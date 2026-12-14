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
layout(std430, set = 0, binding = 6) readonly buffer Params {
    mat4 to_world;
    vec4 unproject_xy, unproject_zw, sizes; // pixel half-angle, reserved, width, height
    uvec4 batch;
    vec4 sun_direction, sun_colour, ambient, ground, tuning;
} params;
#include "kin_depth.inc.glsl"
#define p params
float receiver_depth;
#include "ray_hit.inc.glsl"

void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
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
        Indirect unused;
        hit = trace_ray(origin, reflect(incoming, n), false, unused);
        if (!(hit.w > 0.0 && hit.w <= p.tuning.x))
            hit = vec4(0);
    }
    // Same three words as the screen trace. Distance zero leaves the environment in charge.
    result[i] = packHalf2x16(hit.rg);
    result[i + 1u] = packHalf2x16(hit.ba);
    result[i + 2u] = floatBitsToUint(receiver_depth);
}
