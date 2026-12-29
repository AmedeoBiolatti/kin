#include "gpu_device.hpp"
#include "gpu_geometry_batch.hpp"
#include "gpu_half.hpp"
#include "gpu_memory.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_shadow_mesh.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <limits>
#include <meshoptimizer.h>
#include <stdexcept>
#include <string>
#include <utility>

namespace kin::gpu {

GpuClusterChunk::~GpuClusterChunk() {
    if (device && *device) {
        for (SDL_GPUBuffer* buffer : {indices, table}) {
            if (buffer) {
                tracked_release_buffer(*device, buffer);
            }
        }
    }
}

GpuMesh3D::~GpuMesh3D() {
    if (buffer_pool) {
        buffer_pool->retire(std::move(allocation));
        if (shadow_allocation)
            buffer_pool->retire(std::move(shadow_allocation));
    }
    if (device && *device) {
        for (SDL_GPUBuffer* buffer : {buffer_pool ? nullptr : vertices, skin, lightmap_uv,
                                      chunk || buffer_pool ? nullptr : indices, previous}) {
            if (buffer) {
                tracked_release_buffer(*device, buffer); // freed once the GPU is done with it
            }
        }
    }
}

std::shared_ptr<GpuClusterChunk> GpuRenderer3D::allocate_cluster_range(u32 indices, u32 clusters, u32& index_first,
                                                                       u32& table_first) {
    // Chunks no mesh uses go first.
    std::erase_if(_chunks, [](const std::shared_ptr<GpuClusterChunk>& chunk) { return chunk.use_count() == 1; });
    for (const std::shared_ptr<GpuClusterChunk>& chunk : _chunks) {
        if (static_cast<u64>(chunk->index_used) + indices <= chunk->index_capacity &&
            static_cast<u64>(chunk->table_used) + clusters <= chunk->table_capacity) {
            index_first = chunk->index_used;
            table_first = chunk->table_used;
            chunk->index_used += indices;
            chunk->table_used += clusters;
            return chunk;
        }
    }
    // A new chunk: 16 MB of indices and 16 thousand clusters, or what the mesh needs.
    constexpr u32 default_indices = 4u * 1024u * 1024u, default_clusters = 16384;
    auto chunk = std::make_shared<GpuClusterChunk>(_device->shared());
    chunk->index_capacity = std::max(default_indices, indices);
    chunk->table_capacity = std::max(default_clusters, clusters);
    chunk->id = _next_chunk_id++;
    const SDL_GPUBufferCreateInfo index_info{
        .usage = SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ,
        .size = static_cast<u32>(static_cast<u64>(chunk->index_capacity) * sizeof(u32)),
        .props = 0};
    const SDL_GPUBufferCreateInfo table_info{
        .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ,
        .size = static_cast<u32>(static_cast<u64>(chunk->table_capacity) * sizeof(GpuCluster)),
        .props = 0};
    chunk->indices = tracked_create_buffer(_device->handle(), &index_info);
    chunk->table = tracked_create_buffer(_device->handle(), &table_info);
    if (!chunk->indices || !chunk->table) {
        throw std::runtime_error(std::string{"SDL_CreateGPUBuffer failed: "} + SDL_GetError());
    }
    _device->poison_buffer(chunk->indices, index_info.size); // KIN_POISON_BUFFERS: a debug aid
    _device->poison_buffer(chunk->table, table_info.size);
    index_first = 0;
    table_first = 0;
    chunk->index_used = indices;
    chunk->table_used = clusters;
    _chunks.push_back(chunk);
    return chunk;
}

static_assert(sizeof(GpuMeshVertex) == 15 * sizeof(u32) && offsetof(GpuMeshVertex, ao_emission) == 13 * sizeof(u32),
              "morph_blend and GI voxelization read packed vertex words");

static GpuMeshVertex pack_vertex(const MeshVertex3D& v) {
    const auto snorm = [](f32 x) { return static_cast<i16>(meshopt_quantizeSnorm(x, 16)); };
    return {v.position.x,
            v.position.y,
            v.position.z,
            v.normal.x,
            v.normal.y,
            v.normal.z,
            v.uv.x,
            v.uv.y,
            v.color.r,
            v.color.g,
            v.color.b,
            v.color.a,
            {snorm(v.tangent.x), snorm(v.tangent.y), snorm(v.tangent.z), snorm(v.tangent.w)},
            {to_half(v.metallic_roughness_uv_delta.x), to_half(v.metallic_roughness_uv_delta.y),
             to_half(v.normal_uv_delta.x), to_half(v.normal_uv_delta.y)},
            {to_half(v.occlusion_uv_delta.x), to_half(v.occlusion_uv_delta.y), to_half(v.emissive_uv_delta.x),
             to_half(v.emissive_uv_delta.y)}};
}

bool GpuRenderer3D::set_morph_weights(IMeshBackend3D& base, std::span<const f32> weights) {
    auto* mesh = dynamic_cast<GpuMesh3D*>(&base);
    if (!mesh || !mesh->morph || !_morph_pipeline || weights.size() != mesh->morph->targets ||
        weights.size() > max_morph_targets)
        return false;
    struct {
        u32 counts[4];
        f32 weights[max_morph_targets];
    } u{};
    static_assert(sizeof(u) == 16 + 4 * max_morph_targets);
    u.counts[0] = mesh->morph->vertices;
    u.counts[1] = static_cast<u32>(weights.size());
    u.counts[2] = mesh->morph->normals ? 1u : 0u;
    std::copy(weights.begin(), weights.end(), u.weights);
    // Into this frame's commands, after the uploads made so far (the mesh's own, when it is new); cycled, so a frame
    // still drawing the old vertices keeps them.
    _owner->ensure_frame();
    _owner->flush_to_frame();
    SDL_GPUCommandBuffer* commands = _owner->_frame->command_buffer();
    // The shape the frame before drew, for the velocity pre-pass: kept by this frame's first blend only.
    if (mesh->previous && mesh->blended_frame != _owner->_frame_serial) {
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            const SDL_GPUBufferLocation from{.buffer = mesh->vertices, .offset = 0};
            const SDL_GPUBufferLocation to{.buffer = mesh->previous, .offset = 0};
            SDL_CopyGPUBufferToBuffer(copy, &from, &to, mesh->vertex_count * static_cast<u32>(sizeof(GpuMeshVertex)),
                                      true);
            SDL_EndGPUCopyPass(copy);
        }
    }
    mesh->blended_frame = _owner->_frame_serial;
    const SDL_GPUStorageBufferReadWriteBinding out{mesh->vertices, true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &out, 1);
    if (!pass) {
        resume_2d();
        return false;
    }
    SDL_BindGPUComputePipeline(pass, _morph_pipeline);
    SDL_GPUBuffer* read[2] = {mesh->morph->base.handle(), mesh->morph->deltas.handle()};
    SDL_BindGPUComputeStorageBuffers(pass, 0, read, 2);
    SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (mesh->morph->vertices + 63) / 64, 1, 1);
    SDL_EndGPUComputePass(pass);
    resume_2d();
    ++mesh->content; // the shadow caches see that its shape changed
    ++_mesh_contents;
    return true;
}

std::shared_ptr<IMeshBackend3D> GpuRenderer3D::copy_mesh(const IMeshBackend3D& base) {
    const auto* from = dynamic_cast<const GpuMesh3D*>(&base);
    if (!from || !from->morph || !from->dynamic || from->levels.size() != 1)
        return {};
    try {
        auto mesh = std::make_shared<GpuMesh3D>(_device->shared());
        mesh->serial = _next_mesh_serial++;
        mesh->dynamic = true;
        mesh->vertex_count = from->vertex_count;
        mesh->index_count = from->index_count;
        mesh->levels = {{0, from->index_count, 0.0f}};
        mesh->skin_bounds = from->skin_bounds;
        mesh->gi_runs = from->gi_runs;
        mesh->gi_run_edges = from->gi_run_edges;
        mesh->gi_triangles = from->gi_triangles;
        mesh->morph = from->morph; // shared: the targets on the GPU once
        const SDL_GPUBufferUsageFlags gi_read =
            _capabilities.global_illumination ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ : 0;
        const u32 vertex_bytes = from->vertex_count * static_cast<u32>(sizeof(GpuMeshVertex));
        const u32 index_bytes = from->index_count * static_cast<u32>(sizeof(u32));
        const u32 skin_bytes = from->vertex_count * static_cast<u32>(sizeof(GpuSkinVertex));
        const auto make = [&](SDL_GPUBufferUsageFlags usage, u32 size) {
            const SDL_GPUBufferCreateInfo info{.usage = usage, .size = size, .props = 0};
            SDL_GPUBuffer* buffer = tracked_create_buffer(_device->handle(), &info);
            if (!buffer)
                throw std::runtime_error(std::string{"SDL_CreateGPUBuffer failed: "} + SDL_GetError());
            return buffer;
        };
        mesh->vertices = make(SDL_GPU_BUFFERUSAGE_VERTEX | gi_read | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                                  SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ,
                              vertex_bytes);
        if (from->previous)
            mesh->previous = make(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, vertex_bytes);
        mesh->indices = make(SDL_GPU_BUFFERUSAGE_INDEX | gi_read, index_bytes);
        if (from->skin)
            mesh->skin = make(SDL_GPU_BUFFERUSAGE_VERTEX | gi_read, skin_bytes);
        // Copied on the GPU, in this frame's commands: the vertices at rest (the copy's weights are 0), the triangles,
        // the skin.
        _owner->ensure_frame();
        _owner->flush_to_frame();
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(_owner->_frame->command_buffer());
        if (!copy) {
            resume_2d();
            return {};
        }
        const auto buffer_copy = [&](SDL_GPUBuffer* src, u32 offset, SDL_GPUBuffer* dst, u32 size) {
            const SDL_GPUBufferLocation a{.buffer = src, .offset = offset};
            const SDL_GPUBufferLocation b{.buffer = dst, .offset = 0};
            SDL_CopyGPUBufferToBuffer(copy, &a, &b, size, false);
        };
        buffer_copy(from->morph->base.handle(), 0, mesh->vertices, vertex_bytes);
        buffer_copy(from->indices, from->index_offset, mesh->indices, index_bytes);
        if (from->skin)
            buffer_copy(from->skin, 0, mesh->skin, skin_bytes);
        SDL_EndGPUCopyPass(copy);
        resume_2d();
        return mesh;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: mesh not copied", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

void GpuRenderer3D::collect_mesh_buffers() {
    if (!_mesh_buffers)
        return;
    if (_mesh_buffers->pending() && _mesh_buffers->stats().retired > 16ull * 1024 * 1024) {
        // Normal retirements are sealed after present/readback. Large bursts without a frame also need bounded
        // backpressure.
        if (_owner->_frame) {
            _owner->flush_to_frame();
            _owner->_frame->submit();
            _owner->end_frame();
        } else {
            _device->flush_uploads();
            on_frame_submitted();
        }
    }
    _mesh_buffers->collect();
}

static void upload_shadow_buffer(GpuDevice& device, SDL_GPUBuffer* buffer, u32 base, const void* data, u32 bytes) {
    constexpr u32 piece = 8u * 1024u * 1024u;
    for (u32 first = 0; first < bytes;) {
        const u32 count = std::min(piece, bytes - first);
        device.upload_storage_buffer(buffer, base + first, count, static_cast<const u8*>(data) + first, false);
        first += count;
    }
}

// Reordering stock depth-only draws is safe even for cutouts: each triangle keeps its three original
// vertices, UVs and alpha. Only pay for another index buffer when the cache model predicts a useful gain.
static GpuBuffer make_sun_indices(GpuDevice& device, const MeshData3D& source) {
    const auto& indices = source.indices;
    if (indices.size() < 256 * 3)
        return {};
    try {
        const auto analyze = [&](const std::vector<u32>& order) {
            return meshopt_analyzeVertexCache(order.data(), order.size(), source.vertices.size(), 16, 32, 0);
        };
        const auto before = analyze(indices);
        // Even a perfect order has to transform every referenced vertex once.
        if (before.atvr < 10.0f / 9.0f)
            return {};
        std::vector<u32> ordered(indices.size());
        meshopt_optimizeVertexCache(ordered.data(), indices.data(), indices.size(), source.vertices.size());
        if (u64(analyze(ordered).vertices_transformed) * 10 > u64(before.vertices_transformed) * 9)
            return {};
        const u32 bytes = static_cast<u32>(ordered.size() * sizeof(u32));
        const SDL_GPUBufferCreateInfo info{.usage = SDL_GPU_BUFFERUSAGE_INDEX, .size = bytes};
        GpuBuffer buffer{device.shared(), tracked_create_buffer(device.handle(), &info), bytes};
        if (buffer)
            upload_shadow_buffer(device, buffer.handle(), 0, ordered.data(), bytes);
        return buffer;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: using original sun shadow indices",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

std::shared_ptr<IMeshBackend3D> GpuRenderer3D::create_mesh(const MeshData3D& source, const MeshLodChain3D* chain,
                                                           std::shared_ptr<const MeshClusters3D> clusters) {
    collect_mesh_buffers();
    // With clusters `source` is the hierarchy's welded vertices and its leaves' triangles (full detail, for the draws
    // that do not cut); the hierarchy itself stays on the CPU, for the cut, and has no vertices (they are only here).
    if (clusters) {
        chain = nullptr;
    }
    const MeshData3D& data = source;
    const std::size_t vertex_count = data.vertices.size();
    const std::size_t level0_count = data.indices.empty() ? vertex_count : data.indices.size();
    // The levels' indices follow level 0's in the one index buffer. A mesh the GPU cuts (compute reads every cluster's
    // triangles from the index buffer) has those of the clusters above the leaves after the leaves' own, in cluster
    // order.
    const bool gpu_table = clusters && _capabilities.gpu_driven_clusters;
    std::vector<u64> pool_first; // the first index of cluster leaf_count + i
    std::size_t index_count = level0_count;
    if (gpu_table) {
        pool_first.reserve(clusters->clusters.size() - clusters->leaf_count + 1);
        for (u32 c = clusters->leaf_count; c < clusters->clusters.size(); ++c) {
            pool_first.push_back(index_count);
            index_count += static_cast<std::size_t>(clusters->clusters[c].triangle_count) * 3;
        }
        pool_first.push_back(index_count);
    }
    if (chain) {
        for (std::size_t l = 1; l < chain->levels.size(); ++l) {
            index_count += chain->levels[l].indices.size();
        }
    }
    const std::size_t extra_vertices = chain ? chain->extra_vertices.size() : 0;
    if (vertex_count + extra_vertices > std::numeric_limits<u32>::max() / sizeof(GpuMeshVertex)) {
        KIN_LOG_WARN("render", "3D: mesh not made: its levels are too big for one buffer");
        return {};
    }
    if (index_count > std::numeric_limits<u32>::max() / sizeof(u32)) {
        KIN_LOG_WARN("render", "3D: mesh not made: its levels are too big for one buffer");
        return {};
    }
    try {
        auto mesh = std::make_shared<GpuMesh3D>(_device->shared());
        mesh->serial = _next_mesh_serial++;
        const u8 alpha = vertex_count ? data.vertices.front().color.a : 0;
        const auto same_alpha = [alpha](const MeshVertex3D& vertex) { return vertex.color.a == alpha; };
        mesh->constant_vertex_alpha =
            vertex_count && std::all_of(data.vertices.begin(), data.vertices.end(), same_alpha) &&
            (!chain || std::all_of(chain->extra_vertices.begin(), chain->extra_vertices.end(), same_alpha));
        u32 index_first = 0, table_first = 0; // the mesh's ranges in its chunk, with the cut in compute
        if (gpu_table) {
            mesh->chunk = allocate_cluster_range(static_cast<u32>(index_count),
                                                 static_cast<u32>(clusters->clusters.size()), index_first, table_first);
            mesh->table_first = table_first;
        }
        const u32 vertex_bytes = static_cast<u32>((vertex_count + extra_vertices) * sizeof(GpuMeshVertex));
        const u32 index_bytes = static_cast<u32>(index_count * sizeof(u32));
        // Where global illumination can be had, its compute reads every mesh's vertices, indices and skin.
        const SDL_GPUBufferUsageFlags gi_read =
            _capabilities.global_illumination ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ : 0;
        // (A mesh with morph targets blended on the GPU: its vertices written by compute too.)
        if (source.morphed())
            ensure_morph_pipeline();
        const SDL_GPUBufferUsageFlags blended =
            source.morphed() && _morph_pipeline
                ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ
                : 0;
        const SDL_GPUBufferCreateInfo vertex_info{
            .usage = SDL_GPU_BUFFERUSAGE_VERTEX | gi_read | blended, .size = vertex_bytes, .props = 0};
        const SDL_GPUBufferCreateInfo index_info{
            .usage = SDL_GPU_BUFFERUSAGE_INDEX | gi_read, .size = index_bytes, .props = 0};
        // A mesh with morph targets has a vertex buffer of its own, which update_mesh_vertices rewrites (cycled).
        mesh->dynamic = source.morphed();
        mesh->vertex_count = static_cast<u32>(vertex_count);
        // (A lightmapped mesh's second stream is read from its first vertex: its vertices are at the start of their
        // own buffer too.)
        if (!clusters && !source.skinned() && !mesh->dynamic && !source.lightmapped()) {
            if (!_mesh_buffers)
                _mesh_buffers = std::make_shared<GpuMeshBufferPool>(_device->shared(), gi_read);
            mesh->allocation = _mesh_buffers->allocate(vertex_bytes, index_bytes);
            if (mesh->allocation) {
                mesh->buffer_pool = _mesh_buffers;
                mesh->vertices = mesh->allocation.vertices.page->buffer;
                mesh->indices = mesh->allocation.indices.page->buffer;
                mesh->vertex_offset = mesh->allocation.vertices.offset;
                mesh->index_offset = mesh->allocation.indices.offset;
            }
        }
        if (!mesh->buffer_pool) {
            mesh->vertices = tracked_create_buffer(_device->handle(), &vertex_info);
            mesh->indices = mesh->chunk ? mesh->chunk->indices : tracked_create_buffer(_device->handle(), &index_info);
        }
        if (!mesh->vertices || !mesh->indices) {
            throw std::runtime_error(std::string{"SDL_CreateGPUBuffer failed: "} + SDL_GetError());
        }
        // Written straight into the upload's memory (no copy of a large
        // model's vertices on the way), in slices on the workers when there
        // are many; a large mesh in pieces the device's usual staging memory
        // takes (not a new staging buffer as large as it, written for the
        // first time).
        constexpr std::size_t slice = 64u * 1024u;
        constexpr std::size_t piece_bytes = 8u * 1024u * 1024u;
        const auto in_slices = [&](std::size_t count, const auto& write) {
            const auto slices = static_cast<i32>((count + slice - 1) / slice);
            if (_owner->_jobs && slices > 2) {
                _owner->_jobs->parallel_for(slices, [&](i32 i) {
                    const std::size_t begin = static_cast<std::size_t>(i) * slice;
                    write(begin, std::min(count, begin + slice));
                });
            } else {
                write(0, count);
            }
        };
        // With the texture uploads: on the GPU before the next frame draws.
        const auto upload = [&](SDL_GPUBuffer* buffer, std::size_t count, std::size_t size, const auto& write,
                                std::size_t base_bytes = 0) {
            const std::size_t per_piece = std::max<std::size_t>(1, piece_bytes / size);
            for (std::size_t first = 0; first < count; first += per_piece) {
                const std::size_t n = std::min(per_piece, count - first);
                const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
                    in_slices(n, [&](std::size_t begin, std::size_t end) { write(out.data(), first, begin, end); });
                };
                _device->upload_storage_buffer(buffer, static_cast<u32>(base_bytes + first * size),
                                               static_cast<u32>(n * size), nullptr, false, &fill);
            }
        };
        upload(
            mesh->vertices, vertex_count + extra_vertices, sizeof(GpuMeshVertex),
            [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                auto* to = reinterpret_cast<GpuMeshVertex*>(out);
                for (std::size_t i = begin; i < end; ++i) {
                    const std::size_t g = first + i; // the mesh's vertices, then the levels' own
                    const MeshVertex3D& v =
                        g < vertex_count ? data.vertices[g] : chain->extra_vertices[g - vertex_count];
                    to[i] = pack_vertex(v);
                }
            },
            mesh->vertex_offset);
        // (Levels of detail index the mesh's own vertices: a lightmapped mesh's chain has no vertices of its own.)
        if (!clusters && (!chain || chain->extra_vertices.empty()) && source.lightmapped() &&
            source.lightmap_uv.size() == vertex_count) {
            // The lightmap UVs (MeshData3D::lightmap_uv): a second vertex buffer, two floats a vertex, read by the
            // lightmapped variants (mesh_lightmap.vert) with Scene3D::baked_lighting.
            const SDL_GPUBufferCreateInfo uv_info{.usage = SDL_GPU_BUFFERUSAGE_VERTEX,
                                                  .size = static_cast<u32>(vertex_count * sizeof(Vec2f)),
                                                  .props = 0};
            mesh->lightmap_uv = tracked_create_buffer(_device->handle(), &uv_info);
            if (!mesh->lightmap_uv) {
                throw std::runtime_error(std::string{"SDL_CreateGPUBuffer failed: "} + SDL_GetError());
            }
            upload(mesh->lightmap_uv, vertex_count, sizeof(Vec2f),
                   [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                       std::memcpy(out + begin * sizeof(Vec2f), source.lightmap_uv.data() + first + begin,
                                   (end - begin) * sizeof(Vec2f));
                   });
        }
        if (!clusters && !chain && source.skinned() && source.skin.size() == vertex_count) {
            // The skin stream: a second vertex buffer, 8 bytes a vertex. A joint whose weight came to nothing points at
            // joint 0 (always there), so that the shader never reads a matrix that is not.
            const SDL_GPUBufferCreateInfo skin_info{.usage = SDL_GPU_BUFFERUSAGE_VERTEX | gi_read,
                                                    .size = static_cast<u32>(vertex_count * sizeof(GpuSkinVertex)),
                                                    .props = 0};
            mesh->skin = tracked_create_buffer(_device->handle(), &skin_info);
            if (!mesh->skin) {
                throw std::runtime_error(std::string{"SDL_CreateGPUBuffer failed: "} + SDL_GetError());
            }
            upload(mesh->skin, vertex_count, sizeof(GpuSkinVertex),
                   [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                       auto* to = reinterpret_cast<GpuSkinVertex*>(out);
                       for (std::size_t i = begin; i < end; ++i) {
                           const MeshSkinVertex3D& k = source.skin[first + i];
                           const std::array<u8, 4> w = quantise_skin_weights(k.weights);
                           to[i] = {w[0] ? k.joints[0] : u8{0},
                                    w[1] ? k.joints[1] : u8{0},
                                    w[2] ? k.joints[2] : u8{0},
                                    w[3] ? k.joints[3] : u8{0},
                                    w[0],
                                    w[1],
                                    w[2],
                                    w[3]};
                       }
                   });
            mesh->skin_bounds = compute_skin_bounds(source, source.skin_joint_count());
            if (mesh->dynamic) {
                // The morph targets can take a vertex as far as the sum of their largest offsets from where it is now.
                const Bounds3D reach = morph_bounds(source), rest = source.bounds();
                const f32 grow =
                    std::max({rest.min.x - reach.min.x, rest.min.y - reach.min.y, rest.min.z - reach.min.z,
                              reach.max.x - rest.max.x, reach.max.y - rest.max.y, reach.max.z - rest.max.z});
                for (SkinBound3D& b : mesh->skin_bounds)
                    if (b.radius >= 0.0f)
                        b.radius += 2.0f * std::sqrt(3.0f) * grow;
            }
        }
        upload(
            mesh->indices, index_count, sizeof(u32),
            [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                auto* to = reinterpret_cast<u32*>(out);
                // The slice [first + begin, first + end) of the buffer: level 0's indices, then each level's.
                const std::size_t lo = first + begin, hi = first + end;
                if (lo < level0_count) {
                    const std::size_t to_end = std::min(hi, level0_count);
                    if (data.indices.empty()) {
                        for (std::size_t g = lo; g < to_end; ++g) {
                            to[g - first] = static_cast<u32>(g); // in order: three vertices a triangle
                        }
                    } else {
                        std::memcpy(to + (lo - first), data.indices.data() + lo, (to_end - lo) * sizeof(u32));
                    }
                }
                std::size_t level_start = level0_count;
                for (std::size_t l = 1; chain && l < chain->levels.size(); ++l) {
                    const std::vector<u32>& indices = chain->levels[l].indices;
                    const std::size_t from = std::max(lo, level_start),
                                      to_end = std::min(hi, level_start + indices.size());
                    if (from < to_end) {
                        std::memcpy(to + (from - first), indices.data() + (from - level_start),
                                    (to_end - from) * sizeof(u32));
                    }
                    level_start += indices.size();
                }
                // The clusters above the leaves, each from its first index.
                if (gpu_table && hi > level0_count) {
                    std::size_t at = std::max(lo, level0_count);
                    std::size_t i = static_cast<std::size_t>(
                                        std::upper_bound(pool_first.begin(), pool_first.end(), static_cast<u64>(at)) -
                                        pool_first.begin()) -
                                    1;
                    std::array<u32, max_cluster_triangles * 3> own;
                    while (at < hi && i + 1 < pool_first.size()) {
                        const u32 c = clusters->leaf_count + static_cast<u32>(i);
                        clusters->append_indices(c, own.data());
                        const std::size_t begin = pool_first[i], end = pool_first[i + 1];
                        const std::size_t stop = std::min<std::size_t>(end, hi);
                        std::memcpy(to + (at - first), own.data() + (at - begin), (stop - at) * sizeof(u32));
                        at = stop;
                        ++i;
                    }
                }
            },
            static_cast<std::size_t>(index_first) * sizeof(u32) + mesh->index_offset);
        if (gpu_table) {
            // The clusters' table, for the cut in compute.
            std::vector<u32> first_index(clusters->clusters.size());
            std::size_t running = index_first;
            for (std::size_t c = 0; c < first_index.size(); ++c) {
                first_index[c] = static_cast<u32>(running);
                running += static_cast<std::size_t>(clusters->clusters[c].triangle_count) * 3;
            }
            upload(
                mesh->chunk->table, clusters->clusters.size(), sizeof(GpuCluster),
                [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                    auto* to = reinterpret_cast<GpuCluster*>(out);
                    for (std::size_t i = begin; i < end; ++i) {
                        const std::size_t c = first + i;
                        const MeshCluster3D& k = clusters->clusters[c];
                        to[i] = {{k.center.x, k.center.y, k.center.z},
                                 k.radius,
                                 {k.parent_center.x, k.parent_center.y, k.parent_center.z},
                                 k.parent_radius,
                                 {k.cull_center.x, k.cull_center.y, k.cull_center.z},
                                 k.cull_radius,
                                 k.error,
                                 k.parent_error,
                                 0.0f,
                                 0.0f,
                                 first_index[c],
                                 k.triangle_count,
                                 k.depth,
                                 k.parent_depth};
                    }
                },
                static_cast<std::size_t>(table_first) * sizeof(GpuCluster));
        }
        // For global illumination: the box of each run of level 0's triangles, and their longest edge.
        if (_capabilities.global_illumination) {
            const std::size_t triangles = level0_count / 3;
            mesh->gi_runs.resize((triangles + gi_run_triangles - 1) / gi_run_triangles);
            mesh->gi_run_edges.resize(mesh->gi_runs.size());
            for (std::size_t r = 0; r < mesh->gi_runs.size(); ++r) {
                constexpr f32 far = std::numeric_limits<f32>::max();
                Bounds3D box{{far, far, far}, {-far, -far, -far}};
                const std::size_t end = std::min<std::size_t>(level0_count, (r + 1) * gi_run_triangles * 3);
                std::array<Vec3f, 3> corners{};
                f32 longest = 0.0f; // squared
                for (std::size_t i = r * gi_run_triangles * 3; i < end; ++i) {
                    const std::size_t v = data.indices.empty() ? i : data.indices[i];
                    if (v < vertex_count) {
                        const Vec3f q = data.vertices[v].position;
                        box.min = {std::min(box.min.x, q.x), std::min(box.min.y, q.y), std::min(box.min.z, q.z)};
                        box.max = {std::max(box.max.x, q.x), std::max(box.max.y, q.y), std::max(box.max.z, q.z)};
                        corners[i % 3] = q;
                    }
                    if (i % 3 == 2) {
                        longest = std::max({longest, length_squared(corners[1] - corners[0]),
                                            length_squared(corners[2] - corners[1]),
                                            length_squared(corners[0] - corners[2])});
                    }
                }
                mesh->gi_runs[r] = box;
                mesh->gi_run_edges[r] = std::sqrt(longest);
            }
        }
        bool retain_triangles = _capabilities.global_illumination;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        mesh->native_uniform_colour = std::all_of(data.vertices.begin(), data.vertices.end(),
                                                  [](const auto& vertex) { return vertex.color == colors::white; });
        const bool rays =
            !mesh->dynamic && !source.morphed() &&
            SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()), "kin.vulkan.rt.enabled", false);
        retain_triangles = retain_triangles || rays;
#endif
        if (retain_triangles) {
            const std::size_t triangles = level0_count / 3;
            mesh->gi_triangles.reserve(triangles * 3);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
            const bool mapped = rays && SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()),
                                                               "kin.vulkan.rt.maps", false);
            if (rays && mesh->skin)
                mesh->native_skin.reserve(triangles * 3);
            if (mapped)
                mesh->native_vertices.reserve(triangles * 3);
#endif
            for (std::size_t i = 0; i < triangles * 3; ++i) {
                const std::size_t v = data.indices.empty() ? i : data.indices[i];
                mesh->gi_triangles.push_back(v < vertex_count ? data.vertices[v].position : Vec3f{});
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                if (rays && mesh->skin && v < vertex_count) {
                    const auto& skin = source.skin[v];
                    mesh->native_skin.push_back({skin.joints, quantise_skin_weights(skin.weights)});
                }
                if (mapped && v < vertex_count)
                    mesh->native_vertices.push_back({data.vertices[v].uv, data.vertices[v].normal});
#endif
            }
        }
        if (mesh->dynamic && _morph_pipeline) {
            // What the GPU blends from: the vertices at rest, and each target's offsets (zeros where it has none).
            auto morph = std::make_shared<GpuMorphSource>();
            morph->vertices = static_cast<u32>(vertex_count);
            morph->targets = static_cast<u32>(source.morph_targets.size());
            for (const MorphTarget3D& target : source.morph_targets)
                morph->normals = morph->normals || !target.normals.empty();
            constexpr SDL_GPUBufferUsageFlags read = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
            const std::size_t delta_count = std::size_t{morph->targets} * vertex_count;
            if (delta_count * 6 * sizeof(f32) > std::numeric_limits<u32>::max())
                throw std::runtime_error("morph targets too big for one buffer");
            morph->base = _device->create_buffer(read, nullptr, static_cast<u32>(vertex_count * sizeof(GpuMeshVertex)));
            morph->deltas =
                _device->create_buffer(read, nullptr, static_cast<u32>(std::max<std::size_t>(1, delta_count) * 24));
            upload(morph->base.handle(), vertex_count, sizeof(GpuMeshVertex),
                   [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                       auto* to = reinterpret_cast<GpuMeshVertex*>(out);
                       for (std::size_t i = begin; i < end; ++i) {
                           const MeshVertex3D& v = data.vertices[first + i];
                           to[i] = pack_vertex(v);
                       }
                   });
            if (delta_count > 0)
                upload(morph->deltas.handle(), delta_count, 6 * sizeof(f32),
                       [&](u8* out, std::size_t first, std::size_t begin, std::size_t end) {
                           auto* to = reinterpret_cast<f32*>(out);
                           for (std::size_t i = begin; i < end; ++i) {
                               const std::size_t g = first + i, t = g / vertex_count, v = g % vertex_count;
                               const MorphTarget3D& target = source.morph_targets[t];
                               const Vec3f p = target.positions[v],
                                           n = target.normals.empty() ? Vec3f{} : target.normals[v];
                               f32* o = to + i * 6;
                               o[0] = p.x, o[1] = p.y, o[2] = p.z, o[3] = n.x, o[4] = n.y, o[5] = n.z;
                           }
                       });
            mesh->morph = std::move(morph);
            const SDL_GPUBufferCreateInfo previous_info{
                .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = vertex_bytes, .props = 0};
            mesh->previous = tracked_create_buffer(_device->handle(), &previous_info);
        }
        mesh->clusters = std::move(clusters);
        mesh->index_count = static_cast<u32>(level0_count);
        mesh->levels.push_back({index_first, static_cast<u32>(level0_count), 0.0f});
        std::size_t level_start = level0_count;
        for (std::size_t l = 1; chain && l < chain->levels.size(); ++l) {
            mesh->levels.push_back({static_cast<u32>(index_first + level_start),
                                    static_cast<u32>(chain->levels[l].indices.size()), chain->levels[l].error});
            level_start += chain->levels[l].indices.size();
        }
        if (!mesh->clusters && !source.skinned() && !mesh->dynamic) {
            if (_capabilities.sun_shadow_pass)
                mesh->sun_indices = make_sun_indices(*_device, source);
            if (_capabilities.local_shadow_pass)
                prepare_shadow_mesh(*mesh, source, chain);
        }
        return mesh;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: mesh not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

void GpuRenderer3D::prepare_shadow_mesh(GpuMesh3D& mesh, const MeshData3D& source, const MeshLodChain3D* chain) {
    static_assert(sizeof(Vec3f) == 3 * sizeof(f32));
    try {
        const auto geometry = build_shadow_mesh(source, chain);
        if (geometry.positions.empty() || geometry.indices.empty())
            return;
        const u32 vertex_bytes = static_cast<u32>(geometry.positions.size() * sizeof(Vec3f));
        const u32 index_bytes = static_cast<u32>(geometry.indices.size() * sizeof(u32));
        if (mesh.buffer_pool) {
            // The same pool serves both strides; every subsequent full-mesh
            // allocation must still start at a whole vertex.
            const u32 padded = static_cast<u32>((vertex_bytes + sizeof(GpuMeshVertex) - 1) / sizeof(GpuMeshVertex) *
                                                sizeof(GpuMeshVertex));
            mesh.shadow_allocation = mesh.buffer_pool->allocate(padded, index_bytes);
        }
        if (mesh.shadow_allocation) {
            upload_shadow_buffer(*_device, mesh.shadow_vertex_buffer(), mesh.shadow_allocation.vertices.offset,
                                 geometry.positions.data(), vertex_bytes);
            upload_shadow_buffer(*_device, mesh.shadow_index_buffer(), mesh.shadow_allocation.indices.offset,
                                 geometry.indices.data(), index_bytes);
        } else {
            const SDL_GPUBufferCreateInfo vertex_info{.usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = vertex_bytes};
            const SDL_GPUBufferCreateInfo index_info{.usage = SDL_GPU_BUFFERUSAGE_INDEX, .size = index_bytes};
            GpuBuffer vertices{_device->shared(), tracked_create_buffer(_device->handle(), &vertex_info), vertex_bytes};
            GpuBuffer indices{_device->shared(), tracked_create_buffer(_device->handle(), &index_info), index_bytes};
            if (!vertices || !indices)
                return; // Optional representation: the original mesh remains usable.
            upload_shadow_buffer(*_device, vertices.handle(), 0, geometry.positions.data(), vertex_bytes);
            upload_shadow_buffer(*_device, indices.handle(), 0, geometry.indices.data(), index_bytes);
            mesh.shadow_vertices = std::move(vertices);
            mesh.shadow_indices = std::move(indices);
        }
    } catch (const std::exception& e) {
        if (mesh.shadow_allocation) {
            mesh.buffer_pool->retire(std::move(mesh.shadow_allocation));
            mesh.shadow_allocation = {};
        }
        KIN_LOG_WARN_F("render", "3D: compact shadow mesh unavailable; using original mesh",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
}

bool GpuRenderer3D::update_mesh_vertices(IMeshBackend3D& base, std::span<const MeshVertex3D> vertices) {
    auto* mesh = dynamic_cast<GpuMesh3D*>(&base);
    if (!mesh || !mesh->dynamic || !mesh->vertices || vertices.size() != mesh->vertex_count || vertices.empty())
        return false;
    try {
        const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
            auto* to = reinterpret_cast<GpuMeshVertex*>(out.data());
            for (std::size_t i = 0; i < vertices.size(); ++i) {
                const MeshVertex3D& v = vertices[i];
                to[i] = pack_vertex(v);
            }
        };
        // Cycled: a frame still drawing the old vertices keeps them.
        _device->upload_storage_buffer(mesh->vertices, 0, static_cast<u32>(vertices.size() * sizeof(GpuMeshVertex)),
                                       nullptr, /*cycle=*/true, &fill);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: mesh vertices not updated", (LogFields{{.name = "reason", .value = e.what()}}));
        return false;
    }
    ++mesh->content; // the shadow caches see that its shape changed
    ++_mesh_contents;
    return true;
}

bool GpuRenderer3D::read_mesh(const IMeshBackend3D& base, u32 vertex_count, MeshData3D& out) {
    const auto* mesh = dynamic_cast<const GpuMesh3D*>(&base);
    if (!mesh || !mesh->vertices || !mesh->indices || mesh->levels.empty() || vertex_count == 0)
        return false;
    if (_owner->_frame) { // (what is recorded so far first)
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    std::vector<u8> bytes;
    if (!_device->read_buffer(mesh->vertices, mesh->vertex_offset, vertex_count * u32(sizeof(GpuMeshVertex)), bytes) ||
        bytes.size() < std::size_t(vertex_count) * sizeof(GpuMeshVertex))
        return false;
    out.vertices.resize(vertex_count);
    for (u32 i = 0; i < vertex_count; ++i) {
        GpuMeshVertex v;
        std::memcpy(&v, bytes.data() + std::size_t(i) * sizeof(GpuMeshVertex), sizeof v);
        out.vertices[i] = {
            {v.x, v.y, v.z},
            {v.nx, v.ny, v.nz},
            {v.u, v.v},
            Color::rgba(v.r, v.g, v.b, v.a),
            {v.tangent[0] / 32767.f, v.tangent[1] / 32767.f, v.tangent[2] / 32767.f, v.tangent[3] / 32767.f},
            {from_half(v.mr_normal[0]), from_half(v.mr_normal[1])},
            {from_half(v.mr_normal[2]), from_half(v.mr_normal[3])},
            {from_half(v.ao_emission[0]), from_half(v.ao_emission[1])},
            {from_half(v.ao_emission[2]), from_half(v.ao_emission[3])}};
    }
    const GpuMesh3D::Level& level = mesh->levels[0];
    const u32 count = level.index_count;
    if (!_device->read_buffer(mesh->indices, mesh->index_offset + level.first_index * u32(sizeof(u32)),
                              count * u32(sizeof(u32)), bytes) ||
        bytes.size() < std::size_t(count) * sizeof(u32))
        return false;
    out.indices.resize(count);
    std::memcpy(out.indices.data(), bytes.data(), std::size_t(count) * sizeof(u32));
    out.skin.clear();
    if (mesh->skin) {
        if (!_device->read_buffer(mesh->skin, 0, vertex_count * u32(sizeof(GpuSkinVertex)), bytes) ||
            bytes.size() < std::size_t(vertex_count) * sizeof(GpuSkinVertex))
            return false;
        out.skin.resize(vertex_count);
        for (u32 i = 0; i < vertex_count; ++i) {
            GpuSkinVertex s;
            std::memcpy(&s, bytes.data() + std::size_t(i) * sizeof(GpuSkinVertex), sizeof s);
            out.skin[i].joints = {s.j0, s.j1, s.j2, s.j3};
            out.skin[i].weights = {f32(s.w0) / 255.0f, f32(s.w1) / 255.0f, f32(s.w2) / 255.0f, f32(s.w3) / 255.0f};
        }
    }
    out.lightmap_uv.clear();
    if (mesh->lightmap_uv) {
        if (!_device->read_buffer(mesh->lightmap_uv, 0, vertex_count * u32(sizeof(Vec2f)), bytes) ||
            bytes.size() < std::size_t(vertex_count) * sizeof(Vec2f))
            return false;
        out.lightmap_uv.resize(vertex_count);
        std::memcpy(out.lightmap_uv.data(), bytes.data(), std::size_t(vertex_count) * sizeof(Vec2f));
    }
    return true;
}

bool GpuRenderer3D::read_texture(const Texture& texture, std::vector<u8>& texels, Vec2i& size) {
    const auto* own = dynamic_cast<const GpuTextureBackend*>(texture.backend().get());
    if (!own || !own->texture())
        return false;
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    const u32 w = own->texture().width(), h = own->texture().height();
    size = {i32(w), i32(h)};
    return _device->read_texture_region(own->texture(), 0, 0, w, h, 8, texels);
}

bool GpuRenderer3D::read_texture_colors(const Texture& texture, u32 max_side, std::vector<u8>& rgba, Vec2i& size) {
    const auto* own = dynamic_cast<const GpuTextureBackend*>(texture.backend().get());
    if (!own || !own->texture() || own->array_layers() > 0)
        return false;
    const GpuTexture& source = own->texture();
    const u32 w = source.width(), h = source.height();
    const f32 scale = std::min(1.0f, static_cast<f32>(max_side) / static_cast<f32>(std::max(w, h)));
    const u32 tw = std::max(1u, static_cast<u32>(std::lround(static_cast<f32>(w) * scale)));
    const u32 th = std::max(1u, static_cast<u32>(std::lround(static_cast<f32>(h) * scale)));
    // Blitted into RGBA8 (the GPU decodes any format): an sRGB format's into an sRGB target, so the bytes are those
    // stored either way (a colour map's sRGB).
    const SDL_GPUTextureFormat f = source.format();
    const bool srgb =
        f == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB || f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB ||
        f == SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM_SRGB || f == SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM_SRGB ||
        f == SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM_SRGB || f == SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB ||
        f == SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB;
    try {
        GpuTexture target = _device->create_target(
            tw, th, srgb ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _owner->ensure_frame();
        _owner->flush_to_frame();
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source.handle();
        blit.source.w = w;
        blit.source.h = h;
        blit.destination.texture = target.handle();
        blit.destination.w = tw;
        blit.destination.h = th;
        blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit.filter = SDL_GPU_FILTER_LINEAR;
        SDL_BlitGPUTexture(_owner->_frame->command_buffer(), &blit);
        _owner->_frame->submit();
        _owner->end_frame();
        size = {i32(tw), i32(th)};
        return _device->read_texture_region(target, 0, 0, tw, th, 4, rgba);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: a texture not read back", (LogFields{{.name = "reason", .value = e.what()}}));
        return false;
    }
}

} // namespace kin::gpu
