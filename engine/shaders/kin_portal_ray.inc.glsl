// The same front-facing, finite aperture for voxel probes and hardware reflections.
struct KinRayPortal {
    mat4 to_entry;
    mat4 through;
    vec4 opening;
};

bool kin_portal_crossing(KinRayPortal portal, vec3 at, vec3 way, float limit, out float distance) {
    vec3 o = (portal.to_entry * vec4(at, 1.0)).xyz;
    vec3 d = mat3(portal.to_entry) * way;
    if (o.z <= 1e-4 || d.z >= -1e-6) return false;
    distance = -o.z / d.z;
    return distance < limit && all(lessThan(abs(o.xy + d.xy * distance), portal.opening.xy));
}
