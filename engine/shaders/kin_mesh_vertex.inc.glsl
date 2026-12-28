// kin's 3D mesh vertex shader, shared by mesh.vert and mesh_velocity.vert (which defines KIN_VELOCITY first).
// kin's 3D meshes (kin/render3d): one draw is many instances of a mesh, each
// placed by its own matrix, read from a storage buffer.
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV;
layout(location = 3) in vec4 aColor; // sRGB

layout(location = 6) in vec4 aTangent;
layout(location = 7) in vec4 aMrNormal;
layout(location = 8) in vec4 aAoEmission;
layout(location = 13) out vec4 vTangent;
layout(location = 14) out vec4 vMrNormal;
layout(location = 15) out vec4 vAoEmission;

#include "kin_instance.inc.glsl"

#if defined(KIN_SKIN) && defined(KIN_INDEXED)
#error "skinned copies are never in a retained table"
#endif
#ifdef KIN_SKIN
// The skinned variants (mesh_skinned.vert, mesh_skinned_velocity.vert): the joints' matrices and each copy's first one
// follow the instances (binding 1 and 2). The velocity variant also has the Previous buffer at 1, so they start at 2,
// and the joints of the frame before and where each copy's start in them follow (4 and 5).
#ifdef KIN_VELOCITY
#define KIN_SKIN_BINDING 2
#define KIN_SKIN_PREVIOUS
#else
#define KIN_SKIN_BINDING 1
#endif
#include "kin_skin.inc.glsl"
#endif

#ifdef KIN_VELOCITY
// The velocity variant (mesh_velocity.vert): the same block with the two camera matrices after it, so a draw that
// pushes the longer block to a pipeline with the plain mesh.vert (a custom shader's) is read right by both.
// Each copy's matrix of the frame before is in a buffer of its own, indexed as the instances are; its [0][3]
// (a zero in any placing) is 1 for a copy with no past: new, or matched to nothing believable. The indexed velocity
// variants (a retained table's copies: mesh_velocity_indexed.vert, mesh_material_velocity.vert) have it by the table's
// rows, after the visible rows' indices.
#ifdef KIN_INDEXED
layout(std430, set = 0, binding = 2 + KIN_VS_SHIFT) readonly buffer Previous {
    mat4 previous[];
};
#else
layout(std430, set = 0, binding = 1 + KIN_VS_SHIFT) readonly buffer Previous {
    mat4 previous[];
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
layout(location = 5) out vec3 vCurrent;  // clip x, y, w this frame
layout(location = 6) out vec3 vPrevious; // and the last
layout(location = 7) flat out float vFresh;
layout(location = 8) out vec3 vOldInCurrent;
#else
layout(set = 1, binding = 0) uniform Draw {
    mat4 view_projection;
    uvec4 first; // x: this draw's first instance
    vec4 clip; // Camera3D::clip_plane: drawn where dot(xyz, world) + w >= 0 (0, 0, 0, 1: everywhere)
}
draw;
#endif

// The same position as the pre-pass's and the main pass's, to the bit (the main pass starts from the pre-pass's depth).
invariant gl_Position;

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec4 vColor;
layout(location = 2) out vec2 vUV;
layout(location = 3) out vec3 vWorld;
layout(location = 4) flat out uint vId; // the copy's pick id, plus one (0: none)
// Share the two flat values to keep the full velocity + lightmap variant within 16 locations.
layout(location = 10) flat out vec4 vObjectLayer; // world origin (xyz), lightmap layer or probe row (w)
layout(location = 11) out vec3 vLocal; // the point in the copy's own space (a surface's kin_local_position())
#ifdef KIN_DRAW_MATERIALS
layout(location = 9) flat out uint vMaterial;
#endif
#ifdef KIN_LIGHTMAP
// Lightmapped copies (mesh_lightmap*.vert; Scene3D::baked_lighting): the mesh's lightmap UVs (MeshData3D::lightmap_uv),
// a second vertex stream, and the baked lighting's placements after the instances (and the velocity variant's
// Previous, or the indexed one's visible instances): two vec4 each, the scale (xy) and offset (zw) onto the page, then the page's layer. A
// copy's is normal2.w's bits (MeshInstance3D::lightmap): its placement plus one, 0 none.
layout(location = 4) in vec2 aLightmapUV;
#if defined(KIN_VELOCITY) && defined(KIN_INDEXED)
layout(std430, set = 0, binding = 3 + KIN_VS_SHIFT) readonly buffer KinLightmaps { vec4 kin_lightmaps[]; };
#elif defined(KIN_VELOCITY) || defined(KIN_INDEXED)
layout(std430, set = 0, binding = 2 + KIN_VS_SHIFT) readonly buffer KinLightmaps { vec4 kin_lightmaps[]; };
#else
layout(std430, set = 0, binding = 1 + KIN_VS_SHIFT) readonly buffer KinLightmaps { vec4 kin_lightmaps[]; };
#endif
#endif
// The copy's place on its lightmap (baked lighting): written by every variant, none (layer -1) but the lightmapped
// ones', so that any fragment shader reading the bake (custom ones too) meets them.
layout(location = 12) out vec2 vLightmapUV;

#include "kin_srgb.inc.glsl"

void main() {
    // gl_InstanceIndex counts from 0: SDL_GPU's first_instance is left at 0
    // (backends disagree whether it adds to it), so the draw says where it starts.
    // The one exception is the GPU cut's indirect draws (cluster_args.comp), whose
    // arguments carry the copy's slot as the first instance with first.x 0: that
    // relies on the instance index including it, which Vulkan and Metal do and
    // Direct3D 12 does not, so the renderer keeps the cut on the CPU there.
    const uint at = instance_at(draw.first.x + uint(gl_InstanceIndex));
    Instance instance = instances[at];
#ifdef KIN_DRAW_MATERIALS
    vMaterial = at;
#endif
#ifdef KIN_SKIN
    // The vertex posed by its joints, in the model's space; the copy's transform places that.
    const mat4 skin = skin_matrix(instance_at(draw.first.x + uint(gl_InstanceIndex)));
    const vec4 local = skin * vec4(aPos, 1.0);
#else
    const vec4 local = vec4(aPos, 1.0);
#endif
    vLocal = local.xyz;
    vec4 world = instance.model * local;
#ifdef KIN_SURFACE_VERTEX
    // A surface's World Position Offset (kin_surface_vertex.inc.glsl), at this frame's time.
    world.xyz = kin_vertex_offset(world.xyz, kin_outward(instance) * aNormal,
                                  aUV, instance.color * vec4(decode(aColor.rgb), aColor.a), kin_vs.time.x,
                                  instance.model);
#endif
    vWorld = world.xyz;
    gl_Position = draw.view_projection * world;
    gl_ClipDistance[0] = kin_clip_distance(draw.clip, world.xyz, instance.normal1.w, draw.first.z, instance.normal0.w);
    if (draw.first.w == 1u) {
        // A bake (RenderDebugOptions3D::unwrap): over the UV square, shaded where it is; the surface's own UVs ride in
        // the colour, 16 bits each over 0 to 1 (the material's uv_scale and uv_offset span them: write_scene_snapshot).
        gl_Position = vec4(aUV.x * 2.0 - 1.0, 1.0 - aUV.y * 2.0, 0.5, 1.0);
        gl_ClipDistance[0] = 1.0;
    }
#ifdef KIN_SKIN
    vNormal = mat3(instance.normal0.xyz, instance.normal1.xyz, instance.normal2.xyz) * normalize(mat3(skin) * aNormal);
#else
    vNormal = mat3(instance.normal0.xyz, instance.normal1.xyz, instance.normal2.xyz) * aNormal;
#endif
    vColor = instance.color * vec4(decode(aColor.rgb), aColor.a);
    vUV = aUV;
    vMrNormal = aMrNormal;
    vAoEmission = aAoEmission;
    mat3 directions = mat3(instance.model);
#ifdef KIN_SKIN
    directions *= mat3(skin);
#endif
    // Match the cofactor normal's orientation. The fragment turns the entire frame on back faces.
    vTangent = vec4(sign(determinant(mat3(instance.model))) * (directions * aTangent.xyz), aTangent.w);
#ifdef KIN_SKIN
    vTangent.w *= sign(determinant(mat3(skin)));
#endif
    if (draw.first.w == 1u) {
        const vec4 bytes = floor(aColor * 255.0 + 0.5);
        vUV = vec2(bytes.x + bytes.y * 256.0, bytes.z + bytes.w * 256.0) / 65535.0;
        vColor = instance.color;
    }
    vId = floatBitsToUint(instance.normal0.w);
    vLightmapUV = vec2(0.0);
    // No lightmap: -2 minus the copy's row in its instances (the stock baked variants find its probes' light there,
    // probe_copies.comp's; every other reader takes any negative layer for none).
    vObjectLayer = vec4(instance.model[3].xyz, -2.0 - float(at));
#ifdef KIN_LIGHTMAP
    const uint placed = floatBitsToUint(instance.normal2.w);
    if (placed != 0u && 2u * placed <= uint(kin_lightmaps.length())) {
        const vec4 at = kin_lightmaps[2u * (placed - 1u)];
        vLightmapUV = aLightmapUV * at.xy + at.zw;
        vObjectLayer.w = kin_lightmaps[2u * placed - 1u].x;
    }
#endif
#ifdef KIN_VELOCITY
#ifdef KIN_SKIN
    // The copy's model matrix of the frame before times its pose of the frame before (the same expressions as
    // prepass_velocity_skinned.vert's). A copy with no past pose is posed as now (camera-only motion); one with no past
    // at all is fresh, as a plain copy is.
    mat4 before = previous[at];
    vFresh = before[0][3];
    before[0][3] = 0.0;
    vCurrent = (draw.current * world).xyw;
    const vec4 previous_world = before * (skin_matrix_previous(at, skin) * vec4(aPos, 1.0));
    vPrevious = (draw.prior * previous_world).xyw;
    vOldInCurrent = (draw.current * previous_world).xyw;
#else
    // The same expressions as prepass_velocity.vert's, so the velocity is the pre-pass's to the last bit.
    mat4 before = previous[at];
    vFresh = before[0][3];
    before[0][3] = 0.0;
    vCurrent = (draw.current * world).xyw;
    vec4 previous_world = before * vec4(aPos, 1.0);
#ifdef KIN_SURFACE_VERTEX
    previous_world.xyz = kin_vertex_offset(previous_world.xyz, mat3(before) * aNormal, aUV,
                                           instance.color * vec4(decode(aColor.rgb), aColor.a), kin_vs.time.y, before);
#endif
    vPrevious = (draw.prior * previous_world).xyw;
    vOldInCurrent = (draw.current * previous_world).xyw;
#endif
#endif
}
