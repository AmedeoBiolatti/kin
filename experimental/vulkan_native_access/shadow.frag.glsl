#version 450 core
#define KIN_DIRECT_LIGHT ray_shadow_light
#include "kin_material.inc.glsl"
layout(set=2, binding=12) uniform sampler2D ray_visibility;
vec3 ray_shadow_light(Surface surface, KinLight light) {
    float visibility = light.visibility;
    if (light.kind == KIN_LIGHT_SUN && material.params.z > 0.5 && kin_param(0).x > 0.5) {
        visibility = texelFetch(ray_visibility, ivec2(gl_FragCoord.xy), 0).r;
    }
    return shade(surface, light.direction, light.irradiance * visibility);
}
void main() {
    vec4 base = kin_base_color();
    vec2 mr = kin_metallic_roughness();
    FragColor = kin_output(kin_lit(base.rgb, kin_normal(), mr.x, mr.y, kin_occlusion()) + kin_emissive(base.rgb), base.a);
}
