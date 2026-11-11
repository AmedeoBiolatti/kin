#include "gpu_native_ray_scene.hpp"

#include "gpu_native_ray_pool.hpp"
#include "gpu_native_ray_resources.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_vulkan_timing.hpp"

#include <cmath>
#include <cstring>

namespace kin::gpu {
namespace native_ray {
struct Dispatch;
struct ShadowConstants {
    Mat4f inverse_view_projection;
    Vec4f toward_distance;
    Vec4f offset_min;
};
static_assert(sizeof(ShadowConstants) == 96);
ShadowConstants shadow_constants(Vec2i extent, const NativeRayShadow& shadow) {
    native_require(extent.x > 0 && extent.y > 0, "native shadow extent");
    const auto vp = shadow.camera.view_projection(float(extent.x) / extent.y);
    for (float value : vp.m)
        native_require(std::isfinite(value), "non-finite native shadow camera");
    native_require(std::isfinite(vp.determinant()) && vp.determinant() != 0, "singular native shadow camera");
    const auto inverse = vp.inverse();
    for (float value : inverse.m)
        native_require(std::isfinite(value), "invalid native shadow inverse camera");
    const float direction_length = length(shadow.toward_light);
    native_require(std::isfinite(direction_length) && direction_length > 0, "invalid native light direction");
    native_require(std::isfinite(shadow.max_distance) && std::isfinite(shadow.min_distance) &&
                       std::isfinite(shadow.normal_offset) && shadow.min_distance >= 0 &&
                       shadow.max_distance > shadow.min_distance && shadow.normal_offset >= 0,
                   "invalid native shadow distance or offset");
    const auto toward = shadow.toward_light / direction_length;
    return {inverse,
            {toward.x, toward.y, toward.z, shadow.max_distance},
            {shadow.normal_offset, shadow.min_distance, 0, 0}};
}
struct Dispatch {
    ShadowConstants shadow;
    std::shared_ptr<Snapshot> snapshot;
    std::shared_ptr<Pool> pool;
    std::shared_ptr<NativeGpuResource> pool_owner;
    std::shared_ptr<Descriptor> descriptor;
    std::shared_ptr<NativeRaySceneStats> stats;
    std::vector<std::shared_ptr<Blas>> builds;
    std::shared_ptr<NativeGpuTimestamp> timestamps;
    u64 generation = 0;
    bool active = false, submitted = false;
    ~Dispatch() { cleanup(); }
    void cleanup() noexcept {
        builds.clear();
        timestamps.reset();
        snapshot.reset();
        descriptor.reset();
        pool_owner.reset();
        pool.reset();
        active = false;
    }
    static void release(void* p) noexcept { static_cast<Dispatch*>(p)->cleanup(); }
    static void publish(void* p) noexcept {
        auto& d = *static_cast<Dispatch*>(p);
        d.submitted = true;
        for (auto& mesh : d.builds) {
            mesh->built = true;
            ++d.stats->blas_builds;
        }
        if (!d.snapshot->built) {
            d.snapshot->built = true;
            ++d.stats->tlas_builds;
        }
    }
    static bool callback(const KinVkContext*, const KinVkOutput* out, void* user) noexcept {
        KIN_PROFILE_SCOPE("ray.commands");
        auto& d = *static_cast<Dispatch*>(user);
        auto& gpu = *d.pool->pipeline.gpu;
        gpu.write_set(d.descriptor->set, d.snapshot->handle, *out);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        if (d.timestamps) {
            d.timestamps->sample.blas_builds = u32(d.builds.size());
            d.timestamps->sample.tlas_builds = !d.snapshot->built;
            if (!d.builds.empty())
                d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Blas, false);
        }
        for (auto& blas : d.builds) {
            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = blas->count;
            const auto* ranges = &range;
            gpu.vkCmdBuildAccelerationStructuresKHR(out->commands, 1, &blas->build, &ranges);
        }
        if (!d.builds.empty())
            gpu.vkCmdPipelineBarrier(out->commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                     VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, nullptr,
                                     0, nullptr);
        if (!d.snapshot->built) {
            if (d.timestamps) {
                if (!d.builds.empty())
                    d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Blas, true);
                d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Tlas, false);
            }
            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = static_cast<u32>(d.snapshot->instances.size());
            const auto* ranges = &range;
            gpu.vkCmdBuildAccelerationStructuresKHR(out->commands, 1, &d.snapshot->build, &ranges);
            gpu.vkCmdPipelineBarrier(out->commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        }
        if (d.timestamps) {
            if (!d.snapshot->built)
                d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Tlas, true);
            else if (!d.builds.empty())
                d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Blas, true);
            d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Rays, false);
        }
        gpu.vkCmdBindPipeline(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.pipeline);
        gpu.vkCmdBindDescriptorSets(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.layout, 0, 1, &d.descriptor->set,
                                    0, nullptr);
        gpu.vkCmdPushConstants(out->commands, gpu.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(d.shadow), &d.shadow);
        gpu.vkCmdDispatch(out->commands, (out->width + 7) / 8, (out->height + 7) / 8, 1);
        if (d.timestamps)
            d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Rays, true);
        return true;
    }
};
bool unsubmitted(const Pending& pending) {
    auto d = pending.dispatch.lock();
    return d && d->active && d->generation == pending.generation && !d->submitted;
}
double determinant(const Mat4f& m) {
    for (float value : m.m)
        native_require(std::isfinite(value), "non-finite native instance transform");
    native_require(m.at(3, 0) == 0 && m.at(3, 1) == 0 && m.at(3, 2) == 0 && m.at(3, 3) == 1,
                   "native instance transform must be affine");
    const double det = double(m.at(0, 0)) * (double(m.at(1, 1)) * m.at(2, 2) - double(m.at(1, 2)) * m.at(2, 1)) -
                       double(m.at(0, 1)) * (double(m.at(1, 0)) * m.at(2, 2) - double(m.at(1, 2)) * m.at(2, 0)) +
                       double(m.at(0, 2)) * (double(m.at(1, 0)) * m.at(2, 1) - double(m.at(1, 1)) * m.at(2, 0));
    native_require(det != 0 && std::isfinite(det), "singular native instance transform");
    return det;
}
} // namespace native_ray
using namespace native_ray;
struct NativeRayScene::State {
    GpuDevice* device;
    SharedDevice alive;
    NativeRaySceneLimits limits;
    std::shared_ptr<NativeRayBudget> budget = std::make_shared<NativeRayBudget>();
    std::shared_ptr<NativeRaySceneStats> stats = std::make_shared<NativeRaySceneStats>();
    Pipeline pipeline;
    std::vector<MeshEntry> cache, entries;
    struct Copy {
        std::shared_ptr<GpuMesh3D> mesh;
        Mat4f transform;
        bool double_sided;
        double det;
    };
    std::vector<Copy> copies;
    std::vector<const GpuMesh3D*> wanted;
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    std::shared_ptr<Snapshot> current;
    std::shared_ptr<Pool> pool;
    std::shared_ptr<NativeGpuResource> pool_owner;
    struct Recording {
        std::shared_ptr<Dispatch> dispatch;
        std::shared_ptr<NativeGpuResource> owner;
    };
    std::vector<Recording> recordings;
    State(GpuDevice& d, std::span<const u8> shader, NativeRaySceneLimits options)
        : device(&d), alive(d.shared()), limits(options) {
        native_require(options.meshes && options.instances && options.instances <= 0xffffff && options.bytes,
                       "native scene limits");
        budget->limit = options.bytes;
        pipeline.gpu = std::make_shared<NativeRayResources>(d.handle(), 0, budget);
        pipeline.gpu->init_pipeline(shader, false, sizeof(ShadowConstants));
        pipeline.owner =
            d.own_native(pipeline.gpu, [](void* p) noexcept { static_cast<NativeRayResources*>(p)->cleanup(); });
        cache.reserve(options.meshes);
        entries.reserve(options.meshes);
        wanted.reserve(options.meshes);
        copies.reserve(options.instances);
        instances.reserve(options.instances);
        recordings.reserve(Pool::recordings);
    }
    bool valid() const { return alive && *alive && device->handle() == *alive && pipeline.owner->get(); }
    void collect() {
        // The frame/retirement queue retains this owner until completion or cancellation.
        for (auto& recording : recordings)
            if (recording.owner.use_count() == 1)
                recording.dispatch->cleanup();
        if (pool)
            pool->collect();
    }
    Recording& add_recording() {
        native_require(recordings.size() < Pool::recordings, "native recording slot budget exhausted");
        auto dispatch = std::make_shared<Dispatch>();
        dispatch->builds.reserve(limits.meshes);
        dispatch->stats = stats;
        auto owner = device->own_native(dispatch, Dispatch::release, Dispatch::publish);
        return recordings.emplace_back(std::move(dispatch), std::move(owner));
    }
    Recording& recording() {
        for (auto& recording : recordings)
            if (recording.owner.use_count() == 1) {
                recording.dispatch->cleanup();
                return recording;
            }
        return add_recording();
    }
};
NativeRayScene::NativeRayScene(GpuDevice& device, const char* shader, NativeRaySceneLimits limits)
    : NativeRayScene(device, NativeRayResources::read_shader(shader), limits) {}
NativeRayScene::NativeRayScene(GpuDevice& device, std::span<const u8> shader, NativeRaySceneLimits limits)
    : _state(std::make_unique<State>(device, shader, limits)) {}
NativeRayScene::~NativeRayScene() = default;
bool NativeRayScene::validate_shadow(Vec2i extent, const NativeRayShadow& shadow, std::string& error) {
    error.clear();
    try {
        (void)shadow_constants(extent, shadow);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
void NativeRayScene::clear() {
    auto& state = *_state;
    state.current.reset();
    state.cache.clear();
    state.copies.clear();
    state.entries.clear();
    state.instances.clear();
    state.recordings.clear();
    state.pool_owner.reset();
    state.pool.reset();
    state.stats->instances = 0;
}
NativeRaySceneStats NativeRayScene::stats() const {
    auto result = *_state->stats;
    result.blas_fast_build =
        _state->cache.empty()
            ? _state->limits.blas_fast_build
            : bool(_state->cache.front().blas->build.flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR);
    result.native_bytes = _state->budget->used;
    result.peak_native_bytes = _state->budget->peak;
    result.buffer_allocations = _state->budget->allocations;
    result.buffer_frees = _state->budget->frees;
    result.cached_meshes = static_cast<u32>(_state->cache.size());
    return result;
}
bool NativeRayScene::prepare(const Scene3D& scene, std::string& error) {
    KIN_PROFILE_SCOPE("ray.prepare");
    auto& state = *_state;
    error.clear();
    auto& copies = state.copies;
    auto& wanted = state.wanted;
    auto& entries = state.entries;
    auto& instances = state.instances;
    copies.clear();
    wanted.clear();
    entries.clear();
    instances.clear();
    try {
        native_require(state.valid(), "native scene device is unavailable or moved");
        state.device->retire_native();
        state.collect();
        native_require(scene.diagnostics().empty(), "native scene has rejected source submissions");
        for (const auto& particles : scene.particle_draws())
            native_require(!particles.count || !particles.look.casts_shadow, "native particle casters unsupported");
        if (const auto* overlay = scene.overlay_if_any())
            for (const auto& draw : overlay->draws())
                native_require(!draw.count || !draw.material.casts_shadow, "native overlay casters unsupported");
        for (const auto& draw : scene.draws()) {
            if (!draw.material.casts_shadow || !draw.count)
                continue;
            native_require(
                draw.material.blend == Blend3D::Opaque && !draw.material.shader && !draw.material.surface,
                "native caster requires a stock opaque material (cutout/transparency/custom surfaces unsupported)");
            native_require(!draw.skinned && !draw.mesh.skinned() && !draw.mesh.morph_target_count(),
                           "native skinned/morphed casters unsupported");
            native_require(draw.clip != DrawClip3D::whole_if_cut, "native portal-conditional caster unsupported");
            auto mesh = std::dynamic_pointer_cast<GpuMesh3D>(draw.mesh.backend());
            native_require(mesh && mesh->device && *mesh->device == *state.alive && !mesh->dynamic &&
                               !mesh->gi_triangles.empty(),
                           "native caster is foreign, dynamic or lacks retained level-zero triangles");
            auto rows = draw.batch ? draw.batch.instances() : scene.instances();
            native_require(draw.first <= rows.size() && draw.count <= rows.size() - draw.first,
                           "native instance range");
            native_require(draw.count <= state.limits.instances - copies.size(), "native instance budget exhausted");
            if (std::find(wanted.begin(), wanted.end(), mesh.get()) == wanted.end())
                wanted.push_back(mesh.get());
            native_require(wanted.size() <= state.limits.meshes, "native mesh budget exhausted");
            for (u32 i = 0; i < draw.count; ++i) {
                const auto& m = rows[draw.first + i].transform;
                copies.push_back({mesh, m, draw.material.double_sided, determinant(m)});
            }
        }
        // No camera/frustum/group bounds enter this collector: off-screen casters stay present.
        std::erase_if(state.cache, [&](const MeshEntry& entry) {
            return entry.mesh.expired() || std::find(wanted.begin(), wanted.end(), entry.key) == wanted.end();
        });
        if (!state.pool) {
            auto pool = std::make_shared<Pool>(*state.alive, state.budget, state.pipeline, state.limits, state.stats);
            state.pool_owner =
                state.device->own_native(pool, [](void* p) noexcept { static_cast<Pool*>(p)->cleanup(); });
            state.pool = std::move(pool);
            // Eight pending native submissions plus the recording currently being prepared.
            while (state.recordings.size() < 9)
                state.add_recording();
        }
        for (const auto& copy : copies) {
            auto found = std::find_if(state.cache.begin(), state.cache.end(),
                                      [&](const MeshEntry& entry) { return entry.key == copy.mesh.get(); });
            if (found != state.cache.end() &&
                (found->serial != copy.mesh->serial || found->content != copy.mesh->content)) {
                state.cache.erase(found);
                found = state.cache.end();
            }
            if (found == state.cache.end()) {
                MeshEntry entry;
                entry.key = copy.mesh.get();
                entry.mesh = copy.mesh;
                entry.serial = copy.mesh->serial;
                entry.content = copy.mesh->content;
                entry.blas = state.pool->mesh(*copy.mesh);
                state.cache.push_back(std::move(entry));
                found = std::prev(state.cache.end());
            }
            const auto& entry = *found;
            if (std::none_of(entries.begin(), entries.end(), [&](const MeshEntry& e) { return e.blas == entry.blas; }))
                entries.push_back(entry);
            VkAccelerationStructureInstanceKHR instance{};
            for (int row = 0; row < 3; ++row)
                for (int column = 0; column < 4; ++column)
                    instance.transform.matrix[row][column] = copy.transform.at(row, column);
            instance.mask = 255;
            instance.instanceCustomIndex = static_cast<u32>(instances.size());
            // Vulkan facing is determined in object space: mirror parity must be explicit.
            instance.flags = copy.double_sided ? VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR
                             : copy.det < 0    ? VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR
                                               : 0;
            instance.accelerationStructureReference = entry.blas->address;
            instances.push_back(instance);
        }
        if (state.current && state.current->instances.size() == instances.size() &&
            (instances.empty() || std::memcmp(state.current->instances.data(), instances.data(),
                                              instances.size() * sizeof(instances[0])) == 0)) {
            ++state.stats->cache_hits;
            return true;
        }
        state.current.reset();
        state.current = state.pool->scene(instances, entries);
        state.stats->instances = static_cast<u32>(instances.size());
        state.pool->warm_meshes(state.cache.size());
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        state.current.reset();
        state.stats->instances = 0;
        return false;
    }
}
bool NativeRayScene::recordable(std::string& error) const {
    error.clear();
    _state->collect();
    const auto& state = *_state;
    try {
        native_require(state.valid() && state.current && state.pool_owner && state.pool_owner->get(),
                       "native scene must be prepared before recording");
        native_require(!unsubmitted(state.current->pending), "native TLAS has an unsubmitted recording");
        for (const auto& entry : state.current->meshes)
            native_require(entry.blas->built || !unsubmitted(entry.blas->pending),
                           "native BLAS has an unsubmitted recording");
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
bool NativeRayScene::record(GpuFrame& frame, const GpuTexture& output, const GpuTexture& depth,
                            const GpuTexture& normals, std::string& error, const NativeRayShadow& shadow,
                            const std::shared_ptr<NativeGpuTimestamp>& timestamps) {
    KIN_PROFILE_SCOPE("ray.record");
    auto& state = *_state;
    error.clear();
    try {
        if (!recordable(error))
            return false;
        const auto constants = shadow_constants({int(output.width()), int(output.height())}, shadow);
        auto& recording = state.recording();
        auto dispatch = recording.dispatch;
        dispatch->shadow = constants;
        dispatch->timestamps = timestamps;
        dispatch->snapshot = state.current;
        dispatch->pool = state.pool;
        dispatch->pool_owner = state.pool_owner;
        dispatch->descriptor = state.pool->descriptor();
        dispatch->submitted = false;
        dispatch->active = true;
        ++dispatch->generation;
        for (auto& entry : state.current->meshes)
            if (!entry.blas->built)
                dispatch->builds.push_back(entry.blas);
        auto owner = recording.owner;
        if (!frame.record_native(output, depth, normals, owner, Dispatch::callback)) {
            error = SDL_GetError();
            return false;
        }
        if (!state.current->built)
            state.current->pending = {dispatch, dispatch->generation};
        for (auto& blas : dispatch->builds)
            blas->pending = {dispatch, dispatch->generation};
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
} // namespace kin::gpu
