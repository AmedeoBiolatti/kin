#version 450 core
// mesh_material.vert with the velocity (temporal anti-aliasing with no pre-pass): the rows' matrices of the frame
// before at binding 2.
#define KIN_VELOCITY
#define KIN_INDEXED
#define KIN_DRAW_MATERIALS
#include "kin_mesh_vertex.inc.glsl"
