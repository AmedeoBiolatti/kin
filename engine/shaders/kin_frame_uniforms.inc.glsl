// Shared FrameUniforms ABI for material and shadowed particle fragments.
#ifndef KIN_FRAME_BINDING
#define KIN_FRAME_BINDING 0
#endif
const int MAX_LIGHTS = 16;
// The frame's, pushed once a pass.
#include "kin_portal_sun.inc.glsl"
layout(set = 3, binding = KIN_FRAME_BINDING) uniform Frame {
    vec4 sun_direction; // xyz: toward the sun, length 1; w: its disc's angular radius (radians)
    vec4 sun_color;     // linear
    vec4 ambient;       // linear: from above
    vec4 ground_ambient; // linear: from below (the same as ambient: even all round)
    vec4 fill_direction; // a second sun, without shadows
    vec4 fill_color;
    vec4 flags;         // x: encode to sRGB (a gamma target), y: decode the texture, z: shadows, w: point lights
    vec4 eye;           // xyz: the camera, in world space
    vec4 environment;   // x: intensity, y: the specular's last level, z: specular anti-aliasing (Scene3D::specular_aa),
                        // w: 1 with an environment (else the hemisphere)
    mat4 environment_matrix; // world to the environment's space
    mat4 shadow_matrix[4]; // world to the shadow map's clip space, a cascade each
    vec4 shadow;        // cascades, receiver-plane correction, texel (uv), tangent of the sun's angular radius
    vec4 cascade_bias[4]; // depth bias, normal offset (world units), zw: filter radii per unit depth (texels)
    vec4 cascade_end;   // the view depth where each cascade ends
    vec4 cascade_blend; // and where it starts to fade into the next
    vec4 cascade_forward; // xyz: the camera's forward, to measure view depth along
    vec4 occlusion;     // x: 1 with ambient occlusion, y: 1 with contact shadows, zw: 1 / the view's size
    vec4 lights[MAX_LIGHTS * 2]; // position.xyz and radius; colour.rgb (linear)
    vec4 gi;            // x: 1 when global illumination's probes light the scene (their light on the view, uGiLight),
                        // 2 with traced near light in it (near_light_resolve.comp), which replaces occlusion on it;
                        // y: 1 with area lights (uGiCoverage holds their light, gi_area.comp), z: their emitters
                        // (KinAreaShading), w: the probes' strength (the area lights' too)
    vec4 grid;          // x: 1 when the light grid lights this pass (KIN_LIGHT_GRID), y: a tile's side (pixels), z: the
                        // first slice's near depth, w: slices per unit of the log of depth
    vec4 grid_size;     // x, y: tiles across and down, z: slices, w: cells (where the lists start)
    vec4 time;          // x: Scene3D::time (seconds), for materials that move;
                        // y: 1 without Scene3D::specular_multiscatter; z: the surface channel drawn in place of
                        // the light (RenderDebugOptions3D::surface_channel: 0 none, a bake's)
                        // w: private stand-in bake, normal and ORM alpha carry the clear coat
    vec4 probes;        // x: the reflection probes this pass reads (Lights3D::reflection_probes), y: their last level
    // Six a probe (kin_probe_reflection): the boxes' world-to-local rows (xyz) with their centre (w); the influence
    // box's half extents and blend; the parallax box's half extents (0: none) and the intensity; where it was
    // captured and its layer of uEnvSpecular (negative: no diffuse light from it).
    vec4 probe[16 * 6];
    vec4 ssr;           // screen-space reflections (Scene3D::ssr): x: 1 when this pass reads them, yz: their grid's
                        // size (one trace per pixel), w: the roughness past which there are none
    vec4 ssr_pyramid;   // the previous frame's picture in their buffer (ssr_pyramid.comp): x: levels, y: the previous
                        // projection's [1][1], z: level 0's first word, w: its packed width and height
    mat4 ssr_previous;  // world to the previous frame's clip space (unjittered)
    vec4 portal_sun; // count, shadow texel (uv), sun shadow strength
    KinPortalSun portal[8];
    // Subsurface scattering's split of the light (kin_subsurface_keep): x 0 all of it; 1 the main pass (all but the
    // subsurface materials' scattered share, which the scattering pass puts back); 2 the subsurface pass (that share
    // alone, the fog's transmittance applied, its profile's number + 1 in alpha).
    vec4 subsurface;
    vec4 baked[2]; // the baked probes (Scene3D::baked_lighting): their grid's corner (xyz) and 1 with probes (w); its size
} frame;
