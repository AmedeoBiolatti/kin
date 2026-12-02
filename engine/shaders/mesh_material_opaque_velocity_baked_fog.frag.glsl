#version 450 core
// mesh_velocity_baked_fog.frag for merged draws (the materials' table), discard-free opaque.
#define KIN_OPAQUE_DEPTH
#define KIN_DRAW_MATERIALS
#define KIN_VELOCITY
#define KIN_LIGHTS
#define KIN_GI
#define KIN_LIGHT_GRID
#define KIN_BAKED
#define KIN_PROBE_COPIES
#define KIN_FOG
#include "kin_mesh_fragment.inc.glsl"
