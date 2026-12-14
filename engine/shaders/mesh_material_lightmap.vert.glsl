#version 450 core
// mesh_material.vert for lightmapped copies (Scene3D::baked_lighting): merged draws of a retained table's copies, the
// bake's placements at binding 2.
#define KIN_INDEXED
#define KIN_DRAW_MATERIALS
#define KIN_LIGHTMAP
#include "kin_mesh_vertex.inc.glsl"
