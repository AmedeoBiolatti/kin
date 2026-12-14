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
    float split = uintBitsToFloat(p.batch.x);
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
vec3 reflected_lighting(vec3 hit, vec3 n, vec3 shading, vec3 to_eye) {
    vec3 light = mix(p.ground.rgb, p.ambient.rgb, shading.y * .5 + .5);
    // As on a visible surface, probe coverage replaces the diffuse sky, including in enclosed rooms.
    if (p.probes.counts.w > .5) {
        vec3 irradiance[4];
        float coverage;
        if (kin_gi_light(p.probes, hit, shading, to_eye, vec3[4](shading, shading, shading, shading),
                         1, irradiance, coverage))
            light = mix(light, irradiance[0] * p.probes.bias.z, coverage);
    }
    float fill = dot(shading, p.fill_direction.xyz);
    if (fill > 0.0 && any(greaterThan(p.fill_colour.rgb, vec3(0)))) {
        if (p.fill_direction.w > 0.0)
            fill *= mix(1.0, visibility(hit, n, p.fill_direction.xyz, p.tuning.x), p.fill_direction.w);
        light += p.fill_colour.rgb * fill;
    }
    for (uint j = 0; j < p.batch.z; ++j) {
        Lamp lamp = p.lamps[j];
        vec3 to = lamp.at.xyz - hit;
        float d2 = dot(to, to);
        float r2 = d2 / (lamp.at.w * lamp.at.w);
        if (r2 >= 1.0 || dot(to, shading) <= 0.0)
            continue;
        vec3 toward = to * inversesqrt(max(d2, 1e-12));
        float window = 1.0 - r2 * r2;
        if (lamp.axis.w > -1.5)
            window *= clamp((dot(-toward, lamp.axis.xyz) - lamp.axis.w) * lamp.cone.x, 0.0, 1.0);
        if (window <= 0.0)
            continue;
        // cone.y is shadow reach. Aim from the displaced origin and stop before the emitter.
        if (lamp.cone.y > 0.0 && d2 < lamp.cone.y * lamp.cone.y) {
            vec3 segment = to - n * p.tuning.y;
            float len = length(segment);
            if (len > 2.0 * p.tuning.z && visibility(hit, n, segment / len, len - p.tuning.z) == 0.0)
                continue;
        }
        light += lamp.colour.rgb * (dot(shading, toward) * window * window / max(d2, lamp.colour.w));
    }
    return light;
}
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
// Every history shares the same primary hit, visibility and feedback lookup.
struct Indirect {
    vec3 steady, a, b;
};
const Indirect dark = Indirect(vec3(0), vec3(0), vec3(0));
vec4 trace_ray(vec3 origin, vec3 way, bool diagnostic, out Indirect indirect) {
    indirect = dark;
    rayQueryEXT ray;
    float travelled = 0.0;
    COUNT_PRIMARY();
#ifdef KIN_REFLECTIONS
    // Clip the query at the nearest opening. The same TLAS contains both sides of every link.
    for (int crossing = 0; ; ++crossing) {
        float limit = p.tuning.x - travelled;
        int portal = next_portal(origin, way, limit);
        if (limit >= p.tuning.z) {
            trace_scene(ray, gl_RayFlagsCullBackFacingTrianglesEXT, origin, way, limit, travelled);
            if (rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT)
                break;
        }
        if (portal < 0 || crossing == 4)
            return vec4(0);
        mat4 through = p.portals[portal].through;
        origin = (through * vec4(origin + way * limit, 1.0)).xyz;
        way = normalize(mat3(through) * way);
        travelled += limit;
    }
#else
    // Probe classification needs negative back-face distances.
    trace_scene(ray, gl_RayFlagsNoneEXT, origin, way, p.tuning.x, 0.0);
    if (rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        COUNT_LIGHT(misses);
        indirect.steady = mix(p.ground.rgb, p.ambient.rgb, way.y * .5 + .5);
        return vec4(indirect.steady, 1e4);
    }
#endif
    float segment = rayQueryGetIntersectionTEXT(ray, true);
    float distance = travelled + segment;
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
    vec3 hit = origin + way * segment;
    vec3 toward = normalize(p.sun_direction.xyz);
    float cosine = max(dot(shading, toward), 0);
    vec3 direct = vec3(0);
    if (cosine > 0 && any(greaterThan(p.sun_colour.rgb, vec3(0)))) {
        COUNT(secondary_sun_queries);
        direct = p.sun_colour.rgb * cosine * mix(1.0, visibility(hit, n, toward, p.tuning.x), p.sun_direction.w);
    }
#ifdef KIN_REFLECTIONS
    vec3 light = direct + reflected_lighting(hit, n, shading, -way);
    return vec4(clamp(m.emission.rgb + m.albedo_side.rgb * light, vec3(0), vec3(65504)), distance);
#else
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
