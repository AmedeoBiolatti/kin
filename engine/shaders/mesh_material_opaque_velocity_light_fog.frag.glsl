#version 450 core
// mesh_material_opaque_light_fog.frag with the velocity in a second output (temporal anti-aliasing with no pre-pass).
#define KIN_OPAQUE_DEPTH
#define KIN_DRAW_MATERIALS
#define KIN_VELOCITY
#define KIN_FOG
#define KIN_LIGHTS
#define KIN_GI
#define KIN_LIGHT_GRID
#include "kin_mesh_fragment.inc.glsl"
