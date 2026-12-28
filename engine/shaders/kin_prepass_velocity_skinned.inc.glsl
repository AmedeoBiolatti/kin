// prepass_velocity.vert for a skinned copy: the vertex posed by its joints now and by its joints of the frame before
// (binding 4 and 5, matched to the copy as its model matrix is), each placed by its own model matrix and camera.
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV;
layout(location = 7) in vec4 aMrNormal;
layout(location = 8) out vec2 vMetalUv;
layout(location = 3) in vec4 aColor;

#include "kin_instance.inc.glsl"
// Last frame's model matrix of the copy at the same place in Instances (its [0][3] is 1 for a copy with no past).
layout(std430, set = 0, binding = 1) readonly buffer Previous {
    mat4 previous[];
};

#define KIN_SKIN_BINDING 2
#define KIN_SKIN_PREVIOUS
#include "kin_skin.inc.glsl"
#ifdef KIN_MORPH_PREVIOUS
// A skinned mesh with morph targets: its vertices as drawn the frame before (15 words each), after the skin's buffers.
layout(std430, set = 0, binding = 6) readonly buffer PreviousVertices {
    uint previous_vertices[];
};
#endif

layout(set = 1, binding = 0) uniform Draw {
    mat4 view_projection; // jittered: where the pixel is drawn
    uvec4 first;          // x: this draw's first instance
    vec4 clip; // Camera3D::clip_plane: drawn where dot(xyz, world) + w >= 0 (0, 0, 0, 1: everywhere)
    mat4 current;         // without the jitter, this frame's camera
    mat4 prior;           // and the last frame's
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
    const uint at = draw.first.x + uint(gl_InstanceIndex);
    const Instance instance = instances[at];
    mat4 before = previous[at];
    vFresh = before[0][3];
    before[0][3] = 0.0;
    const mat4 skin = skin_matrix(at);
    const vec4 world = instance.model * (skin * vec4(aPos, 1.0));
    vWorld = world.xyz;
    gl_Position = draw.view_projection * world;
    gl_ClipDistance[0] = kin_clip_distance(draw.clip, world.xyz, instance.normal1.w, draw.first.z, instance.normal0.w);
    vCurrent = (draw.current * world).xyw;
#ifdef KIN_MORPH_PREVIOUS
    const uint was = uint(gl_VertexIndex) * 15u;
    const vec3 old_position = vec3(uintBitsToFloat(previous_vertices[was]), uintBitsToFloat(previous_vertices[was + 1u]),
                                   uintBitsToFloat(previous_vertices[was + 2u]));
    const vec4 previous_world = before * (skin_matrix_previous(at, skin) * vec4(old_position, 1.0));
#else
    const vec4 previous_world = before * (skin_matrix_previous(at, skin) * vec4(aPos, 1.0));
#endif
    vPrevious = (draw.prior * previous_world).xyw;
    vOldInCurrent = (draw.current * previous_world).xyw;
    vNormal = mat3(instance.normal0.xyz, instance.normal1.xyz, instance.normal2.xyz) * normalize(mat3(skin) * aNormal);
    vUV = aUV;
    vMetalUv = aUV + aMrNormal.xy;
    vAlpha = instance.color.a * aColor.a;
}
