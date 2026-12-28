// Stock normal maps on native and WebGL2. Linear RGB mips hold the mean of the source unit
// vectors. Normalize only after filtering so the lost length still measures subpixel variation.
float kin_normal_variance = 0.0;
vec3 kin_filter_normal(vec3 texel, bool two_channel, float strength, vec3 n, float front,
                       vec2 uv, vec2 scale, vec3 world, vec4 tangent) {
    vec3 m = texel * 2.0 - 1.0;
    // Keep legacy two-channel RGBA uploads (blue zero) alongside explicitly known BC5.
    if (two_channel || texel.b == 0.0)
        m.z = sqrt(max(1.0 - dot(m.xy, m.xy), 0.0));
    // Ignore the quantization error of a single 8-bit normal.
    kin_normal_variance = max(0.0, 0.986 - dot(m, m)) * strength * strength;
    m.xy *= strength;
    vec2 du = dFdx(uv), dv = dFdy(uv);
    vec3 dx = dFdx(world), dy = dFdy(world);
    vec3 t = tangent.xyz - n * dot(n, tangent.xyz);
    vec3 b;
    if (abs(tangent.w) > 0.5 && dot(t, t) > 1e-16) {
        t = normalize(t);
        b = sign(tangent.w) * cross(front * n, t);
        t *= sign(scale.x);
        b *= sign(scale.y);
    } else {
        float det = du.x * dv.y - dv.x * du.y;
        if (abs(det) < 1e-20) return n;
        t = (dx * dv.y - dy * du.y) * sign(det);
        b = (dx * dv.x - dy * du.x) * sign(det);
        t -= n * dot(n, t);
        b -= n * dot(n, b);
        if (min(dot(t, t), dot(b, b)) < 1e-30) return n;
        t = normalize(t);
        b = normalize(b);
    }
    vec3 result = front * (t * m.x + b * m.y) + n * m.z;
    return dot(result, result) > 1e-12 ? normalize(result) : n;
}
