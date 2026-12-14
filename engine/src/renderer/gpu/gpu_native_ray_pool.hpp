#pragma once
#include "gpu_native_ray_resources.hpp"
#include "gpu_native_ray_scene.hpp"
#include "gpu_renderer3d.hpp"

#include <array>
#include <bit>

namespace kin::gpu::native_ray {
struct Dispatch;
struct Pending {
    std::weak_ptr<Dispatch> dispatch;
    u64 generation = 0;
};
struct Range {
    VkDeviceSize offset = 0, size = 0;
};
// Offsets refer to one fixed buffer. Only fence-retired slots return ranges.
struct Ranges {
    std::vector<Range> free;
    void init(VkDeviceSize bytes, std::size_t capacity) {
        free.reserve(capacity);
        free.push_back({0, bytes});
    }
    static VkDeviceSize aligned(VkDeviceSize bytes) { return (bytes + 255) & ~VkDeviceSize(255); }
    Range take(VkDeviceSize bytes) {
        bytes = aligned(bytes);
        for (std::size_t i = 0; i < free.size(); ++i) {
            auto& range = free[i];
            if (range.size < bytes)
                continue;
            Range result{range.offset, bytes};
            range.offset += bytes;
            range.size -= bytes;
            if (!range.size)
                free.erase(free.begin() + i);
            return result;
        }
        throw std::runtime_error("native fixed arena exhausted");
    }
    void release(Range& range) noexcept {
        if (!range.size)
            return;
        const auto it = std::lower_bound(free.begin(), free.end(), range.offset,
                                         [](Range a, VkDeviceSize offset) { return a.offset < offset; });
        auto index = std::size_t(it - free.begin());
        // Capacity was reserved for every possible live slot plus its split ranges.
        free.insert(it, range);
        if (index && free[index - 1].offset + free[index - 1].size == free[index].offset) {
            free[index - 1].size += free[index].size;
            free.erase(free.begin() + index);
            --index;
        }
        if (index + 1 < free.size() && free[index].offset + free[index].size == free[index + 1].offset) {
            free[index].size += free[index + 1].size;
            free.erase(free.begin() + index + 1);
        }
        range = {};
    }
};
struct AsSlot {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress address = 0;
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR build{};
    Range input, storage, scratch, attributes;
    u32 capacity = 0, count = 0;
    bool built = false;
    Pending pending;
};
struct Blas : AsSlot {};
struct MeshEntry {
    const GpuMesh3D* key = nullptr;
    std::weak_ptr<IMeshBackend3D> mesh;
    u64 serial = 0, content = 0;
    std::shared_ptr<Blas> blas;
    bool smooth = false;
};
struct MeshInput {
    MeshEntry* entry;
    bool mapped;
};
struct Snapshot : AsSlot {
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    std::vector<MeshEntry> meshes;
};
struct Pipeline {
    std::shared_ptr<NativeRayResources> gpu;
    std::shared_ptr<NativeGpuResource> owner;
};
struct Descriptor {
    VkDescriptorSet set{};
};
// One host-input buffer and one device storage/scratch buffer. Vulkan allocations
// happen only here; AS objects and descriptors are recycled after their last fence.
struct Pool {
    static constexpr u32 recordings = 64;
    NativeRayResources gpu;
    Pipeline pipeline;
    NativeRaySceneLimits limits;
    std::shared_ptr<NativeRaySceneStats> stats;
    NativeRayResources::Buffer *input = nullptr, *device = nullptr;
    void* mapped = nullptr;
    Ranges inputs, storage;
    std::vector<std::shared_ptr<Blas>> blas;
    std::vector<std::shared_ptr<Snapshot>> snapshots;
    std::array<std::shared_ptr<Descriptor>, recordings> descriptors;
    VkDescriptorPool descriptor_pool{};
    std::array<Range, 9> probe_inputs{};
    std::array<Range, 9> probe_counters{};
    VkDeviceSize input_bytes = 0;
    bool fitted = false;

    // Large probe scenes have both per-triangle hit data and device-specific AS
    // sizes. Count each distinct mesh once, leaving room for replacements without
    // reserving the entire user limit or eight copies of the largest mesh.
    VkDeviceSize fit_probes(std::span<const MeshInput> meshes, u64 probe_bytes) {
        fitted = true;
        const auto scratch_align = gpu.properties.minAccelerationStructureScratchOffsetAlignment;
        const auto storage_bytes = [&](const VkAccelerationStructureBuildSizesInfoKHR& sizes) {
            return Ranges::aligned(sizes.accelerationStructureSize) +
                   Ranges::aligned(sizes.buildScratchSize + scratch_align);
        };
        AsSlot slot;
        const auto top = describe(slot, limits.instances, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
        VkDeviceSize device_bytes =
            probe_inputs.size() * (storage_bytes(top) + Ranges::aligned(sizeof(NativeGiQueries3D)));
        const auto instances = Ranges::aligned(u64(slot.capacity) * sizeof(VkAccelerationStructureInstanceKHR));
        input_bytes = probe_inputs.size() * (instances + Ranges::aligned(probe_bytes));
        for (const auto& source : meshes) {
            const auto count = source.entry->key->gi_triangles.size() / 3;
            native_require(count && count <= UINT32_MAX / 3, "native mesh primitive limit");
            const auto sizes = describe(slot, u32(count), VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
            device_bytes += storage_bytes(sizes);
            input_bytes += Ranges::aligned(count * 3 * sizeof(Vec3f));
            if (source.mapped)
                input_bytes +=
                    Ranges::aligned(source.entry->key->native_vertices.size() * sizeof(GpuMesh3D::NativeVertex));
        }
        native_require(input_bytes + device_bytes <= limits.bytes, "native fixed arena exhausted");
        // Preserve the usual small-scene headroom when a level starts empty.
        const auto spare = (limits.bytes - input_bytes - device_bytes) / 2;
        input_bytes += std::min<VkDeviceSize>(8ull << 20, spare) & ~VkDeviceSize(255);
        device_bytes += std::min<VkDeviceSize>(24ull << 20, spare) & ~VkDeviceSize(255);
        return device_bytes;
    }

    Pool(SDL_GPUDevice* d, std::shared_ptr<NativeRayBudget> budget, Pipeline p, NativeRaySceneLimits options,
         std::shared_ptr<NativeRaySceneStats> counters, std::span<const MeshInput> meshes, u64 probe_bytes)
        : gpu(d, 0, std::move(budget)), pipeline(std::move(p)), limits(options), stats(std::move(counters)) {
        try {
            KIN_PROFILE_SCOPE("ray.pool.init");
            input_bytes = (limits.bytes / 4) & ~u64(255);
            const auto fitted_bytes = probe_bytes && limits.bytes > NativeRaySceneLimits{}.bytes
                                          ? fit_probes(meshes, probe_bytes) : 0;
            native_require(input_bytes && limits.bytes - input_bytes >= 256, "native fixed arena budget");
            if (probe_bytes)
                native_require(input_bytes <= gpu.device_properties.limits.maxStorageBufferRange,
                               "native GI input arena exceeds storage binding limit");
            using Mapping = NativeRayResources::Mapping;
            const auto allocate_input = [&](Mapping mapping) {
                input = &gpu.buffer(input_bytes,
                                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    nullptr, mapping);
            };
            // Fixed splits spend the remaining budget after the driver's input alignment.
            if (!fitted)
                allocate_input(Mapping::Host);
            const auto device_bytes = fitted ? fitted_bytes : (limits.bytes - gpu.budget->used) & ~u64(255);
            native_require(device_bytes, "native fixed arena budget");
            device = &gpu.buffer(device_bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            // Large scenes know both sizes. Reserve mandatory AS storage before trying
            // to keep the attributes read by every probe hit in local memory too.
            if (fitted)
                allocate_input(Mapping::PreferLocal);
            native_vkcheck(gpu.vkMapMemory(gpu.context.device, input->memory, 0, input_bytes, 0, &mapped),
                           "map native input arena");
            const auto max_blas = std::size_t(limits.meshes) * (recordings + 1);
            blas.reserve(max_blas);
            snapshots.reserve(recordings + 1);
            inputs.init(input_bytes, 2 * max_blas + recordings + probe_inputs.size() + 3);
            storage.init(device_bytes, 2 * (max_blas + recordings + 1) + 2 + probe_counters.size());
            descriptor_pool = gpu.make_pool(recordings);
            for (auto& descriptor : descriptors) {
                descriptor = std::make_shared<Descriptor>();
                descriptor->set = pipeline.gpu->allocate_set(descriptor_pool);
                ++stats->descriptor_sets;
            }
            // A game records once a frame: eight submissions plus its next snapshot.
            for (u32 i = 0; i < probe_inputs.size(); ++i) {
                auto slot = std::make_shared<Snapshot>();
                snapshots.push_back(slot);
                create(*slot, limits.instances, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
                slot->instances.reserve(limits.instances);
                slot->meshes.reserve(limits.meshes);
            }
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Pool() { cleanup(); }
    void warm_probes(u64 bytes, bool counted) {
        for (auto& range : probe_inputs)
            if (!range.size)
                range = inputs.take(bytes);
        if (counted)
            for (auto& range : probe_counters)
                if (!range.size)
                    range = storage.take(sizeof(NativeGiQueries3D));
    }
    void release(AsSlot& slot) noexcept {
        if (slot.handle)
            gpu.vkDestroyAccelerationStructureKHR(gpu.context.device, slot.handle, nullptr);
        slot.handle = VK_NULL_HANDLE;
        slot.address = 0;
        inputs.release(slot.input);
        inputs.release(slot.attributes);
        storage.release(slot.storage);
        storage.release(slot.scratch);
        slot.capacity = 0;
    }
    void cleanup() noexcept {
        for (auto& slot : snapshots)
            release(*slot);
        for (auto& slot : blas)
            release(*slot);
        if (descriptor_pool)
            gpu.vkDestroyDescriptorPool(gpu.context.device, descriptor_pool, nullptr);
        descriptor_pool = VK_NULL_HANDLE;
        if (mapped)
            gpu.vkUnmapMemory(gpu.context.device, input->memory);
        mapped = nullptr;
        gpu.cleanup();
    }
    void collect() {
        for (auto& slot : snapshots)
            if (slot.use_count() == 1) {
                slot->meshes.clear();
                slot->instances.clear();
            }
    }
    void warm_meshes(std::size_t active) {
        if (!active || fitted)
            return;
        KIN_PROFILE_SCOPE("ray.pool.warm");
        u32 capacity = 1;
        for (const auto& slot : blas)
            capacity = std::max(capacity, slot->capacity);
        try {
            while (blas.size() < active + 8) {
                auto slot = std::make_shared<Blas>();
                blas.push_back(slot);
                create(*slot, capacity, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
            }
            for (auto& slot : blas)
                if (slot.use_count() == 1 && slot->capacity < capacity)
                    create(*slot, capacity, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
        } catch (const std::runtime_error& e) {
            // Spares are opportunistic; required scene data retains the fixed budget.
            if (std::string_view(e.what()) != "native fixed arena exhausted")
                throw;
        }
    }
    // The size query needs the build description, but no buffer addresses.
    // Use this same description when creating the actual acceleration structure.
    VkAccelerationStructureBuildSizesInfoKHR describe(AsSlot& slot, u32 count, VkAccelerationStructureTypeKHR type) {
        const bool top = type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        const auto maximum = top ? gpu.properties.maxInstanceCount : gpu.properties.maxPrimitiveCount;
        native_require(count <= maximum, "native AS primitive/instance limit");
        const auto capacity =
            !top && fitted ? count : u32(std::min<u64>(maximum, std::bit_ceil(u64(std::max(1u, count)))));
        slot.capacity = capacity;
        slot.geometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        if (top) {
            slot.geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            slot.geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        } else {
            slot.geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            slot.geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            auto& triangles = slot.geometry.geometry.triangles;
            triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            triangles.vertexStride = sizeof(Vec3f);
            triangles.maxVertex = capacity * 3 - 1;
            triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
        }
        slot.build = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        slot.build.type = type;
        slot.build.flags = !top && limits.blas_fast_build
                               ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR
                               : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        slot.build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        slot.build.geometryCount = 1;
        slot.build.pGeometries = &slot.geometry;
        VkAccelerationStructureBuildSizesInfoKHR sizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        gpu.vkGetAccelerationStructureBuildSizesKHR(
            gpu.context.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &slot.build, &capacity, &sizes);
        return sizes;
    }
    void create(AsSlot& slot, u32 count, VkAccelerationStructureTypeKHR type) {
        const bool top = type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        release(slot);
        try {
            const auto sizes = describe(slot, count, type);
            slot.input = inputs.take(u64(slot.capacity) * (top ? sizeof(VkAccelerationStructureInstanceKHR)
                                                               : 3 * sizeof(Vec3f)));
            const auto address = input->address + slot.input.offset;
            if (top)
                slot.geometry.geometry.instances.data.deviceAddress = address;
            else
                slot.geometry.geometry.triangles.vertexData.deviceAddress = address;
            slot.storage = storage.take(sizes.accelerationStructureSize);
            const auto alignment = gpu.properties.minAccelerationStructureScratchOffsetAlignment;
            slot.scratch = storage.take(sizes.buildScratchSize + alignment);
            VkAccelerationStructureCreateInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            info.buffer = device->buffer;
            info.offset = slot.storage.offset;
            info.size = sizes.accelerationStructureSize;
            info.type = type;
            native_vkcheck(gpu.vkCreateAccelerationStructureKHR(gpu.context.device, &info, nullptr, &slot.handle),
                           "create pooled acceleration structure");
            slot.build.dstAccelerationStructure = slot.handle;
            slot.build.scratchData.deviceAddress =
                (device->address + slot.scratch.offset + alignment - 1) & ~VkDeviceAddress(alignment - 1);
            slot.address = gpu.as_address(slot.handle);
            ++(top ? stats->tlas_creations : stats->blas_creations);
        } catch (...) {
            release(slot);
            throw;
        }
    }
    template <class T>
    std::shared_ptr<T> take(std::vector<std::shared_ptr<T>>& slots, u32 count, VkAccelerationStructureTypeKHR type,
                            std::size_t maximum) {
        std::shared_ptr<T>* best = nullptr;
        for (auto& slot : slots)
            if (slot.use_count() == 1 && slot->capacity >= count && slot->handle &&
                (!best || slot->capacity < (*best)->capacity))
                best = &slot;
        if (best) {
            ++stats->slot_reuses;
        } else {
            for (auto& slot : slots)
                if (slot.use_count() == 1) {
                    best = &slot;
                    break;
                }
            if (!best) {
                native_require(slots.size() < maximum, "native AS slot budget exhausted");
                best = &slots.emplace_back(std::make_shared<T>());
            }
            create(**best, count, type);
        }
        auto result = *best;
        // Reassignment is fence-safe here. Never reuse hit data from the previous mesh.
        inputs.release(result->attributes);
        result->count = count;
        result->built = false;
        result->pending = {};
        return result;
    }
    std::shared_ptr<Blas> mesh(const GpuMesh3D& source) {
        KIN_PROFILE_SCOPE("ray.blas.create");
        const auto count = source.gi_triangles.size() / 3;
        native_require(count && count <= UINT32_MAX / 3, "native mesh primitive limit");
        auto result = take(blas, u32(count), VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                           std::size_t(limits.meshes) * (recordings + 1));
        std::memcpy(static_cast<u8*>(mapped) + result->input.offset, source.gi_triangles.data(),
                    source.gi_triangles.size() * sizeof(Vec3f));
        return result;
    }
    void hit_attributes(Blas& slot, const GpuMesh3D& mesh) {
        native_require(mesh.native_vertices.size() == u64(slot.count) * 3, "missing native hit attributes");
        if (!slot.attributes.size) {
            const auto bytes = mesh.native_vertices.size() * sizeof(GpuMesh3D::NativeVertex);
            slot.attributes = inputs.take(bytes);
            std::memcpy(static_cast<u8*>(mapped) + slot.attributes.offset, mesh.native_vertices.data(), bytes);
        }
    }
    std::shared_ptr<Snapshot> scene(std::span<const VkAccelerationStructureInstanceKHR> instances,
                                    std::span<const MeshInput> meshes) {
        KIN_PROFILE_SCOPE("ray.tlas.create");
        auto result =
            take(snapshots, u32(instances.size()), VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, recordings + 1);
        result->instances.reserve(limits.instances);
        result->meshes.reserve(limits.meshes);
        result->instances.assign(instances.begin(), instances.end());
        result->meshes.clear();
        // A queued snapshot must own its BLAS references even after the next cache edit.
        for (const auto& mesh : meshes)
            result->meshes.push_back(*mesh.entry);
        if (!instances.empty())
            std::memcpy(static_cast<u8*>(mapped) + result->input.offset, instances.data(), instances.size_bytes());
        return result;
    }
    std::shared_ptr<Descriptor> descriptor() {
        for (auto& slot : descriptors)
            if (slot.use_count() == 1)
                return slot;
        throw std::runtime_error("native descriptor slot budget exhausted");
    }
};
} // namespace kin::gpu::native_ray
