// Closest-hit material evaluation shared by probe gathering and mirror rays.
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

vec3 vertex(uint first) {
    return vec3(vertices[first], vertices[first + 1], vertices[first + 2]);
}
#ifdef KIN_PROBE_MAPS
#include "probe_material.inc.glsl"
#endif
// Both segments share the same origin and distance convention. If the
// near query misses, the second query can ignore the proven transparent
// cutouts. Overlap the ranges so no ordinary surface falls in a seam.
void trace_scene(rayQueryEXT ray, uint flags, vec3 origin, vec3 direction, float maximum, float travelled) {
#ifdef KIN_REFLECTIONS
    const float split = 0.0; // Only GI proves a cutout distance. Reflections use batch.x for the second bounce.
#else
    float split = uintBitsToFloat(p.batch.x);
#endif
    for (int pass = 0; pass < 2; ++pass) {
        float limit = pass == 0 && split > 0.0 ? split : maximum;
        rayQueryInitializeEXT(ray, scene, flags, pass == 0 ? 255 : 1, origin, p.tuning.z, direction, limit);
        while (rayQueryProceedEXT(ray)) {
#ifdef KIN_PROBE_MAPS
            if (rayQueryGetIntersectionTypeEXT(ray, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
                covered(rayQueryGetIntersectionInstanceCustomIndexEXT(ray, false),
                        rayQueryGetIntersectionPrimitiveIndexEXT(ray, false),
                        rayQueryGetIntersectionBarycentricsEXT(ray, false),
                        mat3(rayQueryGetIntersectionObjectToWorldEXT(ray, false)),
                        travelled + rayQueryGetIntersectionTEXT(ray, false)))
                rayQueryConfirmIntersectionEXT(ray);
#endif
        }
        if (split == 0.0 || rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT)
            break;
    }
}

float visibility(vec3 at, vec3 n, vec3 toward, float limit) {
    rayQueryEXT ray;
    trace_scene(ray, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsCullBackFacingTrianglesEXT,
                at + n * p.tuning.y, toward, limit, 0.0);
    return rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT ? 1.0 : 0.0;
}

#ifdef KIN_REFLECTIONS
#include "reflection_lighting.inc.glsl"
#endif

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
#ifndef KIN_REFLECTIONS
// Every history shares the same primary hit, visibility and feedback lookup.
struct Indirect {
    vec3 steady, a, b;
};
const Indirect dark = Indirect(vec3(0), vec3(0), vec3(0));
vec4 trace_ray(vec3 origin, vec3 way, bool diagnostic, out Indirect indirect) {
    indirect = dark;
    rayQueryEXT ray;
    COUNT_PRIMARY();
    const float travelled = 0.0;
    // Probe classification needs negative back-face distances.
    trace_scene(ray, gl_RayFlagsNoneEXT, origin, way, p.tuning.x, 0.0);
    if (rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        COUNT_LIGHT(misses);
        indirect.steady = mix(p.ground.rgb, p.ambient.rgb, way.y * .5 + .5);
        return vec4(indirect.steady, 1e4);
    }
#else
vec4 trace_reflection_hit(vec3 origin, vec3 way, float travelled, inout int crossings,
                          bool can_continue, out SpecularBounce next) {
    rayQueryEXT ray;
#ifdef KIN_NEAR_LIGHT
    const float reach = p.tuning.w;
    const uint facing = gl_RayFlagsNoneEXT; // the back of a single-sided wall blocks light too
#else
    const float reach = p.tuning.x;
    const uint facing = gl_RayFlagsCullBackFacingTrianglesEXT;
#endif
    // Clip the query at the nearest opening. The same TLAS contains both sides of every link.
    for (;; ++crossings) {
        float limit = reach - travelled;
        int portal = next_portal(origin, way, limit);
        if (limit >= p.tuning.z) {
            trace_scene(ray, facing, origin, way, limit, travelled);
            if (rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT)
                break;
        }
        if (portal < 0 || crossings == 4)
            return vec4(0);
        mat4 through = p.portals[portal].through;
        origin = (through * vec4(origin + way * limit, 1.0)).xyz;
        way = normalize(mat3(through) * way);
        travelled += limit;
    }
#endif
    float segment = rayQueryGetIntersectionTEXT(ray, true);
    float distance = travelled + segment;
    uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(ray, true);
    uint primitive = rayQueryGetIntersectionPrimitiveIndexEXT(ray, true);
    if (instance >= p.batch.w || primitive >= materials[instance].triangles.y) {
        COUNT(invalid_hits);
#ifdef KIN_REFLECTIONS
        return vec4(0);
#else
        return vec4(0, 0, 0, 1e4);
#endif
    }
    Material m = materials[instance];
    uint at = m.triangles.x + primitive * 9;
    vec3 object_normal = cross(vertex(at + 3) - vertex(at), vertex(at + 6) - vertex(at));
    mat3 normal_matrix = transpose(mat3(rayQueryGetIntersectionWorldToObjectEXT(ray, true)));
    vec3 n = normalize(normal_matrix * object_normal);
    bool back = dot(way, n) > 0;
    if (back) {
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
    // Only the geometric normal determines facing and offsets secondary rays.
    vec3 shading = n;
#ifdef KIN_REFLECTIONS
    float footprint = 0.0;
    vec4 layers = vec4(1.0, 0.0, 0.045, 0.5); // occlusion, coat, coat roughness and specular
#endif
    if (m.triangles.z != 0xffffffffu) {
        vec2 bary = rayQueryGetIntersectionBarycentricsEXT(ray, true);
        uint attr = m.triangles.z + primitive * 15u;
        vec3 na = vertex(attr + 2u), nb = vertex(attr + 7u), nc = vertex(attr + 12u);
        vec3 smooth_n = normal_matrix * (na * (1.0 - bary.x - bary.y) + nb * bary.x + nc * bary.y);
        if (dot(smooth_n, smooth_n) > 1e-12)
            shading = normalize(dot(smooth_n, n) < 0.0 ? -smooth_n : smooth_n);
#ifdef KIN_REFLECTIONS
        if (can_continue || p.environment.y > 0.0 || p.local.probes.x > 0.5) {
            mat3 world = mat3(rayQueryGetIntersectionObjectToWorldEXT(ray, true));
            footprint = environment_footprint(world * (vertex(at + 3u) - vertex(at)),
                                              world * (vertex(at + 6u) - vertex(at)),
                                              normal_matrix * (nb - na), normal_matrix * (nc - na),
                                              smooth_n, way, distance);
        }
#endif
#ifdef KIN_PROBE_MAPS
        if (m.maps.x != 0u || m.maps.y != 0u || m.triangles.w != 0u) {
            HitAttributes surface = surface_at(m, primitive, bary, mat3(rayQueryGetIntersectionObjectToWorldEXT(ray, true)));
            apply_maps(m, surface, distance);
#ifdef KIN_REFLECTIONS
            shading = reflection_maps(m, surface, distance, shading, back ? -1.0 : 1.0, layers);
#endif
        }
#endif
    }
    vec3 hit = origin + way * segment;
#ifdef KIN_REFLECTIONS
    vec3 light = reflected_lighting(m, hit, n, shading, -way, footprint, layers, can_continue, next);
    return vec4(light, distance);
#else
    vec3 toward = normalize(p.sun_direction.xyz);
    float cosine = max(dot(shading, toward), 0);
    vec3 direct = vec3(0);
    if (cosine > 0 && any(greaterThan(p.sun_colour.rgb, vec3(0)))) {
        COUNT(secondary_sun_queries);
        direct = p.sun_colour.rgb * cosine * mix(1.0, visibility(hit, n, toward, p.tuning.x), p.sun_direction.w);
    }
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
#endif
}
