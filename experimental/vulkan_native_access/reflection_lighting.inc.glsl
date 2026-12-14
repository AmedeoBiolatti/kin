// Single-bounce stock metallic-roughness shading. Use the incident ray in the final room as the view.
vec3 reflected_lighting(Material m, vec3 hit, vec3 n, vec3 shading, vec3 to_eye) {
    vec3 base = m.albedo_side.rgb;
    float metallic = clamp(m.mask.w, 0.0, 1.0);
    float roughness = clamp(m.emission.w, 0.045, 1.0);
    vec3 f0 = mix(vec3(0.04), base, metallic);
    float nv = clamp(dot(shading, to_eye), 0.0, 1.0);
    vec2 ab = environment_brdf(roughness, nv);
    bool multi = p.fill_colour.w > 0.5;
    vec3 boost = multi ? vec3(1) + f0 * (1.0 / max(ab.x + ab.y, 1e-3) - 1.0) : vec3(1);
    Surface s = Surface(shading, to_eye, nv, roughness * roughness, base * (1.0 - metallic), f0, boost,
                        vec3(0), 0.0, 0.0, 0.04, 0.0, vec2(1));

    // Approximate the second bounce with the same probe field and ambient fallback as the diffuse term.
    vec3 r = mix(reflect(-to_eye, shading), shading, s.alpha);
    r = dot(r, r) > 1e-12 ? normalize(r) : shading;
    vec3 around = mix(p.ground.rgb, p.ambient.rgb, shading.y * .5 + .5);
    vec3 above = mix(p.ground.rgb, p.ambient.rgb, r.y * .5 + .5);
    if (p.probes.counts.w > .5) {
        vec3 irradiance[4];
        float coverage;
        if (kin_gi_light(p.probes, hit, shading, to_eye, vec3[4](shading, r, shading, shading),
                         2, irradiance, coverage)) {
            around = mix(around, irradiance[0] * p.probes.bias.z, coverage);
            above = mix(above, irradiance[1] * p.probes.bias.z, coverage);
        }
    }
    vec3 dielectric = multi ? sky_reflectance(vec3(0.04), ab) : vec3(0.04 * ab.x + ab.y);
    vec3 metal = multi ? sky_reflectance(base, ab) : base * ab.x + ab.y * fresnel_edge(base);
    vec3 light = s.diffuse * (vec3(1) - dielectric) * around + mix(dielectric, metal, metallic) * above;

    vec3 sun = p.sun_direction.xyz;
    if (dot(shading, sun) > 0.0 && any(greaterThan(p.sun_colour.rgb, vec3(0)))) {
        Surface disc = s;
        disc.alpha = max(s.alpha, p.sun_colour.w);
        float seen = mix(1.0, visibility(hit, n, sun, p.tuning.x), p.sun_direction.w);
        light += shade(disc, sun, p.sun_colour.rgb * seen);
    }
    vec3 fill = p.fill_direction.xyz;
    if (dot(shading, fill) > 0.0 && any(greaterThan(p.fill_colour.rgb, vec3(0)))) {
        float seen = 1.0;
        if (p.fill_direction.w > 0.0)
            seen = mix(1.0, visibility(hit, n, fill, p.tuning.x), p.fill_direction.w);
        light += shade(s, fill, p.fill_colour.rgb * seen);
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
        Surface local = s;
        local.alpha = max(s.alpha, sqrt(clamp(lamp.colour.w / max(d2, 1e-8), 0.0, 1.0)));
        light += shade(local, toward, lamp.colour.rgb * (window * window / max(d2, lamp.colour.w)));
    }
    return m.emission.rgb + light;
}
