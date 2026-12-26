// Material maps are the same SDL image views and samplers used by rasterisation.
// Map indices start at one and pack into eight bits. The fixed descriptor count matches KIN_VK_PROBE_MAPS.
layout(set = 0, binding = 10) uniform sampler2D maps[255];

struct HitAttributes {
    vec2 uv;
    float uv_area;
#ifdef KIN_REFLECTIONS
    vec3 tangent, bitangent;
#endif
};

HitAttributes surface_at(Material m, uint primitive, vec2 bary, mat3 to_world) {
    uint attr = m.triangles.z + primitive * 15u;
    vec2 a = vec2(vertices[attr], vertices[attr + 1u]);
    vec2 ab = (vec2(vertices[attr + 5u], vertices[attr + 6u]) - a) * m.uv.xy;
    vec2 ac = (vec2(vertices[attr + 10u], vertices[attr + 11u]) - a) * m.uv.xy;
    vec2 uv = a * m.uv.xy + m.uv.zw + ab * bary.x + ac * bary.y;
    uint start = m.triangles.x + primitive * 9u;
    vec3 origin = vertex(start);
    vec3 edge1 = to_world * (vertex(start + 3u) - origin);
    vec3 edge2 = to_world * (vertex(start + 6u) - origin);
    float det = ab.x * ac.y - ab.y * ac.x;
    float ratio = abs(det) / max(length(cross(edge1, edge2)), 1e-20);
#ifdef KIN_REFLECTIONS
    // Triangle edges replace screen derivatives in kin_material's UV frame, including mirrored tiling.
    float orientation = abs(det) < 1e-20 ? 0.0 : sign(det);
    return HitAttributes(uv, ratio, (edge1 * ac.y - edge2 * ab.y) * orientation,
                         (edge2 * ab.x - edge1 * ac.x) * orientation);
#else
    return HitAttributes(uv, ratio);
#endif
}

vec4 sample_map(uint index, HitAttributes hit, float distance, bool decode) {
    // Use a quarter of the probe ray angular spacing for the linear footprint.
    // The UV/world area ratio includes both instance scale and material tiling.
    vec2 size = vec2(textureSize(maps[nonuniformEXT(index - 1u)], 0));
#ifdef KIN_REFLECTIONS
    // A mirror sees a pixel cone over both legs of the ray.
    float radius = (receiver_depth + distance) * p.sizes.x;
    float area = 3.14159265 * radius * radius;
#else
    float area = 0.78539816 * distance * distance / float(p.batch.z);
#endif
    float lod = 0.5 * log2(max(hit.uv_area * size.x * size.y * area, 1e-20));
    vec4 texel = textureLod(maps[nonuniformEXT(index - 1u)], hit.uv, lod);
    if (decode)
        texel.rgb = mix(pow((texel.rgb + 0.055) / 1.055, vec3(2.4)), texel.rgb / 12.92,
                        lessThanEqual(texel.rgb, vec3(0.04045)));
    return texel;
}

bool covered(uint instance, uint primitive, vec2 bary, mat3 to_world, float distance) {
    if (instance >= p.batch.w)
        return false;
    Material m = materials[instance];
    if (primitive >= m.triangles.y || m.maps.x == 0u)
        return false;
    HitAttributes hit = surface_at(m, primitive, bary, to_world);
    return sample_map(m.maps.x, hit, distance, false).a * m.mask.x >= m.mask.y;
}

void apply_maps(inout Material m, HitAttributes hit, float distance) {
    vec3 base = vec3(1);
    if (m.maps.x != 0u)
        base = sample_map(m.maps.x, hit, distance, (m.maps.z & 1u) != 0u).rgb;
    m.albedo_side.rgb *= base;
    if (m.maps.y != 0u)
        m.emission.rgb *= sample_map(m.maps.y, hit, distance, (m.maps.z & 2u) != 0u).rgb;
    else if (m.mask.z == 0.0)
        m.emission.rgb *= base;
}

#ifdef KIN_REFLECTIONS
vec3 reflection_maps(inout Material m, HitAttributes hit, float distance, vec3 n, float front,
                     inout vec4 layers) {
    uint mr = m.triangles.w & 255u;
    uint normal = (m.triangles.w >> 8u) & 255u;
    uint finish = (m.triangles.w >> 16u) & 255u;
    uint occlusion = m.triangles.w >> 24u;
    vec4 orm;
    if (occlusion != 0u) {
        orm = sample_map(occlusion, hit, distance, false);
        layers.x = mix(1.0, orm.r, float(m.maps.z >> 16u) / 65535.0);
        if (finish != 0u)
            layers.yzw = orm.gba; // stand-in only: coat, coat roughness and dielectric specular
    }
    vec3 v;
    if (finish != 0u) {
        // gi_proxy.frag has already applied the graph, including UV transforms, factors and normal strength.
        vec4 baked = sample_map(finish, hit, distance, false);
        m.emission.w = baked.z;
        m.mask.w = baked.w;
        v = vec3(baked.xy, -1.0);
    } else {
        if (mr != 0u) {
            vec2 factors = mr == occlusion ? orm.bg : sample_map(mr, hit, distance, false).bg;
            m.mask.w *= factors.x;
            m.emission.w *= factors.y;
        }
        if (normal == 0u || uintBitsToFloat(m.maps.w) == 0.0)
            return n;
        v = sample_map(normal, hit, distance, false).xyz * 2.0 - 1.0;
    }
    vec3 t = hit.tangent - n * dot(n, hit.tangent);
    vec3 b = hit.bitangent - n * dot(n, hit.bitangent);
    if (min(dot(t, t), dot(b, b)) < 1e-20)
        return n;
    if (v.z < 0.0) // BC5 and baked normals have only two channels.
        v.z = sqrt(max(1.0 - dot(v.xy, v.xy), 0.0));
    if (finish == 0u)
        v.xy *= uintBitsToFloat(m.maps.w);
    vec3 mapped = front * (normalize(t) * v.x - normalize(b) * v.y) + n * v.z;
    return dot(mapped, mapped) > 1e-20 ? normalize(mapped) : n;
}
#endif
