#include "mesh_build3d.hpp"

#include <algorithm>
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

MeshBuild3D build_mesh3d(const MeshData3D& given, MeshOptions3D options, const MeshBuildInputs3D& inputs) {
    MeshBuild3D out;
    const auto refused = [&](const char* why) {
        out.error = why;
        return std::move(out);
    };
    // Lightmap UVs laid out where asked for and missing (a static mesh drawn with its lightmap).
    std::optional<MeshData3D>& unwrapped = out.unwrapped;
    std::shared_ptr<const LightmapLayout3D>& layout = out.layout;
    if (options.lightmap_uv && !given.lightmapped() && !given.skinned() && !given.morphed()) {
        const LightmapLayoutKey3D wanted = lightmap_layout_key(given, options.lightmap_resolution);
        unwrapped = given;
        // The bake's own, where it is set and has this mesh's.
        if (inputs.lightmap_layouts) {
            const auto it = std::ranges::find_if(*inputs.lightmap_layouts,
                                                 [&](const auto& shipped) { return shipped->key.matches(wanted); });
            if (it != inputs.lightmap_layouts->end() && (*it)->apply(*unwrapped))
                layout = *it;
            else
                out.layout_missed = true;
        }
        BakeCache* bake = !layout && inputs.bake_cache && inputs.bake_cache->enabled() ? inputs.bake_cache : nullptr;
        BakeKey key{"lightmap-uv3d", 3};
        if (bake) {
            key.bytes(given.vertices.data(), given.vertices.size() * sizeof(MeshVertex3D));
            key.value(wanted.triangles);
            if (const std::optional<std::vector<u8>> baked = bake->read(key.hash())) {
                const auto kept = read_lightmap_layouts({reinterpret_cast<const char*>(baked->data()), baked->size()});
                if (kept && kept->size() == 1 && kept->front()->apply(*unwrapped))
                    layout = kept->front();
                out.bake_refused = !layout;
            }
        }
        if (!layout) {
            auto laid = lay_out_lightmap_uv(given, {.resolution = options.lightmap_resolution});
            if (laid && laid->apply(*unwrapped)) {
                layout = std::make_shared<const LightmapLayout3D>(std::move(*laid));
                if (bake) {
                    const std::string bytes = write_lightmap_layouts({layout});
                    bake->write(key.hash(), {reinterpret_cast<const u8*>(bytes.data()), bytes.size()});
                }
            } else {
                KIN_LOG_WARN_F(
                    "render", "3D: lightmap UVs not made",
                    (LogFields{{.name = "reason", .value = laid.diagnostics.empty() ? "" : laid.diagnostics.front()}}));
                unwrapped.reset();
            }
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
    if (!mesh_fits_buffers(data)) {
        KIN_LOG_WARN("render", "3D: mesh not made: too big for one buffer");
        return refused("mesh too big for one buffer");
    }
    MeshLodChain3D& chain = out.chain;
    MeshData3D& welded = out.welded;
    if (options.clusters) {
        // A cluster hierarchy replaces the levels (which are then not built).
        JobSystem* jobs = inputs.jobs;
        ClusterParallelFor3D parallel;
        if (jobs && jobs->worker_count() > 1) {
            parallel = [jobs](u32 count, const std::function<void(u32)>& body) {
                jobs->parallel_for(static_cast<i32>(count), [&](i32 i) { body(static_cast<u32>(i)); });
            };
        }
        // A bake of the same mesh and options is restored in place of the build: the same bytes. A mesh of one
        // cluster has nothing to build that costs more than reading a file.
        BakeCache* bake =
            inputs.bake_cache && inputs.bake_cache->enabled() && data.triangle_count() > options.cluster_triangles
                ? inputs.bake_cache
                : nullptr;
        const u64 key = bake ? mesh_clusters_bake_key(data, options) : 0;
        MeshClusterBuild3D built;
        bool restored = false;
        if (bake) {
            if (std::optional<std::vector<u8>> baked = bake->read(key)) {
                restored = restore_mesh_clusters(*baked, built);
                out.bake_refused = out.bake_refused || !restored;
            }
        }
        if (!restored) {
            built = build_mesh_clusters(data, options, parallel);
            if (bake && built.leaf_count > 0) {
                bake->write(key, save_mesh_clusters(built));
            }
        }
        if (built.leaf_count == 0) {
            KIN_LOG_WARN("render", "3D: mesh not made: no triangles");
            return refused("no triangles");
        }
        // The mesh keeps the hierarchy alone (the cut reads no vertex): the vertices go to the GPU and no further.
        welded.vertices = std::move(built.vertices);
        welded.indices = built.leaf_indices();
        out.clusters = std::make_shared<const MeshClusters3D>(std::move(static_cast<MeshClusters3D&>(built)));
    } else if (options.levels > 1) {
        // The same for levels, where the chain has work to do (build_mesh_levels returns level 0 alone at once
        // otherwise).
        const bool work = std::min(options.levels, max_mesh_levels) >= 2 &&
                          data.triangle_count() >= 2 * std::max<std::size_t>(options.min_triangles, 1);
        BakeCache* bake = inputs.bake_cache && inputs.bake_cache->enabled() && work ? inputs.bake_cache : nullptr;
        const u64 key = bake ? mesh_levels_bake_key(data, options) : 0;
        bool restored = false;
        if (bake) {
            if (std::optional<std::vector<u8>> baked = bake->read(key)) {
                restored = restore_mesh_levels(*baked, data, chain);
                out.bake_refused = out.bake_refused || !restored;
            }
        }
        if (!restored) {
            chain = build_mesh_levels(data, options);
            if (bake) {
                bake->write(key, save_mesh_levels(chain));
            }
        }
    }
    return out;
}

MeshBuildInputs3D Renderer3D::mesh_build_inputs() const {
    return {.bake_cache = _bake_cache, .lightmap_layouts = _lightmap_layouts, .jobs = _renderer->job_system()};
}

Mesh3D Renderer3D::upload_validated_mesh(const MeshData3D& given, const MeshOptions3D& requested) {
    _errors.clear();
    if (!_backend) {
        fail3d(_errors, "Renderer3D::create_mesh", "3D is not available");
        return {};
    }
    return upload_built_mesh(given, build_mesh3d(given, requested, mesh_build_inputs()));
}

Mesh3D Renderer3D::upload_built_mesh(const MeshData3D& given, MeshBuild3D build) {
    _errors.clear();
    _lightmap_layouts_missed += build.layout_missed;
    if (build.bake_refused && !_bake_warned) {
        _bake_warned = true;
        KIN_LOG_WARN("render", "3D: a baked mesh build was refused and is built again (later ones are not logged)");
    }
    if (!build.error.empty()) {
        fail3d(_errors, "Renderer3D::create_mesh", build.error);
        return {};
    }
    const MeshData3D& data = build.unwrapped ? *build.unwrapped : given;
    auto mesh = upload_mesh(data, build.clusters ? build.welded : data,
                            build.chain.count() > 1 ? &build.chain : nullptr, build.clusters);
    if (mesh)
        mesh.backend()->lightmap_layout = std::move(build.layout);
    return mesh;
}

} // namespace kin
