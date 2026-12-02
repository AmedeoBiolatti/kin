#version 450 core
// mesh_velocity_lightmap.vert for a retained table's copies: the visible rows at binding 1, the rows' matrices of the
// frame before at binding 2, the bake's placements at binding 3.
#define KIN_VELOCITY
#define KIN_LIGHTMAP
#define KIN_INDEXED
#include "kin_mesh_vertex.inc.glsl"
