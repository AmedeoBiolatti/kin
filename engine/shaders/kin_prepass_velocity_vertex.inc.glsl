// The pre-pass when temporal anti-aliasing is on (docs/3d_plan.md, G2d):
// prepass.vert's placing and normal, and how far the point moved on the
// screen since the last frame. Each copy's matrix of the frame before is
// read from a buffer of its own, indexed as the instances are (the 128 B
// instance is not touched); the camera's two view-projections come in the
// uniforms, without the jitter. The position written is the jittered one,
// as the main pass draws it.
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV;
layout(location = 7) in vec4 aMrNormal;
layout(location = 8) out vec2 vMetalUv;
layout(location = 3) in vec4 aColor;

#include "kin_instance.inc.glsl"
// Last frame's model matrix of the copy at the same place in Instances. Its
// [0][3] (a zero in any placing) is 1 for a copy with no past: new, or
// matched to nothing believable. The indexed variant (prepass_velocity_indexed.vert: a retained table's copies, found
// through the visible ones' rows at binding 1) has them by the table's rows, after the indices.
#ifdef KIN_INDEXED
#ifdef KIN_MORPH_PREVIOUS
#error "a retained table's copies are never morphed"
#endif
layout(std430, set = 0, binding = 2 + KIN_VS_SHIFT) readonly buffer Previous {
    mat4 previous[];
};
#else
layout(std430, set = 0, binding = 1 + KIN_VS_SHIFT) readonly buffer Previous {
    mat4 previous[];
};
#endif
#ifdef KIN_MORPH_PREVIOUS
// A mesh with morph targets (prepass_velocity_morph.vert): its vertices as they were drawn the frame before (GpuMeshVertex,
// 15 words each; the position first), so that a change of shape moves the pixels as the copy's own motion does.
layout(std430, set = 0, binding = 2 + KIN_VS_SHIFT) readonly buffer PreviousVertices {
    uint previous_vertices[];
};
vec3 kin_previous_position() {
    const uint at = uint(gl_VertexIndex) * 15u;
    return vec3(uintBitsToFloat(previous_vertices[at]), uintBitsToFloat(previous_vertices[at + 1u]),
                uintBitsToFloat(previous_vertices[at + 2u]));
}
#endif

layout(set = 1, binding = 0) uniform Draw {
    mat4 view_projection; // jittered: where the pixel is drawn
    uvec4 first;          // x: this draw's first instance
    vec4 clip; // Camera3D::clip_plane: drawn where dot(xyz, world) + w >= 0 (0, 0, 0, 1: everywhere)
    mat4 current;         // without the jitter, this frame's camera
    mat4 prior;           // and the last frame's (the order of mesh_velocity.vert's block)
}
draw;

// The same position as the pre-pass's and the main pass's, to the bit (the main pass starts from the pre-pass's depth).
invariant gl_Position;

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec2 vUV;
layout(location = 2) out float vAlpha;
layout(location = 3) out vec3 vCurrent;  // clip x, y, w this frame
layout(location = 4) out vec3 vPrevious; // and the last
layout(location = 5) flat out float vFresh;
layout(location = 6) out vec3 vWorld;
layout(location = 7) out vec3 vOldInCurrent;

void main() {
    const uint at = instance_at(draw.first.x + uint(gl_InstanceIndex));
    const Instance instance = instances[at];
    mat4 before = previous[at];
    vFresh = before[0][3];
    before[0][3] = 0.0;
    vec4 world = instance.model * vec4(aPos, 1.0);
#ifdef KIN_MORPH_PREVIOUS
    vec4 previous_world = before * vec4(kin_previous_position(), 1.0);
#else
    vec4 previous_world = before * vec4(aPos, 1.0);
#endif
#ifdef KIN_SURFACE_VERTEX
    // A surface's World Position Offset (kin_surface_vertex.inc.glsl): now, and at the frame before's time.
    const vec4 colour = instance.color * vec4(decode(aColor.rgb), aColor.a);
    world.xyz = kin_vertex_offset(world.xyz, kin_outward(instance) * aNormal,
                                  aUV, colour, kin_vs.time.x, instance.model);
    previous_world.xyz =
        kin_vertex_offset(previous_world.xyz, mat3(before) * aNormal, aUV, colour, kin_vs.time.y, before);
#endif
    vWorld = world.xyz;
    gl_Position = draw.view_projection * world;
    gl_ClipDistance[0] = kin_clip_distance(draw.clip, world.xyz, instance.normal1.w, draw.first.z, instance.normal0.w);
    vCurrent = (draw.current * world).xyw;
    vPrevious = (draw.prior * previous_world).xyw;
    vOldInCurrent = (draw.current * previous_world).xyw;
    vNormal = mat3(instance.normal0.xyz, instance.normal1.xyz, instance.normal2.xyz) * aNormal;
    vUV = aUV;
    vMetalUv = aUV + aMrNormal.xy;
    vAlpha = instance.color.a * aColor.a;
}
