#version 460
#extension GL_EXT_ray_query : require
layout(local_size_x=8, local_size_y=8) in;
layout(set=0, binding=0) uniform accelerationStructureEXT scene;
layout(set=0, binding=1, rgba8) uniform writeonly image2D visibility_image;
layout(set=0, binding=2) uniform sampler2D depth_image;
layout(set=0, binding=3) uniform sampler2D normal_image;
layout(push_constant) uniform Shadow {
    mat4 inverse_view_projection;
    vec4 toward_distance;
    vec4 offset_min;
} shadow;
vec3 decode_normal(vec2 e) {
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    n.xy += vec2(n.x >= 0.0 ? -1.0 : 1.0, n.y >= 0.0 ? -1.0 : 1.0) * max(-n.z, 0.0);
    return normalize(n);
}
void main() {
    ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent = imageSize(visibility_image);
    if (any(greaterThanEqual(pixel, extent))) return;
    float depth = texelFetch(depth_image, pixel, 0).r;
    float visibility = 1.0; // background carries no receiver
    if (depth > 0.0) {
        vec2 uv = (vec2(pixel) + 0.5) / vec2(extent);
        vec4 world = shadow.inverse_view_projection * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
        vec3 normal = decode_normal(texelFetch(normal_image, pixel, 0).rg);
        vec3 toward = shadow.toward_distance.xyz;
        // Offset toward the ray's hemisphere, including the back of a two-sided receiver.
        if (dot(normal, toward) < 0.0) normal = -normal;
        vec3 origin = world.xyz / world.w + normal * shadow.offset_min.x;
        rayQueryEXT ray;
        rayQueryInitializeEXT(ray, scene,
            gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsCullBackFacingTrianglesEXT,
            255, origin, shadow.offset_min.y, toward, shadow.toward_distance.w);
        while (rayQueryProceedEXT(ray)) {}
        if (rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionNoneEXT) visibility = 0.0;
    }
    imageStore(visibility_image, pixel, vec4(vec3(visibility), 1.0));
}
