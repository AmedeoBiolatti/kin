// The scene and lights that rays from the view read: reflections and near light (NativeRayReflections).
#extension GL_EXT_ray_query : require
#ifdef KIN_PROBE_MAPS
#extension GL_EXT_nonuniform_qualifier : require
#endif
#define KIN_REFLECTIONS
#define COUNT(field)
#include "kin_portal_ray.inc.glsl"
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;
layout(std430, set = 0, binding = 1) buffer Reflection {
    uint result[];
};
// These slots hold the probe list and optional counters in GI dispatches.
layout(std430, set = 0, binding = 2) readonly buffer KinAreaLtc { vec4 kin_area_ltc[]; };
layout(std430, set = 0, binding = 9) readonly buffer KinAreaShading { vec4 kin_area_shading[]; };
layout(set = 0, binding = 3) uniform sampler2D uDepth;
layout(set = 0, binding = 7) uniform sampler2D uNormals;
layout(set = 0, binding = 8) uniform sampler2D uGuide;
layout(set = 0, binding = 11) uniform sampler3D atlases[3];
layout(set = 0, binding = 12) uniform sampler2DArray uEnvSpecular; // layer zero is the environment
layout(set = 0, binding = 13) uniform sampler2D uEnvIrradiance;
#define uGiIrradiance atlases[0]
#define uGiMoments atlases[1]
#define uGiProbes atlases[2]
#define KIN_GI_PROBES
#define KIN_GI_PAIR
#include "kin_gi.inc.glsl"
const float PI = 3.14159265359;
#include "kin_brdf.inc.glsl"
struct LocalProbes {
    vec4 probes; // xy: probe count and last specular level, z: exact area emitter count, w: SSR intensity
    vec4 probe[16 * 6];
};
struct Lamp {
    vec4 at, colour, axis, cone;
};
layout(std430, set = 0, binding = 6) readonly buffer Params {
    mat4 to_world;
    vec4 unproject_xy, unproject_zw, sizes; // pixel half-angle, sample number (0 for mirror), width, height
    uvec4 batch; // x: second bounce enabled, y: valid glossy history, z: lamp count, w: material count
    vec4 sun_direction, sun_colour, ambient, ground, tuning; // sun_colour.w: angular radius
    mat4 previous;
    vec4 fog;
    uint portal_count, pyramid_word;
    ivec2 prior_grid;
    vec4 fill_direction, fill_colour; // fill_colour.w: specular multiscattering
    vec4 environment; // intensity, last specular level (zero for hemisphere), XZ rotation
    KinGiProbes probes;
    Lamp lamps[32];
    KinRayPortal portals[8];
    LocalProbes local;
} params;
#define KIN_PROBE_FRAME params.local
#include "kin_reflection_probes.inc.glsl"
#undef KIN_PROBE_FRAME
#include "kin_depth.inc.glsl"
#define p params
float receiver_depth; // along the view, set before a trace: sizes a hit's footprint

int next_portal(vec3 origin, vec3 way, inout float limit) {
    int nearest = -1;
    for (uint i = 0u; i < p.portal_count; ++i) {
        float t;
        if (kin_portal_crossing(p.portals[i], origin, way, limit, t)) {
            nearest = int(i);
            limit = t;
        }
    }
    return nearest;
}

#include "ray_hit.inc.glsl"
