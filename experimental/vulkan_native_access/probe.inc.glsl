#extension GL_EXT_ray_query : require
#ifdef KIN_PROBE_MAPS
#extension GL_EXT_nonuniform_qualifier : require
#endif
// Triangle-hit radiance/distance in the existing gi_probe_update buffer contract.
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;
#ifdef KIN_GI_ADAPTIVE
layout(std430, set = 0, binding = 1) buffer Rays {
#else
layout(std430, set = 0, binding = 1) writeonly buffer Rays {
#endif
#ifdef KIN_GI_ADAPTIVE
    uvec4 rays[]; // ray answers, then one persistent scheduling uvec4 per stored probe
#else
    vec4 rays[];
#endif
};
layout(std430, set = 0, binding = 2) readonly buffer List {
    uint list[];
};
layout(set = 0, binding = 3) uniform sampler3D uGiProbes;
layout(set = 0, binding = 7) uniform sampler3D uGiIrradiance;
layout(set = 0, binding = 8) uniform sampler3D uGiMoments;
#define KIN_GI_PROBES
#define KIN_GI_SPLIT_FEEDBACK
#include "kin_gi.inc.glsl"
layout(std430, set = 0, binding = 6) readonly buffer Params {
    KinGiProbes probes;
    uvec4 batch;
    mat4 rotation;
    vec4 sun_direction, sun_colour, ambient, ground, tuning;
#ifdef KIN_GI_ADAPTIVE
    uvec4 adaptive; // x: state offset in vec4s, y: wake epoch, z: force updates
#endif
}
p;
#ifdef KIN_PROBE_COUNTS
// Matches NativeGiQueries3D. Separate variant: the normal gather has no atomics/readback.
layout(std430, set = 0, binding = 9) buffer QueryCounts {
    uint scheduled_probes, scheduled_slots, sleeping_probes, inside_probes, active_probes, invalid_probes;
    uint primary_queries, misses, front_hits, back_hits, double_sided_back_hits, secondary_sun_queries;
    uint invalid_hits, classification_queries, settled_probes, lighting_probes;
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
#include "ray_hit.inc.glsl"

void store_light(uint slot, vec3 value) {
#ifdef KIN_GI_ADAPTIVE
    rays[slot] = floatBitsToUint(vec4(value, 0));
#else
    rays[slot] = vec4(value, 0);
#endif
}
void store_indirect(uint id, Indirect indirect) {
    if (p.sun_colour.w > 0) store_light(uint(p.sun_colour.w) + id, indirect.steady);
    if (p.ambient.w > 0) {
        store_light(uint(p.ambient.w) + id, indirect.a);
        store_light(uint(p.ambient.w) + p.batch.y * p.batch.z + id, indirect.b);
    }
}

#ifndef KIN_GI_ADAPTIVE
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
        store_indirect(id, dark);
        return;
    }
    ivec3 st = ivec3(index % counts.x, (index / counts.x) % counts.y, index / (counts.x * counts.y));
    vec4 data = texelFetch(uGiProbes, ivec3(st.xy, st.z + k * counts.z), 0);
    if (data.w == 0.0) {
        PROBE_COUNT(sleeping_probes);
        rays[id] = vec4(0);
        store_indirect(id, dark);
        return;
    }
#ifdef KIN_PROBE_COUNTS
    if (data.w < 0.0) {
        PROBE_COUNT(inside_probes);
    } else {
        PROBE_COUNT(active_probes);
    }
#endif
    PROBE_COUNT(lighting_probes);
    ivec3 first = ivec3(p.probes.level[k].xyz);
    ivec3 world = first + kin_gi_wrap(st - first, counts);
    vec3 origin = vec3(world) * p.probes.level[k].w + data.xyz;
    vec3 way = normalize(mat3(p.rotation) * fibonacci(r, p.batch.z));
    Indirect indirect;
    rays[id] = trace_ray(origin, way, false, indirect);
    store_indirect(id, indirect);
}
#else
// One workgroup classifies a probe before deciding whether to trace lighting rays.
shared uint mode, diagnostic_backs;
shared vec3 probe_origin;
void main() {
    uint b = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x;
    if (b >= p.batch.y) return;
    uint local = gl_LocalInvocationIndex;
    uint n = p.batch.z, stride = n + 16u, base = b * stride;
    uint entry = list[b], k = entry >> 24u, index = entry & 0x7fffffu;
    uvec3 counts = uvec3(p.probes.counts.xyz);
    uint per_level = counts.x * counts.y * counts.z;
    if (local == 0u) {
        mode = 0u;
        diagnostic_backs = 0u;
        COUNT(scheduled_probes);
#ifdef KIN_PROBE_COUNTS
        atomicAdd(q.scheduled_slots, n);
#endif
        if (k >= uint(p.probes.bias.w) || index >= per_level) {
            COUNT(invalid_probes);
        } else {
            ivec3 st = ivec3(index % counts.x, (index / counts.x) % counts.y, index / (counts.x * counts.y));
            vec4 data = texelFetch(uGiProbes, ivec3(st.xy, st.z + int(k * counts.z)), 0);
            if (data.w == 0.0) {
                COUNT(sleeping_probes);
            } else {
                if (data.w < 0.0) { COUNT(inside_probes); } else { COUNT(active_probes); }
                uint probe = k * per_level + index;
                uvec4 state = rays[p.adaptive.x + probe];
                if (state.x != p.adaptive.y || data.w < .5) {
                    state = uvec4(p.adaptive.y, 0, 0, 0);
                }
                state.w = (state.w + 1u) & 0x7fffffffu;
                bool skip = p.adaptive.z == 0u && data.w >= .5 && state.y >= 8u && state.z >= 64u &&
                            ((state.w + probe) & 7u) != 0u;
                if (skip) {
                    state.w |= 0x80000000u;
                    COUNT(settled_probes);
                } else {
                    ivec3 first = ivec3(p.probes.level[k].xyz);
                    ivec3 world = first + kin_gi_wrap(st - first, ivec3(counts));
                    probe_origin = vec3(world) * p.probes.level[k].w + data.xyz;
                    mode = 1u;
                }
                rays[p.adaptive.x + probe] = state;
            }
        }
    }
    barrier();
    if (mode == 0u) {
        for (uint r = local; r < stride; r += 64u) rays[base + r] = uvec4(0);
        return;
    }
    if (local < 16u) {
        Indirect unused;
        vec4 answer = trace_ray(probe_origin, fibonacci(local, 16u), true, unused);
        rays[base + local] = floatBitsToUint(answer);
        if (answer.w < 0.0) atomicAdd(diagnostic_backs, 1u);
    }
    barrier();
    if (diagnostic_backs > 4u) {
        for (uint r = local; r < n; r += 64u) rays[base + 16u + r] = uvec4(0);
        return;
    }
    if (local == 0u) { COUNT(lighting_probes); }
    for (uint r = local; r < n; r += 64u) {
        vec3 way = normalize(mat3(p.rotation) * fibonacci(r, n));
        Indirect indirect;
        rays[base + 16u + r] = floatBitsToUint(trace_ray(probe_origin, way, false, indirect));
        store_indirect(b * n + r, indirect);
    }
}
#endif
