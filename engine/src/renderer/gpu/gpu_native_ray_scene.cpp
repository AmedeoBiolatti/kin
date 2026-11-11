#include "gpu_native_ray_scene.hpp"

#include "gpu_native_ray_resources.hpp"
#include "gpu_renderer3d.hpp"

#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace kin::gpu {
namespace {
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
struct Blas : NativeRayResources {
    VkAccelerationStructureKHR handle{};
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR build{};
    u32 count = 0;
    bool built = false;
    std::weak_ptr<Dispatch> pending;
    Blas(SDL_GPUDevice* device, std::shared_ptr<NativeRayBudget> budget, const GpuMesh3D& mesh)
        : NativeRayResources(device, 0, std::move(budget)) {
        try {
            count = static_cast<u32>(mesh.gi_triangles.size() / 3);
            native_require(count && count <= properties.maxPrimitiveCount, "native mesh primitive limit");
            auto& input =
                buffer(mesh.gi_triangles.size() * sizeof(Vec3f),
                       VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, mesh.gi_triangles.data());
            geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            auto& triangles = geometry.geometry.triangles;
            triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            triangles.vertexStride = sizeof(Vec3f);
            triangles.vertexData.deviceAddress = input.address;
            triangles.maxVertex = count * 3 - 1;
            triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
            create_as(build, geometry, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, handle, count);
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Blas() { cleanup(); }
    void cleanup() noexcept {
        if (handle)
            vkDestroyAccelerationStructureKHR(context.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
        NativeRayResources::cleanup();
    }
};
struct MeshEntry {
    std::weak_ptr<IMeshBackend3D> mesh;
    u64 serial = 0, content = 0;
    std::shared_ptr<Blas> blas;
    std::shared_ptr<NativeGpuResource> owner;
};
struct Snapshot : NativeRayResources {
    VkAccelerationStructureKHR handle{};
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR build{};
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    std::vector<MeshEntry> meshes;
    std::weak_ptr<Dispatch> pending;
    bool built = false;
    Snapshot(SDL_GPUDevice* device, std::shared_ptr<NativeRayBudget> budget,
             std::vector<VkAccelerationStructureInstanceKHR> copies, std::vector<MeshEntry> sources)
        : NativeRayResources(device, 0, std::move(budget)), instances(std::move(copies)), meshes(std::move(sources)) {
        try {
            native_require(instances.size() <= properties.maxInstanceCount, "native TLAS instance limit");
            VkAccelerationStructureInstanceKHR empty{};
            auto& input = buffer(std::max<std::size_t>(1, instances.size()) * sizeof(empty),
                                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                                 instances.empty() ? static_cast<const void*>(&empty) : instances.data());
            geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            geometry.geometry.instances.data.deviceAddress = input.address;
            create_as(build, geometry, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, handle,
                      static_cast<u32>(instances.size()));
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Snapshot() { cleanup(); }
    void cleanup() noexcept {
        if (handle)
            vkDestroyAccelerationStructureKHR(context.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
        NativeRayResources::cleanup();
        meshes.clear();
    }
};
struct Pipeline {
    std::shared_ptr<NativeRayResources> gpu;
    std::shared_ptr<NativeGpuResource> owner;
};
struct Dispatch {
    ShadowConstants shadow;
    std::shared_ptr<Snapshot> snapshot;
    std::shared_ptr<NativeGpuResource> snapshot_owner;
    Pipeline pipeline;
    std::shared_ptr<NativeRaySceneStats> stats;
    std::vector<std::shared_ptr<Blas>> builds;
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    bool submitted = false;
    ~Dispatch() { cleanup(); }
    void cleanup() noexcept {
        if (pool)
            pipeline.gpu->vkDestroyDescriptorPool(pipeline.gpu->context.device, pool, nullptr);
        pool = VK_NULL_HANDLE;
        builds.clear();
        snapshot.reset();
        snapshot_owner.reset();
        pipeline.owner.reset();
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
        auto& gpu = *d.pipeline.gpu;
        gpu.write_set(d.set, d.snapshot->handle, *out);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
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
            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = static_cast<u32>(d.snapshot->instances.size());
            const auto* ranges = &range;
            gpu.vkCmdBuildAccelerationStructuresKHR(out->commands, 1, &d.snapshot->build, &ranges);
            gpu.vkCmdPipelineBarrier(out->commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        }
        gpu.vkCmdBindPipeline(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.pipeline);
        gpu.vkCmdBindDescriptorSets(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.layout, 0, 1, &d.set, 0,
                                    nullptr);
        gpu.vkCmdPushConstants(out->commands, gpu.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(d.shadow), &d.shadow);
        gpu.vkCmdDispatch(out->commands, (out->width + 7) / 8, (out->height + 7) / 8, 1);
        return true;
    }
};
bool unsubmitted(const std::weak_ptr<Dispatch>& pending) {
    auto d = pending.lock();
    return d && !d->submitted;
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
} // namespace
struct NativeRayScene::State {
    GpuDevice* device;
    SharedDevice alive;
    NativeRaySceneLimits limits;
    std::shared_ptr<NativeRayBudget> budget = std::make_shared<NativeRayBudget>();
    std::shared_ptr<NativeRaySceneStats> stats = std::make_shared<NativeRaySceneStats>();
    Pipeline pipeline;
    std::unordered_map<const GpuMesh3D*, MeshEntry> cache;
    std::shared_ptr<Snapshot> current;
    std::shared_ptr<NativeGpuResource> owner;
    State(GpuDevice& d, std::span<const u8> shader, NativeRaySceneLimits options)
        : device(&d), alive(d.shared()), limits(options) {
        native_require(options.meshes && options.instances && options.instances <= 0xffffff && options.bytes,
                       "native scene limits");
        budget->limit = options.bytes;
        pipeline.gpu = std::make_shared<NativeRayResources>(d.handle(), 0, budget);
        pipeline.gpu->init_pipeline(shader, false, sizeof(ShadowConstants));
        pipeline.owner =
            d.own_native(pipeline.gpu, [](void* p) noexcept { static_cast<NativeRayResources*>(p)->cleanup(); });
    }
    bool valid() const { return alive && *alive && device->handle() == *alive && pipeline.owner->get(); }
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
    _state->current.reset();
    _state->owner.reset();
    _state->cache.clear();
    _state->stats->instances = 0;
}
NativeRaySceneStats NativeRayScene::stats() const {
    auto result = *_state->stats;
    result.native_bytes = _state->budget->used;
    result.peak_native_bytes = _state->budget->peak;
    result.cached_meshes = static_cast<u32>(_state->cache.size());
    return result;
}
bool NativeRayScene::prepare(const Scene3D& scene, std::string& error) {
    KIN_PROFILE_SCOPE("ray.prepare");
    auto& state = *_state;
    error.clear();
    struct Copy {
        std::shared_ptr<GpuMesh3D> mesh;
        Mat4f transform;
        bool double_sided;
        double det;
    };
    std::vector<Copy> copies;
    std::unordered_set<const GpuMesh3D*> wanted;
    try {
        native_require(state.valid(), "native scene device is unavailable or moved");
        state.device->retire_native();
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
            wanted.insert(mesh.get());
            native_require(wanted.size() <= state.limits.meshes, "native mesh budget exhausted");
            for (u32 i = 0; i < draw.count; ++i) {
                const auto& m = rows[draw.first + i].transform;
                copies.push_back({mesh, m, draw.material.double_sided, determinant(m)});
            }
        }
        // No camera/frustum/group bounds enter this collector: off-screen casters stay present.
        std::erase_if(state.cache,
                      [&](const auto& item) { return !wanted.contains(item.first) || item.second.mesh.expired(); });
        std::vector<MeshEntry> entries;
        std::vector<VkAccelerationStructureInstanceKHR> instances;
        for (const auto& copy : copies) {
            auto found = state.cache.find(copy.mesh.get());
            if (found != state.cache.end() &&
                (found->second.serial != copy.mesh->serial || found->second.content != copy.mesh->content)) {
                state.cache.erase(found);
                found = state.cache.end();
            }
            if (found == state.cache.end()) {
                KIN_PROFILE_SCOPE("ray.blas.create");
                MeshEntry entry;
                entry.mesh = copy.mesh;
                entry.serial = copy.mesh->serial;
                entry.content = copy.mesh->content;
                entry.blas = std::make_shared<Blas>(*state.alive, state.budget, *copy.mesh);
                entry.owner =
                    state.device->own_native(entry.blas, [](void* p) noexcept { static_cast<Blas*>(p)->cleanup(); });
                found = state.cache.emplace(copy.mesh.get(), std::move(entry)).first;
            }
            const auto& entry = found->second;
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
            instance.accelerationStructureReference = entry.blas->as_address(entry.blas->handle);
            instances.push_back(instance);
        }
        if (state.current && state.current->instances.size() == instances.size() &&
            (instances.empty() || std::memcmp(state.current->instances.data(), instances.data(),
                                              instances.size() * sizeof(instances[0])) == 0)) {
            ++state.stats->cache_hits;
            return true;
        }
        state.current.reset();
        state.owner.reset();
        std::shared_ptr<Snapshot> snapshot;
        {
            KIN_PROFILE_SCOPE("ray.tlas.create");
            snapshot = std::make_shared<Snapshot>(*state.alive, state.budget, std::move(instances), std::move(entries));
        }
        auto owner = state.device->own_native(snapshot, [](void* p) noexcept { static_cast<Snapshot*>(p)->cleanup(); });
        state.stats->instances = static_cast<u32>(snapshot->instances.size());
        state.current = std::move(snapshot);
        state.owner = std::move(owner);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        state.current.reset();
        state.owner.reset();
        state.stats->instances = 0;
        return false;
    }
}
bool NativeRayScene::recordable(std::string& error) const {
    error.clear();
    const auto& state = *_state;
    try {
        native_require(state.valid() && state.current && state.owner->get(),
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
                            const GpuTexture& normals, std::string& error, const NativeRayShadow& shadow) {
    KIN_PROFILE_SCOPE("ray.record");
    auto& state = *_state;
    error.clear();
    try {
        if (!recordable(error))
            return false;
        const auto constants = shadow_constants({int(output.width()), int(output.height())}, shadow);
        auto dispatch = std::make_shared<Dispatch>();
        dispatch->shadow = constants;
        dispatch->snapshot = state.current;
        dispatch->snapshot_owner = state.owner;
        dispatch->pipeline = state.pipeline;
        dispatch->stats = state.stats;
        dispatch->pool = state.pipeline.gpu->make_pool();
        dispatch->set = state.pipeline.gpu->allocate_set(dispatch->pool);
        for (auto& entry : state.current->meshes)
            if (!entry.blas->built)
                dispatch->builds.push_back(entry.blas);
        auto owner = state.device->own_native(dispatch, Dispatch::release, Dispatch::publish);
        if (!frame.record_native(output, depth, normals, owner, Dispatch::callback)) {
            error = SDL_GetError();
            return false;
        }
        if (!state.current->built)
            state.current->pending = dispatch;
        for (auto& blas : dispatch->builds)
            blas->pending = dispatch;
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
} // namespace kin::gpu
