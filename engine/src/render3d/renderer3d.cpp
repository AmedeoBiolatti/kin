#include "explain3d.hpp"
#include "mesh_build3d.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <kin/assets/bake_cache.hpp>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <limits>
#include <string>

namespace kin {

namespace {

// Where 3D isn't available: a render target that shows the background.
class FallbackView final : public IViewBackend3D {
public:
    FallbackView(RenderTarget target, const ViewOptions3D& options) : target(std::move(target)), options(options) {}
    Texture texture() const override { return target.texture(); }
    Vec2i size() const override { return target.size(); }
    u32 samples() const override { return 1; }

    RenderTarget target;
    ViewOptions3D options;
};

Vec2i at_least_one(Vec2i size) {
    return {std::max(1, size.x), std::max(1, size.y)};
}

} // namespace

Renderer3D::Renderer3D(Renderer2D& renderer) : _renderer(&renderer), _backend(renderer.renderer_3d()) {}

RendererCapabilities3D Renderer3D::capabilities() const {
    return _backend ? _backend->capabilities() : RendererCapabilities3D{};
}

Result3D<GpuParticleSystem3D> Renderer3D::create_gpu_particles(const ParticleDesc3D& d, u32 seed) {
    _errors.clear();
    const auto fail = [&](const char* reason) {
        fail3d(_errors, "Renderer3D::create_gpu_particles", reason);
        return Result3D<GpuParticleSystem3D>{std::nullopt, _errors};
    };
    const auto finite3 = [](Vec3f v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    const auto range = [](ParticleRange3D r) { return std::isfinite(r.min) && std::isfinite(r.max) && r.min <= r.max; };
    const auto colour = [](LinearRgb c) { return std::isfinite(c.r) && std::isfinite(c.g) && std::isfinite(c.b); };
    if (!d.max_particles || d.max_particles > 1048576 || !std::isfinite(d.rate) || d.rate < 0 ||
        d.rate > 1048576 * 120.0f || !range(d.lifetime) || d.lifetime.min <= 0 || !range(d.speed) || !range(d.size) ||
        d.size.min < 0 || !range(d.rotation) || !range(d.spin) || !finite3(d.extent) || d.extent.x < 0 ||
        d.extent.y < 0 || d.extent.z < 0 || !finite3(d.velocity_min) || !finite3(d.velocity_max) ||
        !finite3(d.gravity) || !std::isfinite(d.drag) || d.drag < 0 || !std::isfinite(d.wind_influence) ||
        !colour(d.colour_start) || !colour(d.colour_end) ||
        static_cast<u32>(d.shape) > static_cast<u32>(ParticleShape3D::Disc))
        return fail("invalid capacity, emission, ranges or forces");
    for (f32 f : {d.cone_angle,    d.spread,           d.size_start,    d.size_mid,         d.size_end,
                  d.alpha_start,   d.alpha_end,        d.fade_in,       d.colour_variation, d.frames_per_life,
                  d.ground_height, d.bounce,           d.look.axis.x,   d.look.axis.y,      d.look.axis.z,
                  d.look.stretch,  d.look.stretch_min, d.look.softness, d.look.ring,        d.look.soft_distance,
                  d.look.lit})
        if (!std::isfinite(f))
            return fail("non-finite lifetime curve or appearance");
    const u64 frames = u64(std::max(d.look.atlas_columns, 1u)) * std::max(d.look.atlas_rows, 1u);
    if (frames > std::numeric_limits<u32>::max() ||
        static_cast<u32>(d.look.blend) > static_cast<u32>(ParticleBlend3D::Premultiplied) ||
        static_cast<u32>(d.look.facing) > static_cast<u32>(ParticleFacing3D::Flat))
        return fail("invalid atlas or particle appearance enum");
    if (d.look.casts_shadow && (!std::isfinite(d.look.shadow_cutoff) || d.look.shadow_cutoff < 0 ||
                                d.look.shadow_cutoff > 1 || !capabilities().particle_shadows))
        return fail("invalid shadow cutoff or particle shadows unavailable");
    if (!_backend || !_backend->capabilities().gpu_particles)
        return fail("GPU particles are unavailable");
    auto value = _backend->create_gpu_particles(d, seed);
    if (!value)
        return fail("device refused particle resources or texture");
    return result3d(GpuParticleSystem3D{std::move(value)});
}

Status3D Renderer3D::update_gpu_particles(const GpuParticleSystem3D& system, const GpuParticleUpdate3D& u) {
    _errors.clear();
    bool finite = std::isfinite(u.dt) && u.dt >= 0 && u.dt <= ParticleSystem3D::max_catch_up &&
                  std::isfinite(u.wind.x) && std::isfinite(u.wind.y) && std::isfinite(u.wind.z);
    for (float f : u.transform.m)
        finite = finite && std::isfinite(f);
    if (!finite || !system || !_backend || !_backend->update_gpu_particles(system.backend(), u)) {
        fail3d(_errors, "Renderer3D::update_gpu_particles",
               "invalid update, foreign emitter or device recording failure");
        return status3d(false, _errors);
    }
    return status3d(true);
}

// A bake that passed the cache's checksum but is not a build of this kind (a format changed without its version): built
// again, and the new build replaces it.
void Renderer3D::warn_refused_bake(bool restored) {
    if (!restored && !_bake_warned) {
        _bake_warned = true;
        KIN_LOG_WARN("render", "3D: a baked mesh build was refused and is built again (later ones are not logged)");
    }
}

Result3D<Mesh3D> Renderer3D::create_mesh(const MeshData3D& data) {
    auto value = create_mesh_operation(data);
    return result3d(std::move(value), _errors);
}

Mesh3D Renderer3D::create_mesh_operation(const MeshData3D& data) {
    return create_mesh_operation(data, MeshOptions3D{});
}

Result3D<Mesh3D> Renderer3D::create_mesh(const MeshData3D& data, const MeshOptions3D& requested) {
    auto value = create_mesh_operation(data, requested);
    return result3d(std::move(value), _errors);
}

Mesh3D Renderer3D::create_mesh_operation(const MeshData3D& data, const MeshOptions3D& requested) {
    _errors.clear();
    const auto validation = data.validate();
    if (!validation) {
        const auto error = diagnostics3d_text(validation.diagnostics);
        fail3d(_errors, "Renderer3D::create_mesh", error);
        KIN_LOG_WARN_F("render", "3D: mesh not made", (LogFields{{.name = "reason", .value = error}}));
        return {};
    }
    return upload_validated_mesh(data, requested);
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
        BakeKey key{"lightmap-uv3d", 2};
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
    const std::size_t vertices = data.vertices.size();
    const std::size_t indices = data.indices.empty() ? vertices : data.indices.size();
    if (vertices > std::numeric_limits<u32>::max() / sizeof(MeshVertex3D) ||
        indices > std::numeric_limits<u32>::max() / 4) {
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
    if (build.bake_refused)
        warn_refused_bake(false);
    if (!build.error.empty()) {
        fail3d(_errors, "Renderer3D::create_mesh", build.error);
        return {};
    }
    const MeshData3D& data = build.unwrapped ? *build.unwrapped : given;
    const std::size_t vertices = data.vertices.size();
    const std::size_t indices = data.indices.empty() ? vertices : data.indices.size();
    // A mesh with morph targets: made at weights 0 (the backend keeps the vertices where they can be rewritten, and the
    // targets where it can blend them itself), then set to its first weights; the mesh keeps the data on the CPU.
    if (data.morphed()) {
        std::vector<f32> weights = data.morph_weights;
        weights.resize(data.morph_targets.size(), 0.0f);
        return upload_morph_mesh(std::make_shared<const MeshData3D>(data), weights);
    }
    std::shared_ptr<MeshMorphs3D> morphs;
    std::shared_ptr<IMeshBackend3D> backend = _backend->create_mesh(
        build.clusters ? build.welded : data, build.chain.count() > 1 ? &build.chain : nullptr, build.clusters);
    build.welded = {};
    if (!backend) {
        fail3d(_errors, "Renderer3D::create_mesh", "device refused mesh buffers");
        return {};
    }
    backend->lightmap_layout = std::move(build.layout);
    std::shared_ptr<const std::vector<MeshLevelInfo3D>> levels;
    if (build.chain.count() > 1) {
        auto info = std::make_shared<std::vector<MeshLevelInfo3D>>();
        for (const MeshLodLevel3D& level : build.chain.levels) {
            info->push_back({level.triangles, level.error});
        }
        levels = std::move(info);
    }
    std::shared_ptr<const MeshClusterInfo3D> cluster_info;
    if (build.clusters) {
        cluster_info = std::make_shared<const MeshClusterInfo3D>(build.clusters->info());
    }
    return Mesh3D{std::move(backend),        static_cast<u32>(vertices),
                  static_cast<u32>(indices), morphs ? morph_bounds(data) : data.bounds(),
                  std::move(levels),         std::move(cluster_info),
                  data.skin_joint_count(),   std::move(morphs)};
}

std::optional<f32> Renderer3D::exposure(const View3D& view) {
    return _backend && view.backend() ? _backend->read_exposure(*view.backend()) : std::nullopt;
}

Mesh3D Renderer3D::upload_morph_mesh(std::shared_ptr<const MeshData3D> source, std::span<const f32> weights) {
    std::shared_ptr<IMeshBackend3D> backend = _backend->create_mesh(*source, nullptr, nullptr);
    if (!backend) {
        fail3d(_errors, "Renderer3D::create_mesh", "device refused mesh buffers");
        return {};
    }
    auto morphs = std::make_shared<MeshMorphs3D>();
    morphs->weights.assign(source->morph_targets.size(), 0.0f);
    const MeshData3D& data = *source;
    morphs->source = std::move(source);
    Mesh3D mesh{std::move(backend),
                static_cast<u32>(data.vertices.size()),
                static_cast<u32>(data.indices.empty() ? data.vertices.size() : data.indices.size()),
                morph_bounds(data),
                {},
                {},
                data.skin_joint_count(),
                std::move(morphs)};
    if (!apply_morph_weights(mesh, weights)) {
        fail3d(_errors, "Renderer3D::create_mesh", "the device refused the mesh's first morph weights");
        return {};
    }
    return mesh;
}

bool Renderer3D::apply_morph_weights(const Mesh3D& mesh, std::span<const f32> weights) {
    MeshMorphs3D* morphs = mesh.morphs().get();
    if (std::ranges::equal(weights, morphs->weights))
        return true;
    // On the GPU where the backend can, else blended here and uploaded.
    if (!_backend->set_morph_weights(*mesh.backend(), weights)) {
        blend_morph_targets(*morphs->source, weights, morphs->scratch);
        if (!_backend->update_mesh_vertices(*mesh.backend(), morphs->scratch))
            return false;
    }
    morphs->weights.assign(weights.begin(), weights.end());
    return true;
}

Status3D Renderer3D::set_morph_weights(const Mesh3D& mesh, std::span<const f32> weights) {
    _errors.clear();
    const auto fail = [&](const char* reason) {
        fail3d(_errors, "Renderer3D::set_morph_weights", reason);
        return status3d(false, _errors);
    };
    MeshMorphs3D* morphs = mesh.morphs().get();
    if (!mesh.valid() || !morphs)
        return fail("the mesh was not made with morph targets");
    if (weights.size() != morphs->source->morph_targets.size())
        return fail("one weight for each morph target is needed");
    for (const f32 w : weights)
        if (!std::isfinite(w) || w < -1.0f || w > 1.0f)
            return fail("morph weights must be within [-1, 1]");
    if (std::ranges::equal(weights, morphs->weights))
        return status3d(true, _errors);
    if (!_backend || !_backend->capabilities().morph_targets)
        return fail("morph targets are not available on this backend");
    if (!apply_morph_weights(mesh, weights))
        return fail("the device refused the mesh's new vertices");
    return status3d(true, _errors);
}

Result3D<Mesh3D> Renderer3D::copy_mesh(const Mesh3D& mesh) {
    _errors.clear();
    if (!mesh.valid() || !mesh.morphs()) {
        fail3d(_errors, "Renderer3D::copy_mesh", "only a mesh made with morph targets can be copied");
        return result3d(Mesh3D{}, _errors);
    }
    if (!_backend) {
        fail3d(_errors, "Renderer3D::copy_mesh", "3D is not available");
        return result3d(Mesh3D{}, _errors);
    }
    const MeshMorphs3D& from = *mesh.morphs();
    // A copy of the backend's own (sharing what it can) at weights 0, else made again from the shared data.
    if (std::shared_ptr<IMeshBackend3D> backend = _backend->copy_mesh(*mesh.backend())) {
        auto morphs = std::make_shared<MeshMorphs3D>();
        morphs->source = from.source;
        morphs->weights.assign(from.weights.size(), 0.0f);
        Mesh3D copy{std::move(backend),      mesh.vertex_count(), mesh.index_count(), mesh.bounds(), {}, {},
                    mesh.skin_joint_count(), std::move(morphs)};
        if (!apply_morph_weights(copy, from.weights)) {
            fail3d(_errors, "Renderer3D::copy_mesh", "the device refused the copy's morph weights");
            return result3d(Mesh3D{}, _errors);
        }
        return result3d(std::move(copy), _errors);
    }
    Mesh3D copy = upload_morph_mesh(from.source, from.weights);
    return result3d(std::move(copy), _errors);
}

Result3D<View3D> Renderer3D::create_view(Vec2i size, const ViewOptions3D& options) {
    auto value = create_view_operation(size, options);
    return result3d(std::move(value), _errors);
}

View3D Renderer3D::create_view_operation(Vec2i size, const ViewOptions3D& options) {
    _errors.clear();
    size = at_least_one(size);
    if (!std::isfinite(options.render_scale) || options.render_scale < 0.5f || options.render_scale > 1.0f ||
        (options.render_scale < 1.0f && (!_backend || !_backend->capabilities().temporal_upscaling))) {
        fail3d(_errors, "Renderer3D::create_view",
               "render_scale must be in [0.5, 1]; below 1 requires native temporal upscaling support");
        return {};
    }
    if (!std::isfinite(options.temporal_history_scale) || options.temporal_history_scale < 1.0f ||
        options.temporal_history_scale > 2.0f ||
        (options.temporal_history_scale > 1.0f && options.render_scale == 1.0f)) {
        fail3d(_errors, "Renderer3D::create_view",
               "temporal_history_scale must be in [1, 2]; above 1 requires render_scale below 1");
        return {};
    }
    const AutoExposure3D& a = options.auto_exposure;
    if (a.enabled && !(std::isfinite(a.key) && a.key > 0 && std::isfinite(a.min_ev) && std::isfinite(a.max_ev) &&
                       a.min_ev <= a.max_ev && std::isfinite(a.compensation_ev) && std::isfinite(a.speed_up) &&
                       a.speed_up >= 0 && std::isfinite(a.speed_down) && a.speed_down >= 0 && a.low >= 0 &&
                       a.low <= a.high && a.high <= 1 && a.centre_weight >= 0 && a.centre_weight <= 1)) {
        fail3d(_errors, "Renderer3D::create_view",
               "auto exposure needs a positive key, min_ev <= max_ev, nonnegative speeds, 0 <= low <= high <= 1 and "
               "a centre weight in [0, 1]");
        return {};
    }
    if (_backend) {
        View3D result{_backend->create_view(size, options)};
        if (!result)
            fail3d(_errors, "Renderer3D::create_view", "device refused view targets");
        return result;
    }
    RenderTarget target = _renderer->create_render_target(size);
    if (!target.valid()) {
        fail3d(_errors, "Renderer3D::create_view", "fallback target creation failed");
        return {};
    }
    return View3D{std::make_shared<FallbackView>(std::move(target), options)};
}

bool Renderer3D::can_render_part(const View3D& view, const Scene3D& scene) const {
    return _backend && view.backend() && _backend->renders_part(*view.backend(), scene, nullptr);
}
bool Renderer3D::can_render_part(const View3D& view, const Scene3D& scene, const View3D& lit_by) const {
    return _backend && view.backend() && lit_by.backend() &&
           _backend->renders_part(*view.backend(), scene, lit_by.backend());
}

Status3D Renderer3D::set_view_effects(View3D& view, const ViewEffects3D& effects) {
    _errors.clear();
    const auto* error = _backend && view.backend() ? _backend->set_view_effects(*view.backend(), effects)
                                                   : "missing backend or invalid view";
    if (error)
        fail3d(_errors, "Renderer3D::set_view_effects", error);
    return status3d(!error, _errors);
}

Status3D Renderer3D::resize(View3D& view, Vec2i size) {
    auto value = resize_operation(view, size);
    return status3d(std::move(value), _errors);
}

bool Renderer3D::resize_operation(View3D& view, Vec2i size) {
    _errors.clear();
    size = at_least_one(size);
    if (!view.valid()) {
        return fail3d(_errors, "Renderer3D::resize", "invalid view");
    }
    if (view.size() == size) {
        return true;
    }
    if (auto* fallback = dynamic_cast<FallbackView*>(view.backend())) {
        RenderTarget target = _renderer->create_render_target(size);
        if (!target.valid()) {
            return fail3d(_errors, "Renderer3D::resize", "fallback target creation failed");
        }
        fallback->target = std::move(target);
        return true;
    }
    if (_backend && _backend->resize_view(*view.backend(), size))
        return true;
    return fail3d(_errors, "Renderer3D::resize", "device refused view resize");
}

Texture Renderer3D::create_map_array(Vec2i size, std::span<const u8* const> layers) {
    if (!_backend || size.x <= 0 || size.y <= 0 || layers.empty())
        return {};
    return _backend->create_map_array(size, layers);
}

Result3D<MaterialInputs3D> Renderer3D::create_material_inputs(const MaterialShader3D& shader,
                                                              std::span<const Texture> textures,
                                                              std::span<const DataBuffer> buffers) {
    _errors.clear();
    if (!_backend || !_backend->capabilities().material_inputs) {
        fail3d(_errors, "Renderer3D::create_material_inputs", "material inputs unavailable on this backend");
        return {std::nullopt, _errors};
    }
    if (!shader || textures.size() > max_material_input_textures3d || buffers.size() > max_material_input_buffers3d) {
        fail3d(_errors, "Renderer3D::create_material_inputs", "invalid shader or excessive input count");
        return {std::nullopt, _errors};
    }
    auto result = _backend->create_material_inputs(shader, textures, buffers);
    if (!result)
        _errors = result.diagnostics;
    return result;
}

Result3D<PickResult3D> Renderer3D::pick(View3D& view, Vec2i pixel) {
    auto value = pick_operation(view, pixel);
    return result3d(std::move(value), _errors);
}

PickResult3D Renderer3D::pick_operation(View3D& view, Vec2i pixel) {
    _errors.clear();
    if (!view.valid() || !_backend || dynamic_cast<FallbackView*>(view.backend())) {
        fail3d(_errors, "Renderer3D::pick", "picking requires a valid 3D view");
        return {};
    }
    auto picked = _backend->pick(*view.backend(), pixel);
    const bool success = picked.ok();
    _errors = std::move(picked.diagnostics);
    if (!success) {
        if (_errors.empty())
            fail3d(_errors, "Renderer3D::pick", "backend picking failed");
        return {};
    }
    return *picked.value;
}

Result3D<bool> Renderer3D::read_cluster_picks(View3D& view, std::vector<ClusterPick3D>& out) {
    auto value = read_cluster_picks_operation(view, out);
    return result3d(std::move(value), _errors);
}

bool Renderer3D::read_cluster_picks_operation(View3D& view, std::vector<ClusterPick3D>& out) {
    _errors.clear();
    out.clear();
    if (!view.valid() || !_backend || dynamic_cast<FallbackView*>(view.backend())) {
        return fail3d(_errors, "Renderer3D::read_cluster_picks", "operation requires a valid 3D view");
    }
    return _backend->read_cluster_picks(*view.backend(), out);
}

Result3D<bool> Renderer3D::read_cluster_draws(View3D& view, std::vector<ClusterDraw3D>& out) {
    auto value = read_cluster_draws_operation(view, out);
    return result3d(std::move(value), _errors);
}

bool Renderer3D::read_cluster_draws_operation(View3D& view, std::vector<ClusterDraw3D>& out) {
    _errors.clear();
    out.clear();
    if (!view.valid() || !_backend || dynamic_cast<FallbackView*>(view.backend())) {
        return fail3d(_errors, "Renderer3D::read_cluster_draws", "operation requires a valid 3D view");
    }
    return _backend->read_cluster_draws(*view.backend(), out);
}

Result3D<bool> Renderer3D::read_gi_scene(View3D& view, GiScene3D& out) {
    auto value = read_gi_scene_operation(view, out);
    return result3d(std::move(value), _errors);
}

bool Renderer3D::read_gi_scene_operation(View3D& view, GiScene3D& out) {
    _errors.clear();
    out = {};
    if (!view.valid() || !_backend || dynamic_cast<FallbackView*>(view.backend())) {
        return fail3d(_errors, "Renderer3D::read_gi_scene", "operation requires a valid 3D view");
    }
    return _backend->read_gi_scene(*view.backend(), out);
}

Status3D Renderer3D::warm_up(View3D& view, const Scene3D& scene) {
    auto value = warm_up_operation(view, scene);
    return status3d(std::move(value), _errors);
}

bool Renderer3D::warm_up_operation(View3D& view, const Scene3D& scene) {
    _errors.clear();
    if (!view.valid()) {
        return fail3d(_errors, "Renderer3D::warm_up", "operation requires a valid view");
    }
    if (!scene.diagnostics().empty()) {
        _errors = scene.diagnostics();
        return false;
    }
    if (const auto* overlay = scene.overlay_if_any(); overlay && !overlay->diagnostics().empty()) {
        _errors = overlay->diagnostics();
        return false;
    }
    if (dynamic_cast<FallbackView*>(view.backend()))
        return true;
    if (_backend && _backend->warm_up(*view.backend(), scene))
        return true;
    return fail3d(_errors, "Renderer3D::warm_up", "GPU warm-up failed");
}

Status3D Renderer3D::render(View3D& view, const Scene3D& scene) {
    auto value = render_operation(view, scene, nullptr);
    return status3d(std::move(value), _errors);
}
Status3D Renderer3D::render(View3D& view, const Scene3D& scene, const View3D& lit_by) {
    auto value = render_operation(view, scene, &lit_by);
    return status3d(std::move(value), _errors);
}

Status3D Renderer3D::render_geometry(const GeometryTargets3D& targets, const Scene3D& scene) {
    _errors.clear();
    _stats = {};
    const auto fail = [&](const char* message) {
        fail3d(_errors, "Renderer3D::render_geometry", message);
        return status3d(false, _errors);
    };
    if (!_backend || !_backend->capabilities().geometry_pass)
        return fail("standalone geometry passes are unavailable on this backend");
    if (!targets.depth || !targets.normals || targets.depth.format() != TextureFormat::Depth32Float ||
        targets.normals.format() != TextureFormat::Rg16Float || targets.depth.size() != targets.normals.size() ||
        targets.depth.size().x <= 0 || targets.depth.size().y <= 0)
        return fail("requires matching D32F depth and RG16F normal render attachments");
    if (!scene.diagnostics().empty()) {
        _errors = scene.diagnostics();
        return status3d(false, _errors);
    }
    const auto start = std::chrono::steady_clock::now();
    const bool drawn = _backend->render_geometry(targets, scene, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!drawn)
        return fail("geometry inputs are incompatible with this renderer, or GPU recording failed");
    return status3d(true, _errors);
}

Result3D<PreparedScene3D> Renderer3D::prepare(const Scene3D& scene, const PrepareOptions3D& options) {
    _errors.clear();
    _stats = {};
    if (!_backend || !_backend->capabilities().shared_preparation) {
        fail3d(_errors, "Renderer3D::prepare", "shared preparation is unavailable on this backend");
        return {std::nullopt, _errors};
    }
    if (!scene.diagnostics().empty()) {
        _errors = scene.diagnostics();
        return {std::nullopt, _errors};
    }
    if (const auto* overlay = scene.overlay_if_any(); overlay && !overlay->diagnostics().empty()) {
        _errors = overlay->diagnostics();
        return {std::nullopt, _errors};
    }
    const auto start = std::chrono::steady_clock::now();
    auto prepared = _backend->prepare(scene, options, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!prepared) {
        fail3d(_errors, "Renderer3D::prepare", "incompatible scene inputs or preparation CPU budget exceeded");
        return {std::nullopt, _errors};
    }
    return result3d(PreparedScene3D{std::move(prepared)});
}
Status3D Renderer3D::render_prepared(View3D& view, const PreparedScene3D& prepared) {
    _errors.clear();
    _stats = {};
    const auto start = std::chrono::steady_clock::now();
    const bool ok = _backend && view && prepared.backend() &&
                    _backend->render_prepared(*view.backend(), *prepared.backend(), _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!ok)
        fail3d(_errors, "Renderer3D::render",
               "invalid, edited, expired or foreign prepared submission, or GPU recording failed");
    return status3d(ok, _errors);
}
Status3D Renderer3D::render_geometry_prepared(const GeometryTargets3D& targets, const PreparedScene3D& prepared) {
    _errors.clear();
    _stats = {};
    const auto start = std::chrono::steady_clock::now();
    const bool ok = _backend && prepared.backend() && targets.depth && targets.normals &&
                    targets.depth.format() == TextureFormat::Depth32Float &&
                    targets.normals.format() == TextureFormat::Rg16Float &&
                    targets.depth.size() == targets.normals.size() &&
                    _backend->render_geometry_prepared(targets, *prepared.backend(), _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!ok)
        fail3d(_errors, "Renderer3D::render_geometry",
               "invalid, edited, expired or foreign prepared submission/targets, or GPU recording failed");
    return status3d(ok, _errors);
}

Status3D Renderer3D::render_visibility(const VisibilityTargets3D& targets, const PreparedScene3D& prepared,
                                       const VisibilityOptions3D& options) {
    _errors.clear();
    _stats = {};
    const auto fail = [&](const char* message) {
        fail3d(_errors, "Renderer3D::render_visibility", message);
        return status3d(false, _errors);
    };
    if (!_backend || !_backend->capabilities().visibility_pass)
        return fail("standalone visibility passes are unavailable on this backend");
    if (options.target_id == ~0u ||
        (options.ignored_id && (*options.ignored_id == ~0u || *options.ignored_id == options.target_id)))
        return fail("target and ignored IDs must be distinct and cannot be UINT32_MAX");
    if (!targets.depth || !targets.mask || targets.depth.format() != TextureFormat::Depth32Float ||
        targets.mask.format() != TextureFormat::Rgba16Float || targets.depth.size() != targets.mask.size() ||
        targets.depth.size().x <= 0 || targets.depth.size().y <= 0)
        return fail("requires matching D32F depth and RGBA16F mask render attachments");
    const auto start = std::chrono::steady_clock::now();
    const bool ok = prepared.backend() && _backend->render_visibility(targets, *prepared.backend(), options, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!ok)
        return fail("invalid, edited, expired or foreign prepared submission/targets, or GPU recording failed");
    return status3d(true, _errors);
}

Result3D<SunShadow3D> Renderer3D::render_sun_shadow(const Texture& depth, const PreparedScene3D& prepared,
                                                    Vec2i receiver) {
    _errors.clear();
    _stats = {};
    if (!_backend || !_backend->capabilities().sun_shadow_pass) {
        fail3d(_errors, "Renderer3D::render_sun_shadow", "sun shadow operation unavailable on this backend");
        return {std::nullopt, _errors};
    }
    if (!prepared.backend() || !depth || depth.format() != TextureFormat::Depth32Float || depth.array_layers() < 1 ||
        depth.array_layers() > max_shadow_cascades || depth.size().x != depth.size().y || receiver.x <= 0 ||
        receiver.y <= 0) {
        fail3d(_errors, "Renderer3D::render_sun_shadow",
               "requires prepared data, a square D32F array (1..4 layers) and positive receiver extent");
        return {std::nullopt, _errors};
    }
    const auto start = std::chrono::steady_clock::now();
    auto result = _backend->render_sun_shadow(depth, *prepared.backend(), receiver, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!result)
        _errors = result.diagnostics;
    return result;
}
Result3D<LocalShadows3D> Renderer3D::render_local_shadows(const Texture& depth, const PreparedScene3D& prepared,
                                                          std::span<const LocalShadowRequest3D> requests,
                                                          Vec2i receiver) {
    _errors.clear();
    _stats = {};
    if (!_backend || !_backend->capabilities().local_shadow_pass) {
        fail3d(_errors, "Renderer3D::render_local_shadows", "local shadow operation unavailable on this backend");
        return {std::nullopt, _errors};
    }
    if (!prepared.backend() || !depth || depth.format() != TextureFormat::Depth32Float || !depth.array_layers() ||
        depth.array_layers() > max_local_shadow_layers || depth.size().x != depth.size().y || receiver.x <= 0 ||
        receiver.y <= 0 || requests.size() > max_spot_shadow_maps + max_point_shadow_maps) {
        fail3d(_errors, "Renderer3D::render_local_shadows",
               "requires prepared data, a square D32F array, bounded requests and positive receiver extent");
        return {std::nullopt, _errors};
    }
    const auto start = std::chrono::steady_clock::now();
    auto result = _backend->render_local_shadows(depth, *prepared.backend(), requests, receiver, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!result)
        _errors = result.diagnostics;
    return result;
}

Status3D Renderer3D::render_surface(const SurfaceTargets3D& targets, const PreparedScene3D& prepared,
                                    const SurfaceOptions3D& options) {
    _errors.clear();
    _stats = {};
    if (!_backend || !_backend->capabilities().surface_pass) {
        fail3d(_errors, "Renderer3D::render_surface", "surface operation unavailable on this backend");
        return status3d(false, _errors);
    }
    if (options.stage != SurfaceStage3D::All && options.stage != SurfaceStage3D::Opaque &&
        options.stage != SurfaceStage3D::Transparent) {
        fail3d(_errors, "Renderer3D::render_surface", "invalid surface stage");
        return status3d(false, _errors);
    }
    if ((options.stage != SurfaceStage3D::All && !_backend->capabilities().surface_stages) ||
        (options.particles && !_backend->capabilities().surface_particles) ||
        (options.soft_depth && !_backend->capabilities().surface_soft_particles)) {
        fail3d(_errors, "Renderer3D::render_surface", "requested surface stage/particle feature unavailable");
        return status3d(false, _errors);
    }
    if ((options.particles && options.stage == SurfaceStage3D::Opaque) || (options.soft_depth && !options.particles) ||
        (options.colour_input && options.stage != SurfaceStage3D::Transparent)) {
        fail3d(_errors, "Renderer3D::render_surface",
               "particles require All/Transparent; colour_input requires Transparent; soft_depth requires particles");
        return status3d(false, _errors);
    }
    const auto start = std::chrono::steady_clock::now();
    const auto& colour = targets.linear_colour ? targets.linear_colour : targets.colour.texture();
    const bool ok = prepared.backend() && bool(targets.colour) != bool(targets.linear_colour) && colour &&
                    (!targets.linear_colour || targets.linear_colour.format() == TextureFormat::Rgba16Float) &&
                    targets.depth && targets.depth.format() == TextureFormat::Depth32Float &&
                    !targets.depth.array_layers() && colour.size() == targets.depth.size() &&
                    _backend->render_surface(targets, *prepared.backend(), options, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!ok)
        fail3d(
            _errors, "Renderer3D::render_surface",
            "incompatible/expired inputs, missing separate depth for soft particles, or GPU surface recording failed");
    return status3d(ok, _errors);
}

Status3D Renderer3D::render_bloom(const BloomTargets3D& targets, const Texture& source, const BloomOptions3D& options) {
    _errors.clear();
    _stats = {};
    const auto fail = [&](const char* reason) {
        fail3d(_errors, "Renderer3D::render_bloom", reason);
        return status3d(false, _errors);
    };
    if (!_backend || !_backend->capabilities().bloom_pass)
        return fail("bloom operation unavailable on this backend");
    if (!std::isfinite(options.threshold) || options.threshold < 0)
        return fail("threshold must be finite and nonnegative");
    const auto start = std::chrono::steady_clock::now();
    const bool ok = _backend->render_bloom(targets, source, options, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    return ok ? status3d(true, _errors) : fail("incompatible bloom inputs/attachments or GPU recording failed");
}

Status3D Renderer3D::render_output(const RenderTarget& target, const Texture& source, const OutputOptions3D& options) {
    _errors.clear();
    _stats = {};
    const auto fail = [&](const char* reason) {
        fail3d(_errors, "Renderer3D::render_output", reason);
        return status3d(false, _errors);
    };
    if (!_backend || !_backend->capabilities().output_pass)
        return fail("output operation unavailable on this backend");
    if (!std::isfinite(options.exposure) || options.exposure < 0 || !std::isfinite(options.bloom_strength) ||
        options.bloom_strength < 0 || (options.bloom_strength > 0 && !options.bloom))
        return fail("requires finite nonnegative exposure/bloom strength and bloom for positive strength");
    const auto start = std::chrono::steady_clock::now();
    const bool ok = _backend->render_output(target, source, options, _stats);
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    return ok ? status3d(true, _errors) : fail("incompatible output inputs/target or GPU recording failed");
}

bool Renderer3D::render_operation(View3D& view, const Scene3D& scene, const View3D* lit_by) {
    _errors.clear();
    _stats = {};
    if (!view.valid()) {
        return fail3d(_errors, "Renderer3D::render", "invalid view");
    }
    if (!scene.diagnostics().empty()) {
        _errors = scene.diagnostics();
        return false;
    }
    if (const auto* overlay = scene.overlay_if_any(); overlay && !overlay->diagnostics().empty()) {
        _errors = overlay->diagnostics();
        return false;
    }
    if (!scene.gpu_particle_draws().empty() && !capabilities().gpu_particles)
        return fail3d(_errors, "Renderer3D::render", "GPU particles are unavailable on this backend");
    _notes = {};
    if (_backend)
        explain3d(scene, view.backend()->options(), capabilities(), _renderer->hdr(), _notes);
    for (const FeatureNote3D& n : _notes.all())
        _stats.inactive_features |= 1u << static_cast<u32>(n.feature);
    const auto start = std::chrono::steady_clock::now();
    bool drawn = false;
    if (auto* fallback = dynamic_cast<FallbackView*>(view.backend())) {
        if (!_warned) {
            KIN_LOG_WARN_F("render", "3D: not available, views show their background",
                           (LogFields{{.name = "backend", .value = std::string{_renderer->backend_name()}}}));
            _warned = true;
        }
        _renderer->push_render_target(fallback->target);
        _renderer->clear(fallback->options.background);
        _renderer->pop_render_target();
        drawn = true;
    } else if (_backend) {
        try {
            drawn = lit_by && lit_by->backend()
                        ? _backend->render_lit_by(*view.backend(), scene, *lit_by->backend(), _stats)
                        : _backend->render(*view.backend(), scene, _stats);
        } catch (const std::exception& error) { // a buffer or a texture the device had no memory for
            return fail3d(_errors, "Renderer3D::render", error.what());
        }
    }
    _stats.cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!drawn) {
        const char* why = _backend ? _backend->refusal() : nullptr;
        fail3d(_errors, "Renderer3D::render",
               why        ? why
               : _backend ? "device refused scene rendering"
                          : "3D is not available");
    }
    return drawn;
}

Diagnostics3D Renderer3D::explain(const View3D& view, const Scene3D& scene) const {
    FeatureNotes3D notes;
    if (view.valid())
        explain3d(scene, view.backend()->options(), capabilities(), _renderer->hdr(), notes);
    Diagnostics3D out;
    for (const FeatureNote3D& n : notes.all())
        out.push_back(std::string(feature_name3d(n.feature)) + ": " + n.why);
    return out;
}

} // namespace kin
