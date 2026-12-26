#version 450 core
// Draw on the stock view using its existing prepass, including when shading below display resolution.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;
layout(set = 2, binding = 0) uniform sampler2D camera;
layout(set = 2, binding = 1) uniform sampler2D depth;
layout(set = 2, binding = 2) uniform sampler2D normals;
layout(set = 3, binding = 0) uniform Settings { vec4 params; };

vec3 normalAt(ivec2 p) {
    vec2 e = texelFetch(normals, p, 0).rg;
    if (e.y > 2.0) e.y -= 4.0; // independent motion marker
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    n.xy += vec2(n.x >= 0.0 ? -1.0 : 1.0, n.y >= 0.0 ? -1.0 : 1.0) * max(-n.z, 0.0);
    return normalize(n);
}

void main() {
    colour = texture(camera, uv);
    ivec2 size = textureSize(depth, 0);
    ivec2 p = clamp(ivec2(uv * vec2(size)), ivec2(0), size - 1);
    float d = texelFetch(depth, p, 0).r;
    if (d == 0.0) return;
    const ivec2 offsets[4] = ivec2[4](ivec2(-1,0), ivec2(1,0), ivec2(0,-1), ivec2(0,1));
    vec3 n = normalAt(p);
    for (int i = 0; i < 4; ++i) {
        ivec2 q = clamp(p + offsets[i] * int(params.x), ivec2(0), size - 1);
        float z = texelFetch(depth, q, 0).r;
        if (abs(z - d) > max(z, d) * params.y || dot(n, normalAt(q)) < params.z) {
            colour.rgb *= 1.0 - params.w;
            break;
        }
    }
}
