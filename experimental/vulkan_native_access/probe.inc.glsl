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
layout(std430, set = 0, binding = 4) readonly buffer Vertices {
    float vertices[];
};
struct Material {
    uvec4 triangles;
    vec4 albedo_side;
    vec4 emission;
    vec4 uv;
    vec4 mask;
    uvec4 maps;
};
layout(std430, set = 0, binding = 5) readonly buffer Materials {
    Material materials[];
};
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
vec3 vertex(uint first) {
    return vec3(vertices[first], vertices[first + 1], vertices[first + 2]);
}
#ifdef KIN_PROBE_MAPS
#include "probe_material.inc.glsl"
#endif
// Both segments share the same origin and distance convention. If the
// near query misses, the second query can ignore the proven transparent
// cutouts. Overlap the ranges so no ordinary surface falls in a seam.
void trace_scene(rayQueryEXT ray, uint flags, vec3 origin, vec3 direction) {
    float split = uintBitsToFloat(p.batch.x);
    for (int pass = 0; pass < 2; ++pass) {
        float limit = pass == 0 && split > 0.0 ? split : p.tuning.x;
        rayQueryInitializeEXT(ray, scene, flags, pass == 0 ? 255 : 1, origin, p.tuning.z, direction, limit);
        while (rayQueryProceedEXT(ray)) {
#ifdef KIN_PROBE_MAPS
            if (rayQueryGetIntersectionTypeEXT(ray, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
                covered(rayQueryGetIntersectionInstanceCustomIndexEXT(ray, false),
                        rayQueryGetIntersectionPrimitiveIndexEXT(ray, false),
                        rayQueryGetIntersectionBarycentricsEXT(ray, false),
                        mat3(rayQueryGetIntersectionObjectToWorldEXT(ray, false)),
                        rayQueryGetIntersectionTEXT(ray, false)))
                rayQueryConfirmIntersectionEXT(ray);
#endif
        }
        if (split == 0.0 || rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT)
            break;
    }
}

float sun_visibility(vec3 at, vec3 n, vec3 toward) {
    COUNT(secondary_sun_queries);
    rayQueryEXT ray;
    trace_scene(ray, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsCullBackFacingTrianglesEXT,
                at + n * p.tuning.y, toward);
    return rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT ? 1.0 : 0.0;
}

#ifdef KIN_PROBE_COUNTS
#ifdef KIN_GI_ADAPTIVE
#define COUNT_PRIMARY() if (diagnostic) { COUNT(classification_queries); } else { COUNT(primary_queries); }
#define COUNT_LIGHT(field) if (!diagnostic) { COUNT(field); }
#else
#define COUNT_PRIMARY() COUNT(primary_queries)
#define COUNT_LIGHT(field) COUNT(field)
#endif
#else
#define COUNT_PRIMARY()
#define COUNT_LIGHT(field)
#endif
// Every history shares the same primary hit, visibility and feedback lookup.
struct Indirect {
    vec3 steady, a, b;
};
const Indirect dark = Indirect(vec3(0), vec3(0), vec3(0));
vec4 trace_ray(vec3 origin, vec3 way, bool diagnostic, out Indirect indirect) {
    indirect = dark;
    rayQueryEXT ray;
    // Closest hits include backs: the existing probe classifier needs negative back-face distances.
    COUNT_PRIMARY();
    trace_scene(ray, gl_RayFlagsNoneEXT, origin, way);
    if (rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        COUNT_LIGHT(misses);
        indirect.steady = mix(p.ground.rgb, p.ambient.rgb, way.y * .5 + .5);
        return vec4(indirect.steady, 1e4);
    }
    float distance = rayQueryGetIntersectionTEXT(ray, true);
    uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(ray, true);
    uint primitive = rayQueryGetIntersectionPrimitiveIndexEXT(ray, true);
    if (instance >= p.batch.w) {
        COUNT(invalid_hits);
        return vec4(0, 0, 0, 1e4);
    }
    Material m = materials[instance];
    if (primitive >= m.triangles.y) {
        COUNT(invalid_hits);
        return vec4(0, 0, 0, 1e4);
    }
    uint at = m.triangles.x + primitive * 9;
    vec3 object_normal = cross(vertex(at + 3) - vertex(at), vertex(at + 6) - vertex(at));
    mat3 normal_matrix = transpose(mat3(rayQueryGetIntersectionWorldToObjectEXT(ray, true)));
    vec3 n = normalize(normal_matrix * object_normal);
    if (dot(way, n) > 0) {
        COUNT_LIGHT(back_hits);
        if (m.albedo_side.w < .5) {
            return vec4(0, 0, 0, -distance);
        }
        COUNT_LIGHT(double_sided_back_hits);
        n = -n;
#ifdef KIN_PROBE_COUNTS
    } else {
        COUNT_LIGHT(front_hits);
#endif
    }
#ifdef KIN_GI_ADAPTIVE
    if (diagnostic) {
        return vec4(0, 0, 0, distance); // no sun or feedback queries for classification
    }
#endif
    // Geometry determines facing and the secondary ray offset. Interpolated
    // normals affect diffuse shading only, and must stay in the same hemisphere.
    vec3 shading = n;
#ifdef KIN_PROBE_MAPS
    if (m.maps.x != 0u || m.maps.y != 0u) {
        Surface surface = surface_at(m, primitive, rayQueryGetIntersectionBarycentricsEXT(ray, true),
                                     mat3(rayQueryGetIntersectionObjectToWorldEXT(ray, true)));
        apply_maps(m, surface, distance);
        vec3 smooth_n = normal_matrix * surface.normal;
        if (dot(smooth_n, smooth_n) > 1e-12)
            shading = normalize(dot(smooth_n, n) < 0.0 ? -smooth_n : smooth_n);
    }
#endif
    vec3 hit = origin + way * distance;
    vec3 toward = normalize(p.sun_direction.xyz);
    float cosine = max(dot(shading, toward), 0);
    vec3 direct = vec3(0);
    if (cosine > 0 && any(greaterThan(p.sun_colour.rgb, vec3(0))))
        direct = p.sun_colour.rgb * cosine * mix(1.0, sun_visibility(hit, n, toward), p.sun_direction.w);
    const bool split = p.sun_colour.w > 0;
    const bool groups = p.ambient.w > 0;
    vec3 light[4] = vec3[4](vec3(0), vec3(0), vec3(0), vec3(0));
    if (p.probes.counts.w > .5 && p.tuning.w > 0)
        kin_gi_light(p.probes, hit, shading, -way, vec3[4](shading, shading, shading, shading), groups ? 4 : 2, light);
    if (groups) {
        const vec3 gain = m.albedo_side.rgb * p.tuning.w * p.probes.bias.z;
        indirect.a = min((m.maps.w == 1u ? m.emission.rgb : vec3(0)) + gain * light[2], vec3(65504));
        indirect.b = min((m.maps.w == 2u ? m.emission.rgb : vec3(0)) + gain * light[3], vec3(65504));
        if (m.maps.w != 0u) m.emission.rgb = vec3(0);
    }
    const vec3 combined = clamp(m.emission.rgb + m.albedo_side.rgb * (direct + light[0] * p.tuning.w * p.probes.bias.z),
                                vec3(0), vec3(65504));
    if (split)
        indirect.steady = clamp(m.emission.rgb + m.albedo_side.rgb * (light[1] * p.tuning.w * p.probes.bias.z),
                                vec3(0), combined);
    return vec4(combined, distance);
}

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
