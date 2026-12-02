#version 450 core
// mesh_material_velocity.vert for lightmapped copies: the rows' matrices of the frame before at binding 2, the bake's
// placements at binding 3.
#define KIN_VELOCITY
#define KIN_INDEXED
#define KIN_DRAW_MATERIALS
#define KIN_LIGHTMAP
#include "kin_mesh_vertex.inc.glsl"
