#pragma once

#include "gpu_geometry_batch.hpp"
#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace kin::gpu {

// mesh.vert's uniforms, a draw.
struct DrawUniforms {
    f32 view_projection[16];
    u32 first[4];                           // x: the draw's first instance
    f32 clip[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // Camera3D::clip_plane (the default keeps everything: the shadows')
};
static_assert(sizeof(DrawUniforms) == 96);
// A camera pass's clip plane into a draw's uniforms.
inline void put_clip(f32 (&clip)[4], const Camera3D& camera) {
    clip[0] = camera.clip_plane.x;
    clip[1] = camera.clip_plane.y;
    clip[2] = camera.clip_plane.z;
    clip[3] = camera.clip_plane.w;
}

// A camera pass's hidden copy into a draw's uniforms (the third of `first`: its pick id plus one, as the instances hold
// theirs; 0: none).
inline void put_hidden(u32 (&first)[4], const Camera3D& camera) {
    first[2] = camera.hidden_id ? camera.hidden_id + 1 : 0;
}
inline void put_hidden(u32 (&first)[4], const Scene3D* scene) {
    first[2] = scene && scene->camera.hidden_id ? scene->camera.hidden_id + 1 : 0;
    first[3] = scene && scene->debug.unwrap ? 1u : 0u; // (RenderDebugOptions3D::unwrap: kin_mesh_vertex)
}
inline void put_clip(f32 (&clip)[4], const Scene3D* scene) {
    if (scene) {
        put_clip(clip, scene->camera);
    }
}

// What a pass of mesh draws has bound, so that consecutive draws bind only what changed.
class DrawBinder {
public:
    explicit DrawBinder(SDL_GPURenderPass* pass) : _pass(pass) {}

    // Retained batches share pipelines but have independent instance buffers.
    // Rebind changed storage even when the pipeline stays put; the return value
    // still reports pipeline changes for the caller's fragment binding cache.
    bool bind_pipeline(SDL_GPUGraphicsPipeline* pipeline, SDL_GPUBuffer* const* storage, u32 count) {
        const bool changed = pipeline != _pipeline;
        if (changed) {
            SDL_BindGPUGraphicsPipeline(_pass, pipeline);
            _pipeline = pipeline;
        }
        if (changed || count != _storage_count || !std::equal(storage, storage + count, _storage.begin())) {
            SDL_BindGPUVertexStorageBuffers(_pass, 0, storage, count);
            std::copy_n(storage, count, _storage.begin());
            _storage_count = count;
        }
        return changed;
    }

    // Stock unskinned shadows always have exactly these two storage slots.
    // Keep the same binding state as the general recorder across mixed draws,
    // without constructing/comparing/copying variable-length buffer arrays.
    void bind_shadow(SDL_GPUGraphicsPipeline* pipeline, SDL_GPUBuffer* instances, SDL_GPUBuffer* lists,
                     const GpuMesh3D* mesh, bool compact) {
        const bool changed = pipeline != _pipeline;
        if (changed) {
            SDL_BindGPUGraphicsPipeline(_pass, pipeline);
            _pipeline = pipeline;
        }
        if (changed || _storage_count != 2 || _storage[0] != instances || _storage[1] != lists) {
            _storage[0] = instances;
            _storage[1] = lists;
            _storage_count = 2;
            SDL_BindGPUVertexStorageBuffers(_pass, 0, _storage.data(), 2);
        }
        bind_mesh(mesh, nullptr, compact);
    }

    // The mesh's vertices and, unless `indices` is given (a clustered mesh's compacted ones), its own indices.
    void bind_mesh(const GpuMesh3D* mesh, SDL_GPUBuffer* indices = nullptr, bool compact = false) {
        // Shadow topology shares the same pages where possible. Its vertex
        // allocations are padded to whole GpuMeshVertex elements so later full
        // meshes retain their original alignment; its own stride is Vec3f.
        // Pool allocations contain whole GpuMeshVertex/u32 elements. Keep the page bound at zero and
        // address a mesh with base_vertex/first_index, including its LOD index ranges. Skins and
        // clustered meshes have dedicated vertices (zero offset); compacted indices start at zero.
        const u32 vertex_offset = 0u;
        SDL_GPUBuffer* vertex_buffer = compact ? mesh->shadow_vertex_buffer() : mesh->vertices;
        SDL_GPUBuffer* index_buffer = compact ? mesh->shadow_index_buffer() : indices ? indices : mesh->indices;
        const u32 index_offset = 0u;
        if (vertex_buffer != _vertices) {
            const SDL_GPUBufferBinding vertices{vertex_buffer, vertex_offset};
            SDL_BindGPUVertexBuffers(_pass, 0, &vertices, 1);
            _vertices = vertex_buffer;
        }
        if (index_buffer != _indices) {
            const SDL_GPUBufferBinding binding{index_buffer, index_offset};
            SDL_BindGPUIndexBuffer(_pass, &binding, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            _indices = index_buffer;
        }
        _first_index = compact    ? mesh->shadow_allocation.indices.offset / sizeof(u32)
                       : !indices ? mesh->index_offset / sizeof(u32)
                                  : 0u;
        _base_vertex = compact ? static_cast<i32>(mesh->shadow_allocation.vertices.offset / sizeof(Vec3f))
                               : static_cast<i32>(mesh->vertex_offset / sizeof(GpuMeshVertex));
    }

    void draw(u32 indices, u32 instances, u32 first_index, u32 first_instance = 0) const {
        SDL_DrawGPUIndexedPrimitives(_pass, indices, instances, first_index + _first_index, _base_vertex,
                                     first_instance);
    }

    // A skinned mesh's skin stream, the second vertex buffer (after bind_mesh; the pipeline is a skinned one).
    void bind_skin(const GpuMesh3D* mesh) {
        if (mesh == _skin_mesh) {
            return;
        }
        const SDL_GPUBufferBinding skin{mesh->skin, 0};
        SDL_BindGPUVertexBuffers(_pass, 1, &skin, 1);
        _skin_mesh = mesh;
        _lightmap_uv = nullptr;
    }

    // A lightmapped mesh's lightmap UVs, the second vertex buffer (after bind_mesh; the pipeline is a lightmapped one).
    void bind_lightmap_uv(const GpuMesh3D* mesh) {
        if (mesh->lightmap_uv == _lightmap_uv) {
            return;
        }
        const SDL_GPUBufferBinding uv{mesh->lightmap_uv, 0};
        SDL_BindGPUVertexBuffers(_pass, 1, &uv, 1);
        _lightmap_uv = mesh->lightmap_uv;
        _skin_mesh = nullptr;
    }

    // Forget what is bound: something else (the sky pass) bound its own pipeline, in the same render pass.
    void reset() {
        _pipeline = nullptr;
        _skin_mesh = nullptr;
        _lightmap_uv = nullptr;
        _vertices = nullptr;
        _indices = nullptr;
    }

private:
    SDL_GPURenderPass* _pass;
    SDL_GPUGraphicsPipeline* _pipeline = nullptr;
    std::array<SDL_GPUBuffer*, 7> _storage{}; // largest vertex storage layout: skinned velocity with morph targets
    u32 _storage_count = 0;
    const GpuMesh3D* _skin_mesh = nullptr;
    const SDL_GPUBuffer* _lightmap_uv = nullptr;
    SDL_GPUBuffer* _vertices = nullptr;
    const SDL_GPUBuffer* _indices = nullptr;
    u32 _first_index = 0;
    i32 _base_vertex = 0;
};

// The indirect draws of `ref`'s copies in view `view` of the GPU cut: one multi-draw over its run of arguments; a copy
// that nothing draws there has a count of 0. The copy's slot is the argument's first instance.
template <typename Uniforms>
void GpuRenderer3D::draw_cluster_indirect(const DrawRef& ref, SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass,
                                          Uniforms& u, u32 view, u32 set) const {
    if (ref.job_count == 0) {
        return;
    }
    u.first[0] = 0;
    u.first[1] = 0;
    SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
    SDL_DrawGPUIndexedPrimitivesIndirect(pass, _gcb[set].args->handle(), (view * _gc.jobs + ref.job_first) * 20u,
                                         ref.job_count);
}

} // namespace kin::gpu
