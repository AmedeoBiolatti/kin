// The first opening on the finite receiver-to-lamp segment owns that ray. A real lamp (link 0)
// needs a clear segment. A virtual lamp needs its own entry, approached from the front.
// Returns the fraction to that opening (1 for an ordinary path), or -1 if this path cannot contribute.
float kin_lamp_path(vec3 world, vec3 to, int link) {
    float nearest = 1.0;
    int hit = 0;
    for (int i = 0; i < int(KIN_LAMP_FRAME.portal_sun.x); ++i) {
        const vec4 plane = KIN_LAMP_FRAME.portal[i].plane;
        const float side = dot(plane, vec4(world, 1.0));
        const float along = dot(plane.xyz, to);
        if (abs(along) < 1e-6 || side * along >= 0.0) continue;
        const float t = -side / along;
        if (t >= nearest) continue;
        const vec4 at = vec4(world + t * to, 1.0);
        if (abs(dot(KIN_LAMP_FRAME.portal[i].x, at)) < KIN_LAMP_FRAME.portal[i].direction.w &&
            abs(dot(KIN_LAMP_FRAME.portal[i].y, at)) < KIN_LAMP_FRAME.portal[i].aperture.x) {
            hit = side > 1e-4 ? i + 1 : -1;
            nearest = t;
        }
    }
    return hit == link ? nearest : -1.0;
}

#undef KIN_LAMP_FRAME
