#include <algorithm>
#include <cstring>
#include <kin/assets/bake_cache.hpp>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>

namespace kin {

// Keep the options overload and model import's mesh preparation out of ordinary mesh uploads.
Result3D<Mesh3D> Renderer3D::create_mesh(const MeshData3D& data, const MeshOptions3D& requested) {
    Mesh3D value;
    if (validate_mesh(data))
        value = upload_validated_mesh(data, requested);
    return result3d(std::move(value), _errors);
}

// A bake that passed the cache's checksum but is not a build of this kind (a format changed without its version): built
// again, and the new build replaces it.
void Renderer3D::warn_refused_bake(bool restored) {
    if (!restored && !_bake_warned) {
        _bake_warned = true;
        KIN_LOG_WARN("render", "3D: a baked mesh build was refused and is built again (later ones are not logged)");
    }
}

namespace {

// Lightmap UVs laid out for a mesh, in the bake cache: its vertices (split at the charts' seams), triangles and UVs.
constexpr u32 lightmap_uv_version = 1;

u64 lightmap_uv_key(const MeshData3D& mesh, u32 resolution) {
    BakeKey key{"lightmap-uv3d", lightmap_uv_version};
    key.bytes(mesh.vertices.data(), mesh.vertices.size() * sizeof(MeshVertex3D));
    key.bytes(mesh.indices.data(), mesh.indices.size() * sizeof(u32));
    key.value(resolution);
    return key.hash();
}

std::vector<u8> save_lightmap_uv(const MeshData3D& mesh) {
    const u64 counts[2] = {mesh.vertices.size(), mesh.indices.size()};
    std::vector<u8> out;
    const auto put = [&](const void* data, std::size_t size) {
        const auto* p = static_cast<const u8*>(data);
        out.insert(out.end(), p, p + size);
    };
    put(counts, sizeof(counts));
    put(mesh.vertices.data(), mesh.vertices.size() * sizeof(MeshVertex3D));
    put(mesh.indices.data(), mesh.indices.size() * sizeof(u32));
    put(mesh.lightmap_uv.data(), mesh.lightmap_uv.size() * sizeof(Vec2f));
    return out;
}

bool restore_lightmap_uv(std::span<const u8> bytes, MeshData3D& mesh) {
    u64 counts[2];
    if (bytes.size() < sizeof(counts))
        return false;
    std::memcpy(counts, bytes.data(), sizeof(counts));
    const u64 room = bytes.size() - sizeof(counts);
    constexpr u64 each = sizeof(MeshVertex3D) + sizeof(Vec2f);
    if (counts[0] > room / each || counts[1] > room / sizeof(u32) ||
        counts[0] * each + counts[1] * sizeof(u32) != room || counts[1] != mesh.triangle_count() * 3)
        return false;
    MeshData3D out;
    out.vertices.resize(counts[0]);
    out.indices.resize(counts[1]);
    out.lightmap_uv.resize(counts[0]);
    const u8* p = bytes.data() + sizeof(counts);
    const auto take = [&](void* to, std::size_t size) {
        std::memcpy(to, p, size);
        p += size;
    };
    take(out.vertices.data(), out.vertices.size() * sizeof(MeshVertex3D));
    take(out.indices.data(), out.indices.size() * sizeof(u32));
    take(out.lightmap_uv.data(), out.lightmap_uv.size() * sizeof(Vec2f));
    if (!out.validate())
        return false;
    mesh = std::move(out);
    return true;
}

} // namespace

Mesh3D Renderer3D::upload_validated_mesh(const MeshData3D& given, const MeshOptions3D& requested) {
    _errors.clear();
    MeshOptions3D options = requested;
    // Lightmap UVs laid out where asked for and missing (a static mesh drawn with its lightmap).
    std::optional<MeshData3D> unwrapped;
    if (options.lightmap_uv && !given.lightmapped() && !given.skinned() && !given.morphed()) {
        unwrapped = given;
        BakeCache* bake = _bake_cache && _bake_cache->enabled() ? _bake_cache : nullptr;
        const u64 key = bake ? lightmap_uv_key(given, options.lightmap_resolution) : 0;
        bool restored = false;
        if (bake)
            if (const std::optional<std::vector<u8>> baked = bake->read(key)) {
                restored = restore_lightmap_uv(*baked, *unwrapped);
                warn_refused_bake(restored);
            }
        Status3D laid = status3d(true);
        if (!restored)
            laid = generate_lightmap_uv(*unwrapped, {.resolution = options.lightmap_resolution});
        if (!restored && laid && bake)
            bake->write(key, save_lightmap_uv(*unwrapped));
        if (!laid) {
            KIN_LOG_WARN_F("render", "3D: lightmap UVs not made",
                           (LogFields{{.name = "reason", .value = laid.diagnostics.front()}}));
            unwrapped.reset();
        }
    }
    const MeshData3D& data = unwrapped ? *unwrapped : given;
    if (data.morphed() && (options.clusters || options.levels > 1)) {
        // Morph targets move the vertices: levels and clusters are built from one shape and would not follow.
        KIN_LOG_WARN("render", "3D: a mesh with morph targets cannot have levels of detail or clusters: made without");
        options.clusters = false;
        options.levels = 1;
    }
    if (data.lightmapped() && options.clusters) {
        // A cluster hierarchy welds the vertices anew: the lightmap UVs would not follow. Levels of detail keep them
        // (a level is another list of the mesh's own triangles' vertices).
        KIN_LOG_WARN("render", "3D: a mesh with lightmap UVs cannot have clusters: made with levels instead");
        options.clusters = false;
        options.levels = std::max(options.levels, 4u);
    }
    if (data.skinned() && (options.clusters || options.levels > 1)) {
        // A skinned mesh moves with its joints: levels and clusters are built from the mesh at rest and would not
        // follow.
        KIN_LOG_WARN("render", "3D: a skinned mesh cannot have levels of detail or clusters: made without them");
        options.clusters = false;
        options.levels = 1;
    }
    if (!can_upload_mesh(data))
        return {};
    MeshLodChain3D chain;
    std::shared_ptr<const MeshClusters3D> clusters;
    MeshData3D
        welded; // with clusters: what is uploaded (the hierarchy's vertices and its leaves' triangles), then let go
    if (options.clusters) {
        // A cluster hierarchy replaces the levels (which are then not built).
        JobSystem* jobs = _renderer->job_system();
        ClusterParallelFor3D parallel;
        if (jobs && jobs->worker_count() > 1) {
            parallel = [jobs](u32 count, const std::function<void(u32)>& body) {
                jobs->parallel_for(static_cast<i32>(count), [&](i32 i) { body(static_cast<u32>(i)); });
            };
        }
        // A bake of the same mesh and options is restored in place of the build: the same bytes. A mesh of one
        // cluster has nothing to build that costs more than reading a file.
        BakeCache* bake = _bake_cache && _bake_cache->enabled() && data.triangle_count() > options.cluster_triangles
                              ? _bake_cache
                              : nullptr;
        const u64 key = bake ? mesh_clusters_bake_key(data, options) : 0;
        MeshClusterBuild3D built;
        bool restored = false;
        if (bake) {
            if (std::optional<std::vector<u8>> baked = bake->read(key)) {
                restored = restore_mesh_clusters(*baked, built);
                warn_refused_bake(restored);
            }
        }
        if (!restored) {
            built = build_mesh_clusters(data, options, parallel);
            if (bake && built.leaf_count > 0) {
                bake->write(key, save_mesh_clusters(built));
            }
        }
        if (built.leaf_count == 0) {
            fail3d(_errors, "Renderer3D::create_mesh", "no triangles");
            KIN_LOG_WARN("render", "3D: mesh not made: no triangles");
            return {};
        }
        // The mesh keeps the hierarchy alone (the cut reads no vertex): the vertices go to the GPU and no further.
        welded.vertices = std::move(built.vertices);
        welded.indices = built.leaf_indices();
        clusters = std::make_shared<const MeshClusters3D>(std::move(static_cast<MeshClusters3D&>(built)));
    } else if (options.levels > 1) {
        // The same for levels, where the chain has work to do (build_mesh_levels returns level 0 alone at once
        // otherwise).
        const bool work = std::min(options.levels, max_mesh_levels) >= 2 &&
                          data.triangle_count() >= 2 * std::max<std::size_t>(options.min_triangles, 1);
        BakeCache* bake = _bake_cache && _bake_cache->enabled() && work ? _bake_cache : nullptr;
        const u64 key = bake ? mesh_levels_bake_key(data, options) : 0;
        bool restored = false;
        if (bake) {
            if (std::optional<std::vector<u8>> baked = bake->read(key)) {
                restored = restore_mesh_levels(*baked, data, chain);
                warn_refused_bake(restored);
            }
        }
        if (!restored) {
            chain = build_mesh_levels(data, options);
            if (bake) {
                bake->write(key, save_mesh_levels(chain));
            }
        }
    }
    return upload_mesh(data, clusters ? welded : data, chain.count() > 1 ? &chain : nullptr, clusters);
}

} // namespace kin
