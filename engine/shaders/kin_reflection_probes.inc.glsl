// Shared by the raster light pass and native reflection hits. KIN_PROBE_FRAME supplies the count,
// last specular level and six vec4s per box. uEnvSpecular holds their filtered panoramas.
// The reflection probes' light at `p` along `r` (unit), at the level `lod`: every probe whose influence box holds `p`, in
// the renderer's order (by priority, then the smaller), each taking its weight of what the ones before left; .a the
// share they took (the rest is the environment's). A probe with a parallax box is read toward where the ray leaves it,
// from where it was captured (reflection_probe_direction in reflection_probes3d.cpp does the same on the CPU). `own`: the
// share taken by probes without parallax (a shiny thing's own, captured from its centre), which the screen-space
// reflections leave alone.
vec4 kin_probe_reflection(vec3 p, vec3 r, float lod, out float own) {
    vec3 sum = vec3(0.0);
    float share = 0.0;
    own = 0.0;
    const int count = int(KIN_PROBE_FRAME.probes.x);
    for (int i = 0; i < count && share < 0.999; ++i) {
        const vec4 a0 = KIN_PROBE_FRAME.probe[i * 6], a1 = KIN_PROBE_FRAME.probe[i * 6 + 1], a2 = KIN_PROBE_FRAME.probe[i * 6 + 2];
        const vec4 a3 = KIN_PROBE_FRAME.probe[i * 6 + 3], a4 = KIN_PROBE_FRAME.probe[i * 6 + 4], a5 = KIN_PROBE_FRAME.probe[i * 6 + 5];
        const vec3 centre = vec3(a0.w, a1.w, a2.w);
        const vec3 q = p - centre;
        const vec3 local = vec3(dot(a0.xyz, q), dot(a1.xyz, q), dot(a2.xyz, q));
        const vec3 room = a3.xyz - abs(local);
        const float inside = min(min(room.x, room.y), room.z);
        if (inside <= 0.0)
            continue;
        const float weight = a3.w > 0.0 ? min(inside / a3.w, 1.0) : 1.0;
        vec3 way = r;
        const vec3 half_box = a4.xyz;
        if (half_box.x > 0.0 && all(lessThanEqual(abs(local), half_box))) {
            const vec3 d = vec3(dot(a0.xyz, r), dot(a1.xyz, r), dot(a2.xyz, r));
            // Where the ray leaves the box: the nearest of the faces it heads for.
            const vec3 face = mix(-half_box, half_box, step(0.0, d));
            vec3 leave = vec3(1e30);
            for (int k = 0; k < 3; ++k)
                if (abs(d[k]) > 1e-8)
                    leave[k] = (face[k] - local[k]) / d[k];
            const float t = min(min(leave.x, leave.y), leave.z);
            const vec3 hit = centre + mat3(a0.xyz, a1.xyz, a2.xyz) * (local + d * t);
            const vec3 toward = hit - a5.xyz;
            way = dot(toward, toward) > 1e-12 ? normalize(toward) : r;
        }
        const vec2 uv = vec2(0.5 + atan(way.z, way.x) / (2.0 * PI), 0.5 - asin(clamp(way.y, -1.0, 1.0)) / PI);
        const float take = weight * (1.0 - share);
        sum += textureLod(uEnvSpecular, vec3(uv, abs(a5.w)), lod).rgb * a4.w * take;
        share += take;
        own += half_box.x > 0.0 ? 0.0 : take;
    }
    return vec4(sum, share);
}

// The reflection probes' diffuse light for a surface at `p` facing `n` (what one facing that way receives, over pi: the
// level after their specular ones), blended by their boxes as kin_probe_reflection blends; .a their share. Only the
// probes that give it (a positive layer: ReflectionProbeSource3D::diffuse), read as if infinitely far (diffuse light
// barely moves with the parallax).
vec4 kin_probe_irradiance(vec3 p, vec3 n) {
    vec3 sum = vec3(0.0);
    float share = 0.0;
    const int count = int(KIN_PROBE_FRAME.probes.x);
    const vec2 uv = vec2(0.5 + atan(n.z, n.x) / (2.0 * PI), 0.5 - asin(clamp(n.y, -1.0, 1.0)) / PI);
    for (int i = 0; i < count && share < 0.999; ++i) {
        const vec4 a5 = KIN_PROBE_FRAME.probe[i * 6 + 5];
        if (a5.w < 0.0)
            continue;
        const vec4 a0 = KIN_PROBE_FRAME.probe[i * 6], a1 = KIN_PROBE_FRAME.probe[i * 6 + 1], a2 = KIN_PROBE_FRAME.probe[i * 6 + 2];
        const vec4 a3 = KIN_PROBE_FRAME.probe[i * 6 + 3];
        const vec3 q = p - vec3(a0.w, a1.w, a2.w);
        const vec3 room = a3.xyz - abs(vec3(dot(a0.xyz, q), dot(a1.xyz, q), dot(a2.xyz, q)));
        const float inside = min(min(room.x, room.y), room.z);
        if (inside <= 0.0)
            continue;
        const float take = (a3.w > 0.0 ? min(inside / a3.w, 1.0) : 1.0) * (1.0 - share);
        sum += textureLod(uEnvSpecular, vec3(uv, a5.w), KIN_PROBE_FRAME.probes.y + 1.0).rgb * KIN_PROBE_FRAME.probe[i * 6 + 4].w * take;
        share += take;
    }
    return vec4(sum, share);
}
