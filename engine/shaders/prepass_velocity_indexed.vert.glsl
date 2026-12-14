#version 450 core
// prepass_velocity.vert for a retained table's copies (temporal anti-aliasing with retained instances): the rows of
// the visible ones at binding 1, each row's matrix of the frame before at binding 2.
#define KIN_INDEXED
#include "kin_prepass_velocity_vertex.inc.glsl"
