// The front slot holds the full cosine-weighted mean. On a one-sided metal the unused back
// slot holds the share from the ordinary sun and its reflected direction (gi_light.comp).
// Use the last ray segment, including after a portal, for both probe hits and the radiance view.
vec3 kin_gi_outgoing(vec3 mean, vec4 normal, ivec3 voxel, vec3 way) {
    if (normal.a <= 128.5 / 255.0 || normal.a > 0.75) return mean;
    const vec4 sun = texelFetch(uRadianceBack, voxel, 0);
    const uint bits = uint(sun.a + 2048.0);
    const vec3 axis = kin_gi_direction(vec2(bits & 63u, bits >> 6u) / 31.5 - 1.0);
    const float c = dot(axis, normalize(normal.xyz * 2.0 - 1.0));
    const float c2 = c * c;
    // A broad lobe for sparse probe rays. Divide (1 + axis.outgoing)^8 by its cosine-weighted
    // hemisphere mean, i.e. its integral over the projected unit disk divided by pi. This keeps
    // the same reflected power at grazing incidence as well as head-on, even after axis packing.
    const float norm = 2431.0/128.0 + (2048.0/45.0)*c + c2*(1001.0/32.0 +
                       c2*(-1001.0/192.0 + c2*(77.0/160.0 - c2/128.0)));
    const float u = 1.0 - dot(axis, way);
    const float u4 = (u * u) * (u * u);
    return clamp(mean + sun.rgb * (u4 * u4 / norm - 1.0), 0.0, 65000.0);
}
