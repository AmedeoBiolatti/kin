// The same equirectangular convention as kin_material. Directions are in the final room's world space.
vec2 environment_uv(vec3 d) {
    vec2 turn = p.environment.zw;
    vec2 xz = vec2(dot(turn, d.xz), dot(turn, vec2(d.z, -d.x)));
    float longitude = dot(xz, xz) > 0.0 ? atan(xz.y, xz.x) : 0.0;
    return vec2(0.5 + longitude / (2.0 * PI), 0.5 - asin(clamp(d.y, -1.0, 1.0)) / PI);
}

vec3 ambient_light(vec3 d) {
    if (p.environment.y > 0.0)
        return textureLod(uEnvIrradiance, environment_uv(d), 0.0).rgb * p.environment.x;
    return mix(p.ground.rgb, p.ambient.rgb, d.y * .5 + .5);
}

// Estimate kin_reflection_footprint without screen derivatives. Project the triangle onto the plane
// perpendicular to the ray, then measure the RMS change of its smooth normal across a pixel.
float environment_footprint(vec3 ab, vec3 ac, vec3 db, vec3 dc, vec3 normal, vec3 way, float distance) {
    float norm2 = dot(normal, normal);
    if (norm2 < 1e-12 || dot(db, db) + dot(dc, dc) == 0.0)
        return 0.0;
    // Differentiate the normalized interpolant, including nonuniform instance scale.
    db -= normal * (dot(normal, db) / norm2);
    dc -= normal * (dot(normal, dc) / norm2);
    // u/det and v/det are the gradients of the two barycentric coordinates on that plane.
    vec3 u = cross(way, ac), v = cross(ab, way);
    float det = dot(ab, u);
    float slope2 = dot(db, db) * dot(u, u) + dot(dc, dc) * dot(v, v) + 2.0 * dot(db, dc) * dot(u, v);
    float width = 2.0 * (receiver_depth + distance) * p.sizes.x;
    float turn = width * sqrt(max(slope2, 0.0) / max(2.0 * det * det * norm2, 1e-30));
    return sqrt(min(2.0 * turn, 1.0)); // the reflected direction turns twice as far as the normal
}

// The continuing ray carries only the part of the specular response it can replace.
struct SpecularBounce {
    vec3 origin, way;
    vec3 weight, fallback; // fallback already includes the separate base and coat weights
};

vec3 reflected_sky(vec3 mirror, vec3 bent, float blur) {
    if (p.environment.y > 0.0)
        return textureLod(uEnvSpecular, vec3(environment_uv(mirror), 0.0), blur * p.environment.y).rgb *
               p.environment.x;
    return ambient_light(bent);
}

// A weak dielectric highlight does not warrant another query, but its grazing reflection can.
vec3 continuation(vec3 response, float blur) {
    float strength = max(max(response.r, response.g), response.b);
    return response * (1.0 - smoothstep(.06, .18, blur)) * smoothstep(.05, .15, strength);
}

// Use the incident ray in the final room as the view.
vec3 reflected_lighting(Material m, vec3 hit, vec3 n, vec3 shading, vec3 to_eye, float footprint,
                        vec3 layers, bool can_continue, out SpecularBounce next) {
    float occlusion = clamp(layers.x, 0.0, 1.0);
    float coat = layers.y;
    float coat_roughness = clamp(layers.z, 0.045, 1.0);
    vec3 base = m.albedo_side.rgb;
    float metallic = clamp(m.mask.w, 0.0, 1.0);
    float roughness = clamp(m.emission.w, 0.045, 1.0);
    vec3 f0 = mix(vec3(0.04), base, metallic);
    float nv = clamp(dot(shading, to_eye), 0.0, 1.0);
    vec2 ab = environment_brdf(roughness, nv);
    bool multi = p.fill_colour.w > 0.5;
    vec3 boost = multi ? vec3(1) + f0 * (1.0 / max(ab.x + ab.y, 1e-3) - 1.0) : vec3(1);
    Surface s = Surface(shading, to_eye, nv, roughness * roughness, base * (1.0 - metallic), f0, boost,
                        vec3(0), coat, coat_roughness * coat_roughness, 0.04, 0.0, vec2(1));

    // The GGX mip already accounts for roughness. Only the broader probe lookup bends toward the normal.
    vec3 mirror = reflect(-to_eye, shading);
    vec3 r = mix(mirror, shading, s.alpha);
    r = dot(r, r) > 1e-12 ? normalize(r) : shading;
    vec3 around = ambient_light(shading);
    float blur = max(roughness, footprint);
    vec3 above = reflected_sky(mirror, r, blur);
    float coat_blur = max(coat_roughness, footprint);
    vec3 coat_above = vec3(0);
    if (coat > 0.0) {
        vec3 bent = mix(mirror, shading, s.coat_alpha);
        bent = dot(bent, bent) > 1e-12 ? normalize(bent) : shading;
        coat_above = reflected_sky(mirror, bent, coat_blur);
    }
    // Match raster precedence: GI replaces local diffuse, local reflections replace GI specular.
    if (p.local.probes.x > 0.5) {
        vec4 diffuse = kin_probe_irradiance(hit, shading);
        around = diffuse.rgb + around * (1.0 - diffuse.a);
    }
    if (p.probes.counts.w > .5) {
        vec3 irradiance[4];
        float coverage;
        if (kin_gi_light(p.probes, hit, shading, to_eye, vec3[4](shading, r, shading, shading),
                         2, irradiance, coverage)) {
            around = mix(around, irradiance[0] * p.probes.bias.z, coverage);
            // Match the raster GI resolve. Keep sharp reflections only where the probes see the sky.
            vec3 traced = irradiance[1] * p.probes.bias.z;
            const vec3 luma = vec3(.2126, .7152, .0722);
            float seen = clamp(dot(traced, luma) / max(dot(ambient_light(r), luma), 1e-6), 0.0, 1.0);
            float smooth_share = (1.0 - roughness) * (1.0 - roughness);
            above = mix(above, mix(traced, above * seen, smooth_share), coverage);
            if (coat > 0.0) {
                float coat_smooth = (1.0 - coat_roughness) * (1.0 - coat_roughness);
                coat_above = mix(coat_above, mix(traced, coat_above * seen, coat_smooth), coverage);
            }
        }
    }
    if (p.local.probes.x > 0.5) {
        float own;
        vec4 local = kin_probe_reflection(hit, mirror, blur * p.local.probes.y, own);
        above = local.rgb + above * (1.0 - local.a);
        if (coat > 0.0) {
            vec4 coated = kin_probe_reflection(hit, mirror, coat_blur * p.local.probes.y, own);
            coat_above = coated.rgb + coat_above * (1.0 - coated.a);
        }
    }
    vec3 dielectric = multi ? sky_reflectance(vec3(0.04), ab) : vec3(0.04 * ab.x + ab.y);
    vec3 metal = multi ? sky_reflectance(base, ab) : base * ab.x + ab.y * fresnel_edge(base);
    // Match kin_coated. Occlusion applies only to indirect light, including a continuing ray.
    float under = 1.0 - coat * fresnel(vec3(0.04), nv).x;
    vec3 specular = under * mix(dielectric, metal, metallic);
    vec3 coat_specular = vec3(0);
    if (coat > 0.0)
        coat_specular = coat * sky_reflectance(vec3(0.04), environment_brdf(coat_roughness, nv));
    next.weight = vec3(0);
    if (can_continue && nv > 0.0 && dot(mirror, n) > 0.0 && (blur < .18 || (coat > 0.0 && coat_blur < .18))) {
        // Both lobes point along the same mirror ray but see different mip levels on a miss.
        vec3 base_ray = continuation(specular, blur);
        vec3 coat_ray = continuation(coat_specular, coat_blur);
        next.weight = occlusion * (base_ray + coat_ray);
        next.fallback = occlusion * (base_ray * above + coat_ray * coat_above);
        next.origin = hit + n * p.tuning.y;
        next.way = mirror;
        specular -= base_ray;
        coat_specular -= coat_ray;
    }
    vec3 diffuse = under * s.diffuse * (vec3(1) - dielectric) * around;
    vec3 light = occlusion * (diffuse + specular * above + coat_specular * coat_above);

    vec3 sun = p.sun_direction.xyz;
    if (dot(shading, sun) > 0.0 && any(greaterThan(p.sun_colour.rgb, vec3(0)))) {
        Surface disc = s;
        disc.alpha = max(s.alpha, p.sun_colour.w);
        disc.coat_alpha = max(s.coat_alpha, p.sun_colour.w);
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
        float span = sqrt(clamp(lamp.colour.w / max(d2, 1e-8), 0.0, 1.0));
        local.alpha = max(s.alpha, span);
        local.coat_alpha = max(s.coat_alpha, span);
        light += shade(local, toward, lamp.colour.rgb * (window * window / max(d2, lamp.colour.w)));
    }
    return m.emission.rgb + light;
}
