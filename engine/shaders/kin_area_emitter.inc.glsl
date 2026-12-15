// Shared by the GI passes and reflection hits. The caller supplies kin_area_emitters
// and kin_area_strength (one for the main pass's already scaled emitter records).
// An emitter as the shaders use it: its frame, its corners round it (a triangle's third twice), its light.
struct KinAreaEmitter {
    vec3 P0, P1, P2, ne, radiance;
    vec3 c0, c1, c2, c3;
    float jacobian;
    bool triangle, two_sided;
};

KinAreaEmitter kin_area_load(uint e) {
    const vec4 E0 = kin_area_emitters[e * 5u], E1 = kin_area_emitters[e * 5u + 1u], E2 = kin_area_emitters[e * 5u + 2u];
    const vec4 EN = kin_area_emitters[e * 5u + 3u], ER = kin_area_emitters[e * 5u + 4u];
    KinAreaEmitter m;
    m.P0 = E0.xyz;
    m.P1 = E1.xyz;
    m.P2 = E2.xyz;
    m.ne = EN.xyz;
    m.triangle = E0.w > 0.5;
    m.two_sided = EN.w > 0.5;
    m.jacobian = E2.w;
    const uint gi = uint(E1.w + 0.5);
    m.radiance = ER.rgb * (gi > 0u ? kin_area_strength(gi) : 1.0);
    m.c0 = m.P0;
    m.c1 = m.P0 + m.P1;
    m.c2 = m.P0 + m.P1 + m.P2;
    m.c3 = m.triangle ? m.c2 : m.P0 + m.P2;
    return m;
}

// The emitter's form factor seen from `point` facing `n` (its light over pi, per unit radiance), exact: its polygon
// clipped to the horizon, Lambert's sum over the edges (each edge's angle times its plane's normal along n).
float kin_area_form_factor(KinAreaEmitter m, vec3 point, vec3 n) {
    const int count = m.triangle ? 3 : 4;
    const vec3 corners[4] = vec3[4](m.c0 - point, m.c1 - point, m.c2 - point, m.c3 - point);
    vec3 kept[5];
    int k = 0;
    for (int i = 0; i < 4; ++i) {
        if (i < count) {
            const vec3 a = corners[i], b = corners[(i + 1) % count];
            const float da = dot(a, n), db = dot(b, n);
            if (da > 0.0) {
                kept[k++] = a;
            }
            if ((da > 0.0) != (db > 0.0)) {
                kept[k++] = a + (b - a) * (da / (da - db)); // where the edge crosses the horizon
            }
        }
    }
    float f = 0.0;
    for (int i = 0; i < 5; ++i) {
        if (i < k) {
            const vec3 u = normalize(kept[i]), v = normalize(kept[(i + 1) % k]);
            const vec3 c = cross(u, v);
            const float s = length(c);
            f += s > 1e-12 ? dot(c, n) * atan(s, dot(u, v)) / s : 0.0;
        }
    }
    return abs(f) * (0.5 / 3.14159265);
}

// Whether `point` facing `n` can have any of its light: in front of a one-sided one, some of it above the horizon.
bool kin_area_wants(KinAreaEmitter m, vec3 point, vec3 n) {
    if (dot(m.radiance, vec3(1.0)) <= 0.0 || (!m.two_sided && dot(point - m.P0, m.ne) <= 0.0)) {
        return false;
    }
    return max(max(dot(m.c0 - point, n), dot(m.c1 - point, n)), max(dot(m.c2 - point, n), dot(m.c3 - point, n))) > 0.0;
}
