// What the decals' fragment shaders share (decal.frag, decal_cover.frag).

// As kin_depth.inc.glsl's: the pre-pass's normal (its velocity variant marks independent motion with y + 4).
vec3 decal_normal(vec2 e) {
    if (e.y > 2.0)
        e.y -= 4.0;
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(n);
}
