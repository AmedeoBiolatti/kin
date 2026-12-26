// An area light's reflection (Heitz et al.'s linearly transformed cosines, three.js's horizon-clipped form): the
// tables' bilinear fetch, an edge's integral, and a polygon's form from its corners' unit directions (in the
// surface's frame through LTC's inverse for the GGX lobe; in world space for the diffuse form factor). Wound
// counter-clockwise as seen from the fragment.
vec4 kin_ltc_fetch(int table, float roughness, float n_v) {
    const vec2 at = vec2(clamp(roughness, 0.0, 1.0), sqrt(1.0 - clamp(n_v, 0.0, 1.0))) * 63.0;
    const ivec2 i = ivec2(floor(at)), j = min(i + 1, ivec2(63));
    const vec2 f = at - vec2(i);
    const int base = table * 4096;
    const vec4 a = kin_area_ltc[base + i.y * 64 + i.x], b = kin_area_ltc[base + i.y * 64 + j.x];
    const vec4 c = kin_area_ltc[base + j.y * 64 + i.x], d = kin_area_ltc[base + j.y * 64 + j.x];
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
vec3 kin_ltc_edge(vec3 v1, vec3 v2) {
    const float x = dot(v1, v2), y = abs(x);
    const float a = 0.8543985 + (0.4965155 + 0.0145206 * y) * y, b = 3.4175940 + (4.1616724 + y) * y;
    const float v = a / b;
    const float theta_sintheta = x > 0.0 ? v : 0.5 * inversesqrt(max(1.0 - x * x, 1e-7)) - v;
    return cross(v1, v2) * theta_sintheta;
}
// The horizon-clipped form of the polygon whose corners are seen from the fragment along the unit directions c0..c3
// (c3 unused for a triangle), `up` the horizon's normal in their space.
float kin_ltc_form(vec3 c0, vec3 c1, vec3 c2, vec3 c3, bool triangle, vec3 up) {
    vec3 f = kin_ltc_edge(c0, c1) + kin_ltc_edge(c1, c2);
    if (triangle) {
        f += kin_ltc_edge(c2, c0);
    } else {
        f += kin_ltc_edge(c2, c3) + kin_ltc_edge(c3, c0);
    }
    const float l = length(f);
    return max((l * l + dot(f, up)) / (l + 1.0), 0.0);
}
// The area lights' reflection at the fragment: each emitter's GGX by its LTC, unshadowed, times the share of the
// diffuse light the exact pass found unshadowed (`shadowed`, gi_area.comp's, over the same lights' unshadowed form
// factors): one visibility for every emitter, exact where one light dominates.
vec3 kin_area_specular(Surface s, vec3 n, float roughness, vec3 shadowed, vec3 point, uint emitters,
                       float intensity) {
    vec3 t1 = s.v - n * dot(s.v, n);
    t1 = dot(t1, t1) > 1e-12 ? normalize(t1) : normalize(abs(n.y) < 0.9 ? cross(n, vec3(0, 1, 0)) : cross(n, vec3(1, 0, 0)));
    const vec3 t2 = -cross(n, t1);
    const mat3 frame_to = transpose(mat3(t1, t2, n));
    const vec4 m1 = kin_ltc_fetch(0, roughness, s.n_v), m2 = kin_ltc_fetch(1, roughness, s.n_v);
    // LTC's inverse transform in the surface's frame, with that frame's turn: one matrix for the corners.
    const mat3 to_ltc = mat3(vec3(m1.x, 0, m1.y), vec3(0, 1, 0), vec3(m1.z, 0, m1.w)) * frame_to;
    const vec3 fresnel = s.f0 * m2.x + (vec3(1.0) - s.f0) * m2.y;
    vec3 diffuse = vec3(0.0), specular = vec3(0.0);
    for (uint e = 0u; e < emitters; ++e) {
        const vec4 E0 = kin_area_shading[e * 5u], E1 = kin_area_shading[e * 5u + 1u], E2 = kin_area_shading[e * 5u + 2u];
        const vec4 EN = kin_area_shading[e * 5u + 3u], ER = kin_area_shading[e * 5u + 4u];
        const bool triangle = E0.w > 0.5;
        if (EN.w < 0.5 && dot(point - E0.xyz, EN.xyz) <= 0.0) {
            continue; // behind a one-sided emitter
        }
        vec3 q0 = E0.xyz, q1 = E0.xyz + E1.xyz, q2 = E0.xyz + E1.xyz + E2.xyz, q3 = E0.xyz + E2.xyz;
        if (dot(cross(E1.xyz, E2.xyz), point - q0) < 0.0) {
            // Counter-clockwise from point: turn it round.
            const vec3 t = q1;
            q1 = triangle ? q2 : q3;
            if (triangle) {
                q2 = t;
            } else {
                q3 = t;
            }
        }
        if (triangle) {
            q3 = q2; // (a triangle has three corners)
        }
        // Wholly below the horizon: neither form sees any of it.
        if (max(max(dot(q0 - point, n), dot(q1 - point, n)), max(dot(q2 - point, n), dot(q3 - point, n))) <= 0.0) {
            continue;
        }
        const vec3 d0 = normalize(q0 - point), d1 = normalize(q1 - point), d2 = normalize(q2 - point), d3 = normalize(q3 - point);
        // The form factor, in world space: the surface's frame (t1, t2, n) is left-handed, so its z is -n here.
        diffuse += ER.rgb * kin_ltc_form(d0, d1, d2, d3, triangle, -n);
        specular += ER.rgb * kin_ltc_form(normalize(to_ltc * d0), normalize(to_ltc * d1), normalize(to_ltc * d2),
                                          normalize(to_ltc * d3), triangle, vec3(0.0, 0.0, 1.0));
    }
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    const float seen = clamp(dot(shadowed, luma) / max(dot(diffuse * intensity, luma), 1e-6), 0.0, 1.0);
    return specular * fresnel * s.boost * (intensity * seen);
}
