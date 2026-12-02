#version 450 core
// decal.frag with baked lighting (Scene3D::baked_lighting): its diffuse light is the bake's probes', which hold the
// Baked lights that are drawn nowhere (a decal has no lightmap's place of the surface under it).
#define KIN_BAKED
#include "kin_decal.inc.glsl"
