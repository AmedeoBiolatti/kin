#version 450 core
// Stock velocity pass with an extra, compact guide for tracing and denoising.
// Keep the cutout and velocity tests identical to the regular masked prepass.
#define KIN_GLOSSY_GUIDE
#include "kin_prepass_velocity_mask.inc.glsl"
