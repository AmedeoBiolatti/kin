#version 450 core
// mesh_material_opaque.frag with the velocity in a second output (temporal anti-aliasing with no pre-pass).
#define KIN_OPAQUE_DEPTH
#define KIN_DRAW_MATERIALS
#define KIN_VELOCITY
#include "kin_mesh_fragment.inc.glsl"
