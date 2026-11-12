#version 460
#extension GL_EXT_ray_query : require
// Triangle-hit radiance/distance in the existing gi_probe_update buffer contract.
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;
layout(std430, set = 0, binding = 1) writeonly buffer Rays {
    vec4 rays[];
};
layout(std430, set = 0, binding = 2) readonly buffer List {
    uint list[];
};
layout(set = 0, binding = 3) uniform sampler3D uGiProbes;
layout(std430, set = 0, binding = 4) readonly buffer Vertices {
    float vertices[];
};
struct Material {
    uvec4 triangles;
    vec4 albedo_side;
    vec4 emission;
};
layout(std430, set = 0, binding = 5) readonly buffer Materials {
    Material materials[];
};
layout(set = 0, binding = 7) uniform sampler3D uGiIrradiance;
layout(set = 0, binding = 8) uniform sampler3D uGiMoments;
#define KIN_GI_PROBES
#include "kin_gi.inc.glsl"
layout(std430, set = 0, binding = 6) readonly buffer Params {
    KinGiProbes probes;
    uvec4 batch;
    mat4 rotation;
    vec4 sun_direction, sun_colour, ambient, ground, tuning;
}
p;
#ifdef KIN_PROBE_COUNTS
// Matches NativeGiQueries3D. Separate variant: the normal gather has no atomics/readback.
layout(std430, set = 0, binding = 9) buffer QueryCounts {
    uint scheduled_probes, scheduled_slots, sleeping_probes, inside_probes, active_probes, invalid_probes;
    uint primary_queries, misses, front_hits, back_hits, double_sided_back_hits, secondary_sun_queries;
    uint invalid_hits, reserved0, reserved1, reserved2;
}
q;
#define COUNT(field) atomicAdd(q.field, 1u)
#define PROBE_COUNT(field)                                                                                             \
    if (r == 0u) {                                                                                                     \
        COUNT(field);                                                                                                  \
    }
#else
#define COUNT(field)
#define PROBE_COUNT(field)
#endif

vec3 fibonacci(uint i, uint n) {
    float phi = 2.399963229728653 * float(i);
    float z = 1.0 - (2.0 * float(i) + 1.0) / float(n);
    float r = sqrt(max(0.0, 1.0 - z * z));
    return vec3(cos(phi) * r, sin(phi) * r, z);
}
vec3 vertex(uint first) {
    return vec3(vertices[first], vertices[first + 1], vertices[first + 2]);
}
float sun_visibility(vec3 at, vec3 n, vec3 toward) {
    COUNT(secondary_sun_queries);
    rayQueryEXT ray;
    rayQueryInitializeEXT(
        ray, scene, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsCullBackFacingTrianglesEXT,
        255, at + n * p.tuning.y, p.tuning.z, toward, p.tuning.x);
    while (rayQueryProceedEXT(ray)) {
    }
    return rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT ? 1.0 : 0.0;
}
void main() {
    uint id = gl_GlobalInvocationID.x;
    if (id >= p.batch.y * p.batch.z)
        return;
    uint b = id / p.batch.z, r = id % p.batch.z;
#ifdef KIN_PROBE_COUNTS
    if (r == 0u) {
        COUNT(scheduled_probes);
        atomicAdd(q.scheduled_slots, p.batch.z);
    }
#endif
    uint entry = list[b];
    int k = int(entry >> 24u), index = int(entry & 0x7fffffu);
    ivec3 counts = ivec3(p.probes.counts.xyz);
    if (k >= int(p.probes.bias.w) || index >= counts.x * counts.y * counts.z) {
        PROBE_COUNT(invalid_probes);
        rays[id] = vec4(0);
        return;
    }
    ivec3 st = ivec3(index % counts.x, (index / counts.x) % counts.y, index / (counts.x * counts.y));
    vec4 data = texelFetch(uGiProbes, ivec3(st.xy, st.z + k * counts.z), 0);
    if (data.w == 0.0) {
        PROBE_COUNT(sleeping_probes);
        rays[id] = vec4(0);
        return;
    }
#ifdef KIN_PROBE_COUNTS
    if (data.w < 0.0) {
        PROBE_COUNT(inside_probes);
    } else {
        PROBE_COUNT(active_probes);
    }
#endif
    ivec3 first = ivec3(p.probes.level[k].xyz);
    ivec3 world = first + kin_gi_wrap(st - first, counts);
    vec3 origin = vec3(world) * p.probes.level[k].w + data.xyz;
    vec3 way = normalize(mat3(p.rotation) * fibonacci(r, p.batch.z));
    rayQueryEXT ray;
    // Closest hits include backs: the existing probe classifier needs negative back-face distances.
    COUNT(primary_queries);
    rayQueryInitializeEXT(ray, scene, gl_RayFlagsOpaqueEXT, 255, origin, p.tuning.z, way, p.tuning.x);
    while (rayQueryProceedEXT(ray)) {
    }
    if (rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        COUNT(misses);
        rays[id] = vec4(mix(p.ground.rgb, p.ambient.rgb, way.y * .5 + .5), 1e4);
        return;
    }
    float distance = rayQueryGetIntersectionTEXT(ray, true);
    uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(ray, true);
    uint primitive = rayQueryGetIntersectionPrimitiveIndexEXT(ray, true);
    if (instance >= p.batch.w) {
        COUNT(invalid_hits);
        rays[id] = vec4(0, 0, 0, 1e4);
        return;
    }
    Material m = materials[instance];
    if (primitive >= m.triangles.y) {
        COUNT(invalid_hits);
        rays[id] = vec4(0, 0, 0, 1e4);
        return;
    }
    uint at = m.triangles.x + primitive * 9;
    vec3 object_normal = cross(vertex(at + 3) - vertex(at), vertex(at + 6) - vertex(at));
    vec3 n = normalize(transpose(mat3(rayQueryGetIntersectionWorldToObjectEXT(ray, true))) * object_normal);
    if (dot(way, n) > 0) {
        COUNT(back_hits);
        if (m.albedo_side.w < .5) {
            rays[id] = vec4(0, 0, 0, -distance);
            return;
        }
        COUNT(double_sided_back_hits);
        n = -n;
#ifdef KIN_PROBE_COUNTS
    } else {
        COUNT(front_hits);
#endif
    }
    vec3 hit = origin + way * distance;
    vec3 toward = normalize(p.sun_direction.xyz);
    float cosine = max(dot(n, toward), 0);
    vec3 direct = vec3(0);
    if (cosine > 0 && any(greaterThan(p.sun_colour.rgb, vec3(0))))
        direct = p.sun_colour.rgb * cosine * mix(1.0, sun_visibility(hit, n, toward), p.sun_direction.w);
    vec3 bounce = vec3(0);
    if (p.probes.counts.w > .5 && p.tuning.w > 0)
        kin_gi_irradiance(p.probes, hit, n, -way, bounce);
    rays[id] = vec4(clamp(m.emission.rgb + m.albedo_side.rgb * (direct + bounce * p.tuning.w * p.probes.bias.z),
                          vec3(0), vec3(65504)),
                    distance);
}
