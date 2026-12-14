#version 450 core
// The picture the next frame's screen-space reflections read (Scene3D::ssr, kin_ssr_reflection): the frame's lit
// picture at half the view's size, then each level half the one before, in the reflections' buffer after the trace's
// texels (two words a texel: red and green, blue and view depth, as halves). Level 0 from the linear picture,
// decoding sRGB where the view's output is encoded. Each level after averages four texels from the one before. The main
// pass reads a level by how wide a surface's reflection lobe is where it meets what it reflects: a rough or far
// reflection reads a blurred one.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D uSource; // the frame's picture (level 0 only)
layout(set = 0, binding = 1) uniform sampler2D uDepth;  // the pre-pass's reverse Z
layout(std430, set = 1, binding = 0) buffer Pyramid {
    uint words[];
};
layout(set = 2, binding = 0) uniform Params {
    vec4 size;  // xy: this level's size, zw: the level before's
    vec4 where; // x: this level's first word, y: the level before's, z: 1 for level 0 (from the picture), w: 1 to decode
    vec4 share; // xy: the part of the picture the render filled (View3D::set_render_size), from its top-left; z: 1 when
                // it is compressed (ViewOptions3D::compress: x / (1 + x)), taken back
                // w: filter the current ray hits instead, storing receiver depth in the spare half
    vec4 unproject_zw;
} params;

vec3 decode_srgb(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

vec4 before(ivec2 q) {
    const ivec2 size = ivec2(params.size.zw);
    q = clamp(q, ivec2(0), size - 1);
    const uint index = uint(q.y * size.x + q.x);
    if (params.share.w > 0.5 && params.where.z > 0.5) {
        const uint i = index * 3u;
        const vec2 hit = unpackHalf2x16(words[i + 1u]);
        return hit.y > 0.0 ? vec4(unpackHalf2x16(words[i]), hit.x, uintBitsToFloat(words[i + 2u])) : vec4(0.0);
    }
    const uint at = uint(params.where.y) + index * 2u;
    return vec4(unpackHalf2x16(words[at]), unpackHalf2x16(words[at + 1u]));
}

void main() {
    const ivec2 xy = ivec2(gl_GlobalInvocationID.xy);
    const ivec2 size = ivec2(params.size.xy);
    if (xy.x >= size.x || xy.y >= size.y) {
        return;
    }
    vec4 c = vec4(0.0);
    if (params.where.z > 0.5 && params.share.w < 0.5) {
        // Bilinear at the texel's centre: the picture's 2 x 2 under it, averaged.
        const vec2 uv = (vec2(xy) + 0.5) / vec2(size) * params.share.xy;
        c.rgb = textureLod(uSource, uv, 0.0).rgb;
        // Keep the nearest contributor at level zero. Averaging across a silhouette would invent a hit.
        const vec4 samples = textureGather(uDepth, uv, 0);
        const float z = max(max(samples.x, samples.y), max(samples.z, samples.w));
        const vec4 u = params.unproject_zw;
        if (z > 0.0)
            c.a = clamp(-(u.x * z + u.y) / (u.z * z + u.w), 0.0, 65504.0);
        if (params.where.w > 0.5)
            c.rgb = decode_srgb(c.rgb);
        if (params.share.z > 0.5)
            c.rgb = c.rgb / max(vec3(1.0) - c.rgb, vec3(1.0 / 64.0));
    } else {
        c = 0.25 * (before(xy * 2) + before(xy * 2 + ivec2(1, 0)) + before(xy * 2 + ivec2(0, 1)) +
                    before(xy * 2 + ivec2(1, 1)));
    }
    c = any(isnan(c)) || any(isinf(c)) ? vec4(0.0) : clamp(c, vec4(0.0), vec4(64.0, 64.0, 64.0, 65504.0));
    const uint at = uint(params.where.x) + uint(xy.y * size.x + xy.x) * 2u;
    words[at] = packHalf2x16(c.rg);
    words[at + 1u] = packHalf2x16(c.ba);
}
