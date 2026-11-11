#version 460
#extension GL_EXT_ray_query : require
layout(local_size_x=8, local_size_y=8) in;
layout(set=0, binding=0) uniform accelerationStructureEXT scene;
layout(set=0, binding=1, rgba8) uniform writeonly image2D output_image;
layout(set=0, binding=2) uniform sampler2D depth_image;
layout(set=0, binding=3) uniform sampler2D normal_image;
vec3 decode_normal(vec2 e) {
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    n.xy += vec2(n.x >= 0.0 ? -1.0 : 1.0, n.y >= 0.0 ? -1.0 : 1.0) * max(-n.z, 0.0);
    return normalize(n);
}
void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent = imageSize(output_image);
    if (any(greaterThanEqual(pixel, extent))) return;
    vec2 p = (vec2(pixel) + 0.5) / vec2(extent) * 2.0 - 1.0;
    float depth = texelFetch(depth_image, pixel, 0).r;
    if (depth == 0.0) { imageStore(output_image, pixel, vec4(0,0,1,1)); return; }
    vec3 normal = decode_normal(texelFetch(normal_image, pixel, 0).rg);
    rayQueryEXT ray;
    rayQueryInitializeEXT(ray, scene, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsCullBackFacingTrianglesEXT,
                         255, vec3(p, -2.0 * depth), 0.001, normal, 2.0);
    while (rayQueryProceedEXT(ray)) {}
    bool hit = rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT;
    imageStore(output_image, pixel, hit ? vec4(1, 0, 0, 1) : vec4(0, 0, 1, 1));
}
