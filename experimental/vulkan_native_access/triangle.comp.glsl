#version 460
#extension GL_EXT_ray_query : require
layout(local_size_x=8, local_size_y=8) in;
layout(set=0, binding=0) uniform accelerationStructureEXT scene;
layout(set=0, binding=1, rgba8) uniform writeonly image2D output_image;
void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent = imageSize(output_image);
    if (any(greaterThanEqual(pixel, extent))) return;
    vec2 p = (vec2(pixel) + 0.5) / vec2(extent) * 2.0 - 1.0;
    rayQueryEXT ray;
    rayQueryInitializeEXT(ray, scene, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT,
                         255, vec3(p, -1), 0.001, vec3(0, 0, 1), 2.0);
    while (rayQueryProceedEXT(ray)) {}
    bool hit = rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT;
    imageStore(output_image, pixel, hit ? vec4(1, 0, 0, 1) : vec4(0, 0, 1, 1));
}
