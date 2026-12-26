#include "gpu_native_ray_scene.hpp"

#include "gpu_native_ray_pool.hpp"
#include "gpu_native_ray_resources.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "native_probe_shader.hpp"
#include "gpu_vulkan_timing.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace kin::gpu {
namespace native_ray {
struct Dispatch;
struct ProbeMaterial {
    std::array<u32, 4> triangles{}; // positions, triangle count, attributes, reflection map indices
    Vec4f albedo_side{};
    Vec4f emission{};          // w: reflection roughness
    Vec4f uv{};                // scale, offset
    Vec4f mask{};              // opacity, cutoff, independent emission, reflection metallic
    std::array<u32, 4> maps{}; // one-based base/emission indices, decode bits, GI group or reflection normal scale bits
};
static_assert(sizeof(ProbeMaterial) == 96);

struct MapIdentity {
    SDL_GPUTextureSamplerBinding binding;
    u64 version;
    bool operator==(const MapIdentity& b) const {
        return binding.texture == b.binding.texture && binding.sampler == b.binding.sampler && version == b.version;
    }
};
// Compare the radiance actually passed to the gather, including base-relative materials and instance tints.
// Use the sampled texture identity, since unrelated edits can renumber the descriptor array.
f32 emission_change(const ProbeMaterial& a, const ProbeMaterial& b, std::span<const MapIdentity> old_maps,
                    std::span<const MapIdentity> new_maps) {
    const auto& x = a.emission;
    const auto& y = b.emission;
    const f32 peak = std::max({x.x, x.y, x.z, y.x, y.y, y.z});
    if (peak == 0)
        return 0;
    const auto source = [](const ProbeMaterial& m) {
        return m.maps[1] ? m.maps[1] : (m.mask.z == 0 ? m.maps[0] : 0u);
    };
    const u32 before = source(a), after = source(b);
    if (bool(before) != bool(after) ||
        (before && (old_maps[before - 1] != new_maps[after - 1] || a.uv != b.uv)))
        return 1;
    return std::max({std::abs(x.x - y.x), std::abs(x.y - y.y), std::abs(x.z - y.z)}) / std::max(peak, 1e-4f);
}

// Linear diffuse transport lets each channel of a group share one gain, even across bounces.
// A zero reference cannot predict a newly lit channel. All other material inputs must match.
bool group_scales(std::span<const ProbeMaterial> previous, std::span<const ProbeMaterial> current,
                  std::array<Vec4f, 2>& scales) {
    const auto channel = [](f32 before, f32 now, f32& gain) {
        if (before == 0)
            return now == 0;
        const f32 ratio = now / before;
        if (!std::isfinite(ratio) || ratio < 0 || ratio > 65504.f)
            return false;
        if (gain < 0)
            gain = ratio;
        return std::abs(ratio - gain) <= 8 * std::numeric_limits<f32>::epsilon() * std::max(gain, ratio);
    };
    scales.fill({-1, -1, -1, 0});
    for (std::size_t i = 0; i < current.size(); ++i) {
        const auto& now = current[i];
        auto before = previous[i];
        if (const u32 group = now.maps[3]) {
            auto& g = scales[group - 1];
            if (!channel(before.emission.x, now.emission.x, g.x) ||
                !channel(before.emission.y, now.emission.y, g.y) ||
                !channel(before.emission.z, now.emission.z, g.z))
                return false;
            before.emission = now.emission;
        }
        if (std::memcmp(&before, &now, sizeof(ProbeMaterial)) != 0)
            return false;
    }
    for (auto& g : scales) {
        if (g.x < 0) g.x = 1;
        if (g.y < 0) g.y = 1;
        if (g.z < 0) g.z = 1;
    }
    return true;
}

// An untagged blackout can retain the whole non-solar tile only with black ambient light.
bool lamps_switched_off(std::span<const ProbeMaterial> previous, std::span<const ProbeMaterial> current) {
    bool lit = false;
    for (std::size_t i = 0; i < current.size(); ++i) {
        const auto& now = current[i];
        if (now.emission != Vec4f{})
            return false;
        auto before = previous[i];
        lit |= before.emission != Vec4f{};
        before.emission = {};
        if (std::memcmp(&before, &now, sizeof(ProbeMaterial)) != 0)
            return false;
    }
    return lit;
}

// Probe and reflection dispatches share the same fence-retired input slots.
constexpr u64 probe_material_offset = (sizeof(NativeRayReflections) + 255) & ~u64(255);
constexpr u64 probe_query_offset = sizeof(NativeRayProbes);
static_assert(probe_query_offset + sizeof(NativeGiQueries3D) <= probe_material_offset);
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
    std::shared_ptr<NativeRayResources> probe_gpu;
    std::shared_ptr<NativeGpuResource> probe_owner;
    VkDescriptorSet probe_set{};
    Range probe_input;
    NativeRayProbes probes;
    Vec2i reflection_extent{};
    u64 reflection_bytes = 0;
    bool reuse_build = false;
    std::shared_ptr<NativeProbeQueryLog> query_log;
    u64 source_render = 0;
    Range probe_counter;
    u64 generation = 0;
    bool active = false, submitted = false;
    ~Dispatch() { cleanup(); }
    void cleanup() noexcept {
        if (active && submitted && query_log && pool && pool->mapped) {
            NativeGiQuerySample3D sample;
            sample.source_render = source_render;
            std::memcpy(&sample.queries, static_cast<u8*>(pool->mapped) + probe_input.offset + probe_query_offset,
                        sizeof(sample.queries));
            query_log->publish(sample);
        }
        query_log.reset();
        builds.clear();
        timestamps.reset();
        probe_owner.reset();
        probe_gpu.reset();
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
    void build_scene(VkCommandBuffer commands) {
        auto& gpu = *pool->pipeline.gpu;
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        if (timestamps) {
            timestamps->sample.blas_builds = u32(builds.size());
            timestamps->sample.tlas_builds = !snapshot->built;
            if (!builds.empty())
                timestamps->mark_native(commands, NativeGpuPhase3D::Blas, false);
        }
        for (auto& blas : builds) {
            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = blas->count;
            const auto* ranges = &range;
            gpu.vkCmdBuildAccelerationStructuresKHR(commands, 1, &blas->build, &ranges);
        }
        if (!builds.empty())
            gpu.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                     VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, nullptr,
                                     0, nullptr);
        if (!snapshot->built) {
            if (timestamps) {
                if (!builds.empty())
                    timestamps->mark_native(commands, NativeGpuPhase3D::Blas, true);
                timestamps->mark_native(commands, NativeGpuPhase3D::Tlas, false);
            }
            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = static_cast<u32>(snapshot->instances.size());
            const auto* ranges = &range;
            gpu.vkCmdBuildAccelerationStructuresKHR(commands, 1, &snapshot->build, &ranges);
            gpu.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        }
        if (timestamps) {
            if (!snapshot->built)
                timestamps->mark_native(commands, NativeGpuPhase3D::Tlas, true);
            else if (!builds.empty())
                timestamps->mark_native(commands, NativeGpuPhase3D::Blas, true);
            timestamps->mark_native(commands, NativeGpuPhase3D::Rays, false);
        }
    }
    static bool callback(const KinVkContext*, const KinVkOutput* out, void* user) noexcept {
        KIN_PROFILE_SCOPE("ray.commands");
        auto& d = *static_cast<Dispatch*>(user);
        auto& gpu = *d.pool->pipeline.gpu;
        gpu.write_set(d.descriptor->set, d.snapshot->handle, *out);
        d.build_scene(out->commands);
        gpu.vkCmdBindPipeline(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.pipeline);
        gpu.vkCmdBindDescriptorSets(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.layout, 0, 1, &d.descriptor->set,
                                    0, nullptr);
        gpu.vkCmdPushConstants(out->commands, gpu.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(d.shadow), &d.shadow);
        gpu.vkCmdDispatch(out->commands, (out->width + 7) / 8, (out->height + 7) / 8, 1);
        if (d.timestamps)
            d.timestamps->mark_native(out->commands, NativeGpuPhase3D::Rays, true);
        return true;
    }
    static bool ray_callback(const KinVkContext*, const KinVkRayOutput* out, void* user) noexcept {
        auto& d = *static_cast<Dispatch*>(user);
        auto& gpu = *d.probe_gpu;
        const auto& c = d.probes.probes[0];
        const auto levels = d.probes.probes[1].w;
        const bool reflection = !out->list;
        if (reflection) {
            if (out->ray_bytes < d.reflection_bytes)
                return SDL_SetError("native reflection buffer too small");
        } else if (out->width != u32(c.x) || out->height != u32(c.y) || out->depth != u32(c.z * levels) ||
            out->ray_bytes < u64(d.probes.batch[1]) *
                                 (d.probes.batch[2] * (d.probes.ambient.w > 0 ? 4 : d.probes.sun_colour.w > 0 ? 2 : 1) +
                                  (d.probes.adaptive[0] ? 16 : 0)) * 16 ||
            out->list_bytes < u64(d.probes.batch[1]) * 4)
            return SDL_SetError("native probe resolved binding size mismatch");
        VkWriteDescriptorSetAccelerationStructureKHR as{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        as.accelerationStructureCount = 1;
        as.pAccelerationStructures = &d.snapshot->handle;
        VkDescriptorBufferInfo buffers[5] = {{out->rays, 0, out->ray_bytes},
                                             {out->list, 0, out->list_bytes},
                                             {d.pool->input->buffer, 0, d.pool->input_bytes},
                                             {d.pool->input->buffer, d.probe_input.offset + probe_material_offset,
                                              std::max<u64>(1, d.snapshot->instances.size()) * sizeof(ProbeMaterial)},
                                             {d.pool->input->buffer, d.probe_input.offset,
                                              reflection ? sizeof(NativeRayReflections) : sizeof(NativeRayProbes)}};
        VkDescriptorImageInfo images[3] = {
            {gpu.sampler, out->first, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {reflection ? gpu.sampler : gpu.linear_sampler, out->second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            // Mirror mode never samples binding 8, but the shared shader declares it.
            {reflection ? gpu.sampler : gpu.linear_sampler, out->moments ? out->moments : out->second,
             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        const bool counted = bool(d.query_log);
        VkDescriptorBufferInfo counter{d.pool->device->buffer, d.probe_counter.offset, sizeof(NativeGiQueries3D)};
        const u32 binding_count = counted || reflection ? 10 : 9;
        VkWriteDescriptorSet writes[14]{};
        const u32 buffer_at[5] = {1, 2, 4, 5, 6}, image_at[3] = {3, 7, 8};
        for (u32 i = 0; i < binding_count; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = d.probe_set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
        }
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        writes[0].pNext = &as;
        for (u32 i = 0; i < 5; ++i) {
            writes[buffer_at[i]].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[buffer_at[i]].pBufferInfo = &buffers[i];
        }
        for (u32 i = 0; i < 3; ++i) {
            writes[image_at[i]].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[image_at[i]].pImageInfo = &images[i];
        }
        if (counted || reflection) {
            // Reflections reuse the probe list and counter bindings. The shader skips both buffers
            // when the emitter count is zero, but Vulkan still requires valid descriptors.
            if (reflection)
                writes[2].pBufferInfo = out->area ? out->area : &buffers[4];
            writes[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[9].pBufferInfo = counted ? &counter : out->area ? out->area + 1 : &buffers[4];
        }
        std::array<VkDescriptorImageInfo, KIN_VK_PROBE_MAPS> maps;
        if (gpu.probe_maps) {
            if (!out->map_count || out->map_count > maps.size())
                return SDL_SetError("native probe material bindings missing");
            std::copy_n(out->maps, out->map_count, maps.begin());
            // Statically sized arrays need every element bound, even the unused tail.
            std::fill(maps.begin() + out->map_count, maps.end(), maps[0]);
            auto& w = writes[binding_count];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = d.probe_set;
            w.dstBinding = 10;
            w.descriptorCount = KIN_VK_PROBE_MAPS;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = maps.data();
        }
        auto* end = writes + binding_count + u32(gpu.probe_maps);
        if (reflection) {
            *end++ = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,    nullptr,       d.probe_set, 11,     0, 3,
                      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, out->lighting, nullptr,     nullptr};
            for (u32 i = 0; i < 2; ++i)
                *end++ = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          nullptr,
                          d.probe_set,
                          12 + i,
                          0,
                          1,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          out->lighting + 3 + i,
                          nullptr,
                          nullptr};
        }
        gpu.vkUpdateDescriptorSets(gpu.context.device, u32(end - writes), writes, 0, nullptr);
        if (!d.reuse_build)
            d.build_scene(out->commands);
        if (counted) {
            gpu.vkCmdFillBuffer(out->commands, counter.buffer, counter.offset, counter.range, 0);
            VkBufferMemoryBarrier clear{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            clear.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            clear.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            clear.srcQueueFamilyIndex = clear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            clear.buffer = counter.buffer;
            clear.offset = counter.offset;
            clear.size = counter.range;
            gpu.vkCmdPipelineBarrier(out->commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &clear, 0, nullptr);
        }
        gpu.vkCmdBindPipeline(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.pipeline);
        gpu.vkCmdBindDescriptorSets(out->commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.layout, 0, 1, &d.probe_set, 0,
                                    nullptr);
        if (reflection) {
            gpu.vkCmdDispatch(out->commands, (d.reflection_extent.x + 7) / 8, (d.reflection_extent.y + 7) / 8, 1);
            return true;
        }
        const u32 count = d.probes.batch[1] * d.probes.batch[2];
        if (d.probes.adaptive[0]) {
            const u32 across = std::min(d.probes.batch[1], 32768u);
            gpu.vkCmdDispatch(out->commands, across, (d.probes.batch[1] + across - 1) / across, 1);
        } else {
            gpu.vkCmdDispatch(out->commands, (count + 63) / 64, 1, 1);
        }
        if (counted) {
            // The input/vertex descriptor spans the host arena, including the otherwise unused result gap.
            // Order all compute reads before writing that gap, as well as counter writes before the copy.
            VkMemoryBarrier before_copy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            before_copy.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            before_copy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            gpu.vkCmdPipelineBarrier(out->commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before_copy, 0, nullptr, 0, nullptr);
            VkBufferCopy copy{counter.offset, d.probe_input.offset + probe_query_offset, counter.range};
            gpu.vkCmdCopyBuffer(out->commands, counter.buffer, d.pool->input->buffer, 1, &copy);
            VkMemoryBarrier after_copy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            after_copy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            after_copy.dstAccessMask =
                VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
            gpu.vkCmdPipelineBarrier(out->commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                     0, 1, &after_copy, 0, nullptr, 0, nullptr);
        }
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
// Reserve two UNORM8 codes for rounding in alpha decoding and filtering.
float cutout_alpha_limit(float cutoff) {
    return cutoff * 255.f - 2;
}

// Upload interpolated normals even without maps on curved meshes. Flat triangles need only positions.
bool smooth_normals(const GpuMesh3D& mesh) {
    const auto& v = mesh.native_vertices;
    for (std::size_t i = 0; i + 2 < v.size(); i += 3)
        if (v[i].normal != v[i + 1].normal || v[i].normal != v[i + 2].normal)
            return true;
    return false;
}

// A stock mesh can still reflect without occlusion when UVs or descriptor indexing are unavailable.
bool uses_occlusion(const Material3D& m, const GpuMesh3D& mesh, bool maps_enabled) {
    return maps_enabled && m.occlusion && m.occlusion_strength != 0 && !mesh.native_vertices.empty();
}

// Lower bound on UV area per unit mesh area, shared by every instance.
// A single bad triangle rules out skipping this mesh. Pad both cross products
// for float rounding, especially for nearly parallel edges.
float minimum_uv_density(const GpuMesh3D& mesh) {
    const auto& v = mesh.gi_triangles;
    const auto& attributes = mesh.native_vertices;
    if (attributes.size() != v.size())
        return 0;
    float density = std::numeric_limits<float>::max();
    for (std::size_t i = 0; i + 2 < v.size(); i += 3) {
        const auto p = attributes[i].uv, q = attributes[i + 1].uv, r = attributes[i + 2].uv;
        const float u = (q.x - p.x) * (r.y - p.y), w = (q.y - p.y) * (r.x - p.x);
        const auto a = v[i + 1] - v[i], b = v[i + 2] - v[i];
        const float uv = std::abs(u - w) - 1e-4f * (std::abs(u) + std::abs(w));
        const float area = length(cross(a, b)) + 1e-4f * length(a) * length(b);
        if (!(uv > 1e-12f && area > 1e-12f && std::isfinite(uv / area)))
            return 0;
        density = std::min(density, uv / area);
    }
    return density;
}

// The product of the maximum absolute row and column sums bounds the
// squared stretch, hence the maximum area expansion under this transform.
float area_expansion(const Mat4f& m) {
    float rows = 0, columns = 0;
    for (int i = 0; i < 3; ++i) {
        float row = 0, column = 0;
        for (int j = 0; j < 3; ++j) {
            row += std::abs(m.at(i, j));
            column += std::abs(m.at(j, i));
        }
        rows = std::max(rows, row);
        columns = std::max(columns, column);
    }
    // Mesh areas below 1e-12 are rejected above. Preserve the shader's 1e-20 area floor.
    return std::max(rows * columns, 1e-8f);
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
    struct CachedMesh {
        MeshEntry entry;
        std::size_t index = 0;
        float uv_density = -1;
    };
    std::unordered_map<const GpuMesh3D*, CachedMesh> cache;
    struct Copy {
        const MeshEntry* entry;
        Mat4f transform;
        bool double_sided;
        double det;
        bool masked;
        float cutout_density;
    };
    float cutout_density = 0;
    std::vector<Copy> copies;
    NativeRayDraws draws; // of the scene being prepared, read only then
    std::vector<MeshInput> wanted;
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    std::shared_ptr<Snapshot> current;
    std::shared_ptr<Pool> pool;
    std::shared_ptr<NativeGpuResource> pool_owner;
    // Eight GI shader combinations, then plain and mapped reflections and near light.
    static constexpr u32 reflection_mode = 8, near_mode = reflection_mode + 2;
    std::array<Pipeline, near_mode + 2> probe_pipelines;
    std::array<std::array<VkDescriptorSet, 64>, near_mode + 2> probe_sets{};
    std::vector<SDL_GPUTextureSamplerBinding> maps;
    std::vector<Texture> textures;
    std::vector<MapIdentity> map_ids, prior_map_ids;
    std::array<std::vector<ProbeMaterial>, 9> uploaded;
    bool probe_counted = false, probe_adaptive = false, probes_ready = false;
    u64 geometry_revision = 0, probed_geometry_revision = 0;
    std::vector<ProbeMaterial> materials;
    std::vector<ProbeMaterial> prior_probe_materials;
    bool emission_only = false, use_reference = false;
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
        wanted.reserve(options.meshes);
        copies.reserve(options.instances);
        instances.reserve(options.instances);
        recordings.reserve(Pool::recordings);
        materials.reserve(options.instances);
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
    void ensure_pipeline(u32 mode, std::span<const u8> shader, bool counted, bool adaptive) {
        auto& pipeline = probe_pipelines[mode];
        const bool mapped = !maps.empty();
        if (!pipeline.gpu) {
            auto gpu = std::make_shared<NativeRayResources>(*alive, 0, budget);
            if (mapped && mode < reflection_mode)
                shader = native_probe_shader(
                    adaptive ? (counted ? "probe_adaptive_maps_counted.comp.spv" : "probe_adaptive_maps.comp.spv")
                             : (counted ? "probe_maps_counted.comp.spv" : "probe_maps.comp.spv"));
            gpu->init_pipeline(shader, false, 0, true, counted, mapped, mode >= reflection_mode);
            gpu->pool = gpu->make_pool(64);
            auto owner =
                device->own_native(gpu, [](void* p) noexcept { static_cast<NativeRayResources*>(p)->cleanup(); });
            for (auto& set : probe_sets[mode])
                set = gpu->allocate_set(gpu->pool);
            pipeline = {gpu, owner};
            stats->descriptor_sets += 64;
        }
        native_require(pool->input_bytes <= pipeline.gpu->device_properties.limits.maxStorageBufferRange,
                       "native GI input arena exceeds storage binding limit");
        pool->warm_probes(probe_material_offset + sizeof(ProbeMaterial) * limits.instances, counted);
    }
    Recording& recording() {
        for (auto& recording : recordings)
            if (recording.owner.use_count() == 1) {
                recording.dispatch->cleanup();
                return recording;
            }
        return add_recording();
    }
    // The build barriers in an earlier dispatch only cover later commands on the same frame.
    bool pending_in(const GpuFrame& frame, const Pending& pending) const {
        if (!unsubmitted(pending))
            return false;
        const auto dispatch = pending.dispatch.lock();
        native_require(
            std::ranges::any_of(recordings,
                                [&](const auto& r) { return r.dispatch == dispatch && frame.retains_native(r.owner); }),
            "native ray build belongs to a different frame");
        return true;
    }
    bool record_rays(GpuFrame& frame, Recording& recording, u32 mode, const GpuBuffer& output, const GpuBuffer* list,
                     const GpuTexture& first, const GpuTexture& second, const GpuTexture* moments, bool reuse_build,
                     std::string& error, std::span<const SDL_GPUTextureSamplerBinding> lighting = {},
                     NativeRayArea area = {}) {
        const auto slot = std::size_t(&recording - recordings.data());
        auto d = recording.dispatch;
        const auto& pipeline = probe_pipelines[mode];
        const auto& input = list && use_reference ? prior_probe_materials : materials;
        auto& previous = uploaded[slot];
        const auto bytes = input.size() * sizeof(ProbeMaterial);
        if (bytes && (previous.size() != input.size() || std::memcmp(previous.data(), input.data(), bytes) != 0)) {
            previous = input;
            auto* data = static_cast<u8*>(pool->mapped) + d->probe_input.offset;
            std::memcpy(data + probe_material_offset, previous.data(), bytes);
        }
        d->snapshot = current;
        d->pool = pool;
        d->pool_owner = pool_owner;
        d->probe_gpu = pipeline.gpu;
        d->probe_owner = pipeline.owner;
        d->probe_set = probe_sets[mode][slot];
        d->submitted = false;
        d->active = true;
        d->reuse_build = reuse_build;
        ++d->generation;
        if (!reuse_build)
            for (auto& entry : current->meshes)
                if (!entry.blas->built && !pending_in(frame, entry.blas->pending))
                    d->builds.push_back(entry.blas);
        if (!frame.record_native_rays(output, list, first, second, moments, recording.owner, Dispatch::ray_callback,
                                      list && !probe_adaptive, maps, lighting, area)) {
            error = SDL_GetError();
            return false;
        }
        if (!reuse_build && !current->built)
            current->pending = {d, d->generation};
        for (auto& blas : d->builds)
            blas->pending = {d, d->generation};
        return true;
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
    state.probes_ready = false;
    state.cache.clear();
    state.copies.clear();
    state.wanted.clear();
    state.instances.clear();
    state.recordings.clear();
    state.maps.clear();
    state.textures.clear();
    state.map_ids.clear();
    state.prior_map_ids.clear();
    state.prior_probe_materials.clear();
    state.emission_only = false;
    for (auto& previous : state.uploaded)
        previous.clear();
    state.pool_owner.reset();
    state.pool.reset();
    state.stats->instances = 0;
}
NativeRaySceneStats NativeRayScene::stats() const {
    auto result = *_state->stats;
    result.blas_fast_build = _state->limits.blas_fast_build;
    if (!_state->cache.empty()) {
        const auto flags = _state->cache.begin()->second.entry.blas->build.flags;
        result.blas_fast_build = bool(flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR);
    }
    result.native_bytes = _state->budget->used;
    result.peak_native_bytes = _state->budget->peak;
    result.buffer_allocations = _state->budget->allocations;
    result.buffer_frees = _state->budget->frees;
    result.cached_meshes = static_cast<u32>(_state->cache.size());
    return result;
}
void NativeRayDraws::clear() {
    draws.clear();
    meshes.clear();
    materials.clear();
    scene = nullptr;
    valid = true;
}
void NativeRayDraws::assign(const Scene3D& source) {
    clear();
    scene = &source;
    for (const auto& draw : source.draws()) {
        if (!draw.count)
            continue;
        const auto rows = draw.batch ? draw.batch.instances() : source.instances();
        if (draw.first > rows.size() || draw.count > rows.size() - draw.first) {
            valid = false;
            continue;
        }
        draws.push_back({&draw.mesh, &draw.material, rows.subspan(draw.first, draw.count), true, draw.skinned,
                         draw.clip == DrawClip3D::whole_if_cut});
    }
}
bool NativeRayScene::prepare(const Scene3D& scene, std::string& error) {
    _state->draws.assign(scene);
    return prepare_scene(_state->draws, error, false);
}
bool NativeRayScene::matches_reflection_meshes(const NativeRayDraws& geometry) const {
    // Keep distinct portal subsets from evicting each other's BLAS. This is only an arena selection hint.
    // prepare_scene still validates every mesh revision and compares the packed instances for TLAS reuse.
    const auto& state = *_state;
    if (!state.current)
        return false;
    std::size_t index = 0;
    for (const auto& draw : geometry.draws) {
        if (draw.rows.size() > state.copies.size() - index)
            return false;
        const auto* mesh = draw.mesh->backend().get();
        for (std::size_t i = 0; i < draw.rows.size(); ++i)
            if (state.copies[index++].entry->key != mesh)
                return false;
    }
    return index == state.copies.size();
}
bool NativeRayScene::has_reflection_slot() const {
    // Never let extra cameras exhaust the fixed per-dispatch material ranges.
    const auto& state = *_state;
    const auto available = [&] {
        return state.recordings.empty() ||
               std::ranges::any_of(state.recordings, [](const auto& r) { return r.owner.use_count() == 1; });
    };
    if (available())
        return true;
    state.device->retire_native();
    return available();
}
bool NativeRayScene::prepare_scene(const NativeRayDraws& geometry, std::string& error, bool probes, bool reflections) {
    KIN_PROFILE_SCOPE("ray.prepare");
    auto& state = *_state;
    error.clear();
    state.probes_ready = false;
    auto& copies = state.copies;
    auto& wanted = state.wanted;
    auto& instances = state.instances;
    copies.clear();
    wanted.clear();
    instances.clear();
    try {
        native_require(state.valid(), "native scene device is unavailable or moved");
        state.device->retire_native();
        state.collect();
        const auto* scene = geometry.scene;
        native_require(!scene || scene->diagnostics().empty(), "native scene has rejected source submissions");
        native_require(geometry.valid, "native instance range");
        const bool reflection_maps =
            reflections &&
            SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(state.device->handle()), "kin.vulkan.rt.maps", false);
        if (scene) {
            for (const auto& particles : scene->particle_draws())
                native_require(!particles.count || !particles.look.casts_shadow, "native particle casters unsupported");
            if (const auto* overlay = scene->overlay_if_any())
                for (const auto& draw : overlay->draws())
                    native_require(!draw.count || !draw.material.casts_shadow, "native overlay casters unsupported");
        }
        for (const auto& draw : geometry.draws) {
            const auto& material = *draw.material;
            if (!material.casts_shadow)
                continue;
            native_require(
                (material.blend == Blend3D::Opaque || (probes && material.blend == Blend3D::Mask)) &&
                    !material.shader && !material.surface,
                "native caster requires a stock opaque material (cutout/transparency/custom surfaces unsupported)");
            native_require(!draw.skinned && !draw.mesh->skinned() && !draw.mesh->morph_target_count(),
                           "native skinned/morphed casters unsupported");
            native_require(!draw.whole_if_cut, "native portal-conditional caster unsupported");
            const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh->backend().get());
            native_require(mesh && mesh->device && *mesh->device == *state.alive && !mesh->dynamic &&
                               !mesh->gi_triangles.empty(),
                           "native caster is foreign, dynamic or lacks retained level-zero triangles");
            native_require(draw.rows.size() <= state.limits.instances - copies.size(),
                           "native instance budget exhausted");
            const bool mapped = probes && (material.texture || material.emissive_texture ||
                                           (reflections && (material.metallic_roughness || material.normal)) ||
                                           uses_occlusion(material, *mesh, reflection_maps));
            // Map nodes keep stable addresses across rehashes. The index is valid
            // only if this prepare has already put this node in the ordered list.
            auto& cached = state.cache[mesh];
            auto& entry = cached.entry;
            if (cached.index >= wanted.size() || wanted[cached.index].entry != &entry) {
                native_require(wanted.size() < state.limits.meshes, "native mesh budget exhausted");
                if (entry.mesh.expired() || entry.serial != mesh->serial || entry.content != mesh->content) {
                    entry = {mesh, draw.mesh->backend(), mesh->serial, mesh->content, {}, smooth_normals(*mesh)};
                    cached.uv_density = -1;
                }
                cached.index = wanted.size();
                wanted.push_back({&entry, mapped || (reflections && entry.smooth)});
            } else {
                wanted[cached.index].mapped |= mapped;
            }
            const bool masked = material.blend == Blend3D::Mask;
            const auto* texture = masked ? GpuRenderer3D::gpu_texture(material.texture) : nullptr;
            float density = 0;
            // Opacity and tint can only decrease alpha.
            if (texture && texture->native_tail_alpha < 255 &&
                texture->native_tail_alpha < cutout_alpha_limit(material.alpha_cutoff)) {
                if (cached.uv_density < 0)
                    cached.uv_density = minimum_uv_density(*mesh);
                density = cached.uv_density;
            }
            for (const auto& row : draw.rows) {
                const auto& m = row.transform;
                // Only group dense cutouts (at least one tile per square unit).
                // Sparse UVs would push the shared split too far out to save traversal.
                const float world_density = density > 0 ? density / area_expansion(m) : 0;
                copies.push_back({&entry, m, material.double_sided, determinant(m), masked,
                                  world_density >= 1 && std::isfinite(world_density) ? world_density : 0});
            }
        }
        // No camera/frustum/group bounds enter this collector: off-screen casters stay present.
        if (state.cache.size() != wanted.size())
            std::erase_if(state.cache, [&](const auto& item) {
                const auto& cached = item.second;
                return cached.index >= wanted.size() || wanted[cached.index].entry != &cached.entry;
            });
        if (!state.pool) {
            const auto probe_bytes = probes ? probe_material_offset + sizeof(ProbeMaterial) * state.limits.instances : 0;
            auto pool = std::make_shared<Pool>(*state.alive, state.budget, state.pipeline, state.limits, state.stats,
                                               wanted, probe_bytes);
            state.pool_owner =
                state.device->own_native(pool, [](void* p) noexcept { static_cast<Pool*>(p)->cleanup(); });
            state.pool = std::move(pool);
            // Eight pending native submissions plus the recording currently being prepared.
            while (state.recordings.size() < 9)
                state.add_recording();
        }
        for (const auto& input : wanted) {
            auto& entry = *input.entry;
            if (!entry.blas)
                entry.blas = state.pool->mesh(*entry.key);
            if (input.mapped)
                state.pool->hit_attributes(*entry.blas, *entry.key);
        }
        for (const auto& copy : copies) {
            VkAccelerationStructureInstanceKHR instance{};
            for (int row = 0; row < 3; ++row)
                for (int column = 0; column < 4; ++column)
                    instance.transform.matrix[row][column] = copy.transform.at(row, column);
            // The second segment of trace_scene selects bit 0 only.
            instance.mask = copy.cutout_density > 0 ? 2 : 255;
            instance.instanceCustomIndex = static_cast<u32>(instances.size());
            // Vulkan facing is determined in object space: mirror parity must be explicit.
            instance.flags = copy.double_sided ? VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR
                             : copy.det < 0    ? VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR
                                               : 0;
            if (copy.masked)
                instance.flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
            instance.accelerationStructureReference = copy.entry->blas->address;
            instances.push_back(instance);
        }
        if (state.current && state.current->instances.size() == instances.size() &&
            (instances.empty() || std::memcmp(state.current->instances.data(), instances.data(),
                                              instances.size() * sizeof(instances[0])) == 0)) {
            ++state.stats->cache_hits;
            return true;
        }
        state.current.reset();
        state.current = state.pool->scene(instances, wanted);
        ++state.geometry_revision;
        state.stats->instances = static_cast<u32>(instances.size());
        if (probes)
            state.pool->warm_probes(probe_material_offset + sizeof(ProbeMaterial) * state.limits.instances, false);
        state.pool->warm_meshes(state.cache.size());
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        state.current.reset();
        state.copies.clear();
        state.wanted.clear();
        std::erase_if(state.cache, [](const auto& item) { return !item.second.entry.blas; });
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
static bool validate_ray_materials(const NativeRayDraws& geometry, bool reflections, std::string& error) {
    error.clear();
    try {
        if (const auto* scene = geometry.scene) {
            const auto& lights = scene->lights;
            native_require(reflections || scene->global_illumination.emitters == GiEmitters3D::Probes,
                           "native GI requires probe-only emitters");
            native_require(!lights.environment && !scene->sky.enabled && lights.points.empty() &&
                               lights.spots.empty() && lights.fill.color.r == 0 && lights.fill.color.g == 0 &&
                               lights.fill.color.b == 0,
                           "native GI supports sun/ambient without sky maps or local/fill lights");
            native_require(scene->particle_draws().empty() && !scene->weather.active() && !scene->overlay_if_any(),
                           "native GI particle/weather/overlay geometry unsupported");
        }
        for (const auto& draw : geometry.draws) {
            const auto& m = *draw.material;
            const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh->backend().get());
            native_require(m.casts_shadow && m.receives_shadow && !m.unlit && !m.wireframe &&
                               (m.blend == Blend3D::Opaque || (m.blend == Blend3D::Mask && m.texture)) &&
                               !m.shader && !m.surface && !m.graph_maps && mesh && mesh->native_uniform_colour,
                           "native GI requires stock opaque or base-masked meshes with white vertex colours");
            native_require(!(m.texture || m.emissive_texture || (reflections && (m.normal || m.metallic_roughness))) ||
                               !mesh->native_vertices.empty(),
                           "native GI requires retained UVs and descriptor indexing for material maps");
            native_require(std::isfinite(m.uv_scale.x) && std::isfinite(m.uv_scale.y) &&
                               std::isfinite(m.uv_offset.x) && std::isfinite(m.uv_offset.y) &&
                               std::isfinite(m.alpha_cutoff), "invalid native GI UV or cutoff");
            native_require(std::isfinite(m.emissive) && m.emissive >= 0 && std::isfinite(m.emission_color.r) &&
                               std::isfinite(m.emission_color.g) && std::isfinite(m.emission_color.b) &&
                               m.emission_color.r >= 0 && m.emission_color.g >= 0 && m.emission_color.b >= 0,
                           "native GI invalid emission");
        }
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
bool NativeRayScene::validate_probe_scene(const Scene3D& scene, std::string& error) {
    NativeRayDraws draws;
    draws.assign(scene);
    return validate_ray_materials(draws, false, error);
}
bool NativeRayScene::prepare_materials(const NativeRayDraws& geometry, GpuRenderer3D* renderer, bool reflections,
                                       std::string& error, bool reuse_gi) {
    auto& state = *_state;
    try {
        state.probes_ready = false;
        state.materials.clear();
        state.maps.clear();
        state.map_ids.clear();
        state.textures.clear();
        // A shared gather has already recorded its descriptors and material upload. Keep its geometry and
        // history while preparing the reflection dispatch's own inputs, including maps unused by GI.
        if (!reuse_gi && (!validate_ray_materials(geometry, reflections, error) ||
                          !prepare_scene(geometry, error, true, reflections)))
            return false;
        const bool maps_enabled = SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(state.device->handle()),
                                                         "kin.vulkan.rt.maps", false);
        const auto bind = [&](const Texture& texture, const Material3D& m, u32 channel, u32& decode) -> u32 {
            if (!texture)
                return 0;
            const auto* gpu = GpuRenderer3D::gpu_texture(texture);
            native_require(renderer && gpu && gpu->texture().belongs_to(state.device->handle()) &&
                               !gpu->premultiplied() && !gpu->array_layers() &&
                               gpu->texture().handle() != renderer->_drawn_picture,
                           "native GI requires a sampled colour map on the same renderer");
            native_require(maps_enabled, "native GI descriptor indexing unavailable");
            const bool data = channel >= 1 && channel <= 3;
            switch (gpu->texture().format()) {
            // Gamma renderers keep sRGB bytes in UNORM views, including compressed DDS maps.
            case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM:
            case SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM:
            case SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM:
            case SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM:
            case SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM:
                if (!data)
                    decode |= channel == 0 ? 1u : 2u;
                break;
            case SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM:
            case SDL_GPU_TEXTUREFORMAT_R32_FLOAT:
                native_require(channel == 3, "native ray single-channel map requires occlusion");
                break;
            case SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM:
            case SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT:
                native_require(channel == 2 || channel == 3,
                               "native ray two-channel map requires a normal or occlusion");
                break;
            case SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT:
                native_require(reflections, "native GI unsupported colour map format");
                break; // a baked surface's linear emission or reflection channels
            case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB:
            case SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM_SRGB:
            case SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM_SRGB:
            case SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB:
            case SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB:
                break;
            default:
                throw std::runtime_error("native GI unsupported colour map format");
            }
            const auto b = renderer->texture_binding(texture, m.wrap_u, m.wrap_v, m.texture_samplers[channel]);
            native_require(b.sampler && b.texture == gpu->texture().handle(), "native GI sampler unavailable");
            const MapIdentity key{b, gpu->version()};
            auto pos = std::find(state.map_ids.begin(), state.map_ids.end(), key);
            if (pos != state.map_ids.end())
                return u32(pos - state.map_ids.begin()) + 1;
            if ((gpu->native_reflection_finish || channel == 3) && state.maps.size() == KIN_VK_PROBE_MAPS)
                return 0; // keep the authored scalar factors
            native_require(state.maps.size() < KIN_VK_PROBE_MAPS, "native GI map limit exceeded");
            state.map_ids.push_back(key);
            state.textures.push_back(texture);
            state.maps.push_back(b);
            return u32(state.maps.size());
        };
        // Sampler and UV edits can change the safe range without rebuilding the TLAS.
        const auto cutout_scale = [&](const Material3D& m, u32 base) {
            const auto* gpu = GpuRenderer3D::gpu_texture(m.texture);
            const auto sampler = m.texture_samplers[0].value_or(legacy_sampler3d(gpu->scale_mode(), m.wrap_u, m.wrap_v));
            if (sampler.mip == MipFilter3D::None || renderer->_anisotropy != 1 || renderer->_lod_bias != 0)
                return 0.f;
            // A fallback sampler may disable mips. Only trust a known material sampler.
            const auto bound = state.maps[base - 1].sampler;
            const bool known = std::any_of(renderer->_samplers.begin(), renderer->_samplers.end(),
                                           [bound](const auto& s) { return s.second == bound; });
            if (!known)
                return 0.f;
            // How far before the 2x2 mip is every sample already below cutoff?
            // Nearest switches halfway. Linear can mix in a bounded fraction of
            // the 4x4 mip while retaining the two-code margin from prepare_scene.
            const float tail = gpu->native_tail_alpha;
            const float fine = gpu->native_4x4_alpha;
            const float cutoff = cutout_alpha_limit(m.alpha_cutoff);
            float earlier = .5f;
            if (sampler.mip == MipFilter3D::Linear)
                earlier = fine <= cutoff ? 1.f : (cutoff - tail) / (fine - tail);
            // One mip earlier halves the distance, equivalent to 4x UV area.
            return std::abs(m.uv_scale.x * m.uv_scale.y) * std::exp2(2 * earlier);
        };
        const auto channel = [renderer](u8 a, u8 b) {
            if (renderer)
                return renderer->_srgb_to_linear[a] * renderer->_srgb_to_linear[b];
            return kin::srgb_to_linear(float(a) / 255) * kin::srgb_to_linear(float(b) / 255);
        };
        const bool history =
            !reflections && geometry.scene && geometry.scene->global_illumination.probes.native_adaptive_history;
        // Bind optional surface data last. Even a full descriptor table can still reflect the baked colour.
        std::vector<std::pair<const NativeRayDraw*, std::size_t>> finishes, occlusions;
        bool grouped = false;
        float min_density = std::numeric_limits<float>::max();
        for (const auto& draw : geometry.draws) {
            const auto& m = *draw.material;
            // Every accepted GI draw contributes its instances in material order.
            const auto* entry = state.copies[state.materials.size()].entry;
            u32 decode = 0;
            const auto base = bind(m.texture, m, 0, decode);
            const auto emission = bind(m.emissive_texture, m, 4, decode);
            u32 surface_maps = 0;
            if (reflections) {
                native_require(std::isfinite(m.metallic) && std::isfinite(m.roughness) && std::isfinite(m.normal_scale),
                               "invalid reflection material factors");
                static_assert(KIN_VK_PROBE_MAPS <= 255);
                const auto* mr = GpuRenderer3D::gpu_texture(m.metallic_roughness);
                if (mr && mr->native_reflection_finish) {
                    finishes.emplace_back(&draw, state.materials.size());
                } else {
                    const auto factors = bind(m.metallic_roughness, m, 1, decode);
                    const auto normal = bind(m.normal, m, 2, decode);
                    surface_maps = factors | (normal << 8);
                }
                if (uses_occlusion(m, *entry->key, maps_enabled)) {
                    native_require(std::isfinite(m.occlusion_strength), "invalid reflection occlusion strength");
                    occlusions.emplace_back(&draw, state.materials.size());
                }
                if (reuse_gi && (surface_maps || entry->smooth))
                    state.pool->hit_attributes(*entry->blas, *entry->key);
            }
            float draw_density = std::numeric_limits<float>::max();
            for (const auto& row : draw.rows) {
                const float density = state.copies[state.materials.size()].cutout_density;
                if (density > 0)
                    draw_density = std::min(draw_density, density);
                const auto tint = draw.tinted ? row.tint : colors::white;
                ProbeMaterial material;
                // Reflection-only attributes can be allocated after the first gather. Keep them out of GI history.
                const bool need_attributes = base || emission || surface_maps || (reflections && entry->smooth);
                const u32 attributes = need_attributes ? u32(entry->blas->attributes.offset / sizeof(f32)) : UINT32_MAX;
                material.triangles = {u32(entry->blas->input.offset / sizeof(f32)), entry->blas->count, attributes,
                                      surface_maps};
                material.uv = {m.uv_scale.x, m.uv_scale.y, m.uv_offset.x, m.uv_offset.y};
                material.mask = {float(m.color.a) * float(tint.a) / (255.f * 255.f), m.alpha_cutoff,
                                 float(m.emission_mode == EmissionMode3D::Independent), 0};
                const u32 bank = history ? u32(m.native_emission_group) : 0;
                native_require(bank <= 2, "invalid native emission group");
                grouped |= bank != 0;
                material.maps = {base, emission, decode, bank};
                material.albedo_side = {channel(m.color.r, tint.r), channel(m.color.g, tint.g),
                                        channel(m.color.b, tint.b), m.double_sided ? 1.f : 0.f};
                material.emission =
                    m.emission_mode == EmissionMode3D::Independent
                        ? Vec4f{m.emission_color.r * m.emissive, m.emission_color.g * m.emissive,
                                m.emission_color.b * m.emissive, 0}
                        : Vec4f{material.albedo_side.x * m.emissive, material.albedo_side.y * m.emissive,
                                material.albedo_side.z * m.emissive, 0};
                // A base-relative emissive map replaces the base colour, as in voxel GI.
                if (emission && m.emission_mode == EmissionMode3D::BaseRelative)
                    material.emission = {m.emissive, m.emissive, m.emissive, 0};
                native_require(std::isfinite(material.emission.x) && std::isfinite(material.emission.y) &&
                                   std::isfinite(material.emission.z),
                               "native GI emission overflow");
                if (reflections) {
                    // Keep the 96-byte material stride. The reflection shader needs no GI emission group.
                    material.emission.w = m.roughness;
                    material.mask.w = m.metallic;
                    material.maps[3] = std::bit_cast<u32>(m.normal_scale);
                }
                state.materials.push_back(material);
            }
            if (draw_density < std::numeric_limits<float>::max()) {
                const float scaled = draw_density * cutout_scale(m, base);
                min_density = std::isfinite(scaled) ? std::min(min_density, scaled) : 0;
            }
        }
        for (const auto& [draw, first] : finishes) {
            const auto& m = *draw->material;
            u32 decode = 0;
            const auto finish = bind(m.metallic_roughness, m, 1, decode);
            for (std::size_t i = 0; i < draw->rows.size(); ++i)
                state.materials[first + i].triangles[3] = finish << 16;
        }
        // Preserve the existing map priority. A packed ORM shared with metallic-roughness reuses its slot.
        for (const auto& [draw, first] : occlusions) {
            const auto& m = *draw->material;
            u32 decode = 0;
            const auto index = bind(m.occlusion, m, 3, decode);
            if (!index)
                continue;
            const auto* entry = state.copies[first].entry;
            // A shared GI build may not have needed attributes for an occlusion-only mesh.
            if (reuse_gi)
                state.pool->hit_attributes(*entry->blas, *entry->key);
            const u32 strength = u32(std::clamp(m.occlusion_strength, 0.f, 1.f) * 65535.f + .5f);
            for (std::size_t i = 0; i < draw->rows.size(); ++i) {
                auto& material = state.materials[first + i];
                material.triangles[2] = u32(entry->blas->attributes.offset / sizeof(f32));
                material.triangles[3] |= index << 24;
                material.maps[2] |= strength << 16;
            }
        }
        state.cutout_density = min_density < std::numeric_limits<float>::max() ? min_density : 0;
        if (!reflections)
            state.stats->emission_groups = grouped;
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
bool NativeRayScene::prepare_probes(const Scene3D& scene, std::span<const u8> shader, std::string& error, bool counted,
                                    bool adaptive, GpuRenderer3D* renderer) {
    auto& state = *_state;
    error.clear();
    try {
        state.draws.assign(scene);
        if (!prepare_materials(state.draws, renderer, false, error))
            return false;
        const bool history = scene.global_illumination.probes.native_adaptive_history;
        const bool grouped = state.stats->emission_groups;
        const u32 mode = u32(counted) | (u32(adaptive) << 1) | (u32(!state.maps.empty()) << 2);
        state.ensure_pipeline(mode, shader, counted, adaptive);
        state.probe_counted = counted;
        state.probe_adaptive = adaptive;
        state.stats->emission_change = 0;
        const auto& old = state.prior_probe_materials;
        const auto& now = state.materials;
        const bool same_scene = state.probed_geometry_revision == state.geometry_revision &&
                                state.map_ids == state.prior_map_ids && old.size() == now.size();
        const auto black = [](LinearRgb c) { return c.r == 0 && c.g == 0 && c.b == 0; };
        const auto& ground = scene.lights.ground_ambient;
        const bool emission_only = history && black(scene.lights.ambient) && (!ground.enabled || black(ground.color));
        std::array<Vec4f, 2> scales{};
        const bool reuse = grouped && same_scene && group_scales(old, now, scales);
        const bool muted = !grouped && emission_only && state.emission_only && same_scene &&
                           lamps_switched_off(old, now);
        auto& reference = state.stats->emission_reference;
        if (muted != (reference < 0))
            ++state.stats->probe_revision;
        reference = muted ? -std::abs(reference) : std::abs(reference);
        state.emission_only = emission_only;
        // GI can apply gains to a reference. Reflections always need this frame's actual emission.
        state.use_reference = reuse || muted;
        if (!state.use_reference && (adaptive || history) &&
                   (!same_scene || (!now.empty() && std::memcmp(old.data(), now.data(),
                                                                 now.size() * sizeof(ProbeMaterial)) != 0))) {
            // Discard a scaled reference before reverting to actual radiance. Ordinary edits at unit
            // gain keep the normal filter, so moving geometry cannot repeatedly clear a whole volume.
            const auto scaled = [](Vec4f g) { return g.w != 0 && g.xyz() != Vec3f{1, 1, 1}; };
            const auto& prior = state.stats->emission_scale;
            if (!grouped || scaled(prior[0]) || scaled(prior[1]))
                reference = reference % 1024 + 1; // exact in the half-precision history tile
            if (history) {
                const ProbeMaterial dark{};
                for (std::size_t i = 0; i < std::max(old.size(), now.size()); ++i) {
                    const f32 delta = emission_change(i < old.size() ? old[i] : dark, i < now.size() ? now[i] : dark,
                                                      state.prior_map_ids, state.map_ids);
                    state.stats->emission_change = std::max(state.stats->emission_change, delta);
                }
            }
            ++state.stats->probe_revision;
            state.probed_geometry_revision = state.geometry_revision;
            state.prior_probe_materials = state.materials;
            state.prior_map_ids = state.map_ids;
        }
        if (grouped) {
            if (!reuse)
                scales.fill({1, 1, 1, 0});
            for (auto& gain : scales)
                gain.w = f32(reference);
        }
        state.stats->emission_scale = scales;
        state.probes_ready = recordable(error);
        return state.probes_ready;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

bool NativeRayScene::record_probes(GpuFrame& frame, const GpuBuffer& rays, const GpuBuffer& list,
                                   const GpuTexture& probes, const GpuTexture& irradiance, const GpuTexture& moments,
                                   const NativeRayProbes& params, std::string& error,
                                   const std::shared_ptr<NativeGpuTimestamp>& timestamps,
                                   const std::shared_ptr<NativeProbeQueryLog>& query_log, u64 source_render) {
    auto& state = *_state;
    error.clear();
    try {
        if (!recordable(error))
            return false;
        const u32 mode = u32(state.probe_counted) | (u32(state.probe_adaptive) << 1) | (u32(!state.maps.empty()) << 2);
        const auto& pipeline = state.probe_pipelines[mode];
        native_require(state.probes_ready && pipeline.owner && pipeline.owner->get() &&
                           state.materials.size() == state.current->instances.size(),
                       "native GI not prepared");
        native_require(state.probe_counted == bool(query_log), "native GI query-count shader/sink mismatch");
        native_require(state.probe_adaptive == (params.adaptive[0] != 0), "native GI adaptive shader/params mismatch");
        native_require(
            params.batch[1] && params.batch[1] <= (1u << 16) && params.batch[2] >= 16 && params.batch[2] <= 256 &&
                u64(params.batch[1]) * (params.batch[2] + (state.probe_adaptive ? 16 : 0)) <= (1u << 20) &&
                list.size() >= u64(params.batch[1]) * 4,
            "native GI batch binding budget");
        for (const auto& v : params.probes)
            native_require(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w),
                           "native GI non-finite probe layout");
        const auto counts = params.probes[0];
        native_require(counts.x >= 2 && counts.y >= 2 && counts.z >= 2 &&
                           counts.x * counts.y * counts.z <= max_gi_probes && std::floor(counts.x) == counts.x &&
                           std::floor(counts.y) == counts.y && std::floor(counts.z) == counts.z &&
                           params.probes[1].w >= 1 && params.probes[1].w <= max_gi_levels &&
                           std::floor(params.probes[1].w) == params.probes[1].w && std::isfinite(params.tuning.x) &&
                           params.tuning.x > params.tuning.z && params.tuning.z > 0 && std::isfinite(params.tuning.y) &&
                           std::isfinite(params.tuning.z) && std::isfinite(params.tuning.w) && params.tuning.y >= 0 &&
                           params.tuning.w >= 0 && params.tuning.w <= 1,
                       "native GI invalid layout/distances");
        const bool split_history = irradiance.width() == u32(counts.x) * 16;
        const u32 lighting = params.batch[1] * params.batch[2];
        const u32 primary = lighting + (state.probe_adaptive ? params.batch[1] * 16 : 0);
        const bool grouped = state.stats->emission_groups;
        native_require((!grouped || split_history) && irradiance.height() == u32(counts.y) * (grouped ? 16 : 8),
                       "native GI emission group layout");
        const u32 answers = primary + (grouped ? 3 : split_history ? 1 : 0) * lighting;
        native_require((split_history || irradiance.width() == u32(counts.x) * 8) && rays.size() >= u64(answers) * 16,
                       "native GI irradiance layout or answer range");
        if (state.probe_adaptive) {
            const u64 probes_count = u64(counts.x * counts.y * counts.z) * u32(params.probes[1].w);
            native_require(params.adaptive[1] && params.adaptive[2] <= 1 && params.adaptive[3] == 0 &&
                               params.adaptive[0] >= answers &&
                               (u64(params.adaptive[0]) + probes_count) * 16 <= rays.size(),
                           "native GI adaptive state range/epoch");
        }
        for (u32 k = 0; k < u32(params.probes[1].w); ++k)
            native_require(params.probes[k + 2].w > 0, "native GI invalid probe spacing");
        (void)determinant(params.rotation);
        for (const auto& v : {params.sun_direction, params.sun_colour, params.ambient, params.ground})
            native_require(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w),
                           "native GI non-finite lighting");
        for (const auto& v : {params.sun_colour, params.ambient, params.ground})
            native_require(v.x >= 0 && v.y >= 0 && v.z >= 0, "native GI negative lighting");
        native_require(length(Vec3f{params.sun_direction.x, params.sun_direction.y, params.sun_direction.z}) > 0,
                       "native GI invalid sun direction");
        auto& recording = state.recording();
        const auto slot = std::size_t(&recording - state.recordings.data());
        native_require(slot < 9, "native GI recording slot budget exhausted");
        auto d = recording.dispatch;
        d->probe_input = state.pool->probe_inputs[slot];
        native_require(d->probe_input.size != 0, "native GI input slots unavailable");
        d->probes = params;
        // An offset in vec4s, exact in a float under the million-ray cap. Zero selects combined answers only.
        d->probes.sun_colour.w = split_history ? float(primary) : 0.f;
        d->probes.ambient.w = grouped ? float(primary + lighting) : 0.f;
        d->timestamps = timestamps;
        d->query_log = query_log;
        d->source_render = source_render;
        d->probe_counter = state.pool->probe_counters[slot];
        // The filtered alpha bound holds when adjusted density * pi * distance^2 >= rays.
        // Add a margin for LOD precision. No split when any near-only draw is unsafe.
        const float split = state.cutout_density > 0
                                ? 1.125f * std::sqrt(float(params.batch[2]) / (3.14159265f * state.cutout_density))
                                : 0;
        d->probes.batch[0] = split > params.tuning.z && split < params.tuning.x ? std::bit_cast<u32>(split) : 0;
        d->probes.batch[3] = u32(state.materials.size());
        auto* data = static_cast<u8*>(state.pool->mapped) + d->probe_input.offset;
        std::memcpy(data, &d->probes, sizeof(d->probes));
        return state.record_rays(frame, recording, mode, rays, &list, probes, irradiance, &moments, false, error);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
bool NativeRayScene::record_reflections(GpuFrame& frame, const GpuBuffer& output, const GpuTexture& depth,
                                        const GpuTexture& normals, const GpuTexture* material,
                                        const NativeRayDraws& geometry, GpuRenderer3D& renderer,
                                        NativeRayReflections params,
                                        std::span<const SDL_GPUTextureSamplerBinding, 5> lighting, NativeRayArea area,
                                        bool reuse_gi, std::string& error, bool near_light) {
    auto& state = *_state;
    error.clear();
    try {
        if (reuse_gi) {
            native_require(state.valid() && state.probes_ready && matches_reflection_meshes(geometry),
                           "native GI scene unavailable or mismatched");
        }
        if (!prepare_materials(geometry, &renderer, true, error, reuse_gi)) {
            return false;
        }
        const bool reuse_build = state.current->built || state.pending_in(frame, state.current->pending);
        native_require(!reuse_gi || reuse_build, "native GI scene has no recorded build");
        const bool mapped = !state.maps.empty();
        const u32 mode = (near_light ? State::near_mode : State::reflection_mode) + u32(mapped);
        const auto* shader = near_light ? (mapped ? "near_light_maps.comp.spv" : "near_light.comp.spv")
                                        : (mapped ? "reflection_maps.comp.spv" : "reflection.comp.spv");
        state.ensure_pipeline(mode, native_probe_shader(shader), false, false);
        const u64 pixels = u64(depth.width()) * depth.height();
        // Reflections keep three words a pixel, near light four for each 2 x 2.
        const u64 needed = near_light ? u64((depth.width() + 1) / 2) * ((depth.height() + 1) / 2) * 16 : pixels * 12;
        native_require(params.sizes.z >= 1 && params.sizes.z <= depth.width() && params.sizes.w >= 1 &&
                           params.sizes.w <= depth.height() && output.size() >= needed &&
                           output.size() <= state.pipeline.gpu->device_properties.limits.maxStorageBufferRange,
                       "native reflection output extent or storage range");
        if (params.pyramid_word) {
            const auto grid = params.prior_grid;
            native_require(params.pyramid_word == pixels * 3 && grid.x > 0 && grid.y > 0 &&
                               u32(grid.x) <= (depth.width() + 1) / 2 && u32(grid.y) <= (depth.height() + 1) / 2 &&
                               output.size() >= pixels * 12 + u64(grid.x) * grid.y * 8,
                           "native reflection picture missing");
        }
        auto& recording = state.recording();
        const auto slot = std::size_t(&recording - state.recordings.data());
        native_require(slot < state.pool->probe_inputs.size(), "native reflection recording slots exhausted");
        auto d = recording.dispatch;
        d->reflection_extent = {i32(params.sizes.z), i32(params.sizes.w)};
        if (near_light)
            d->reflection_extent = {(d->reflection_extent.x + 1) / 2, (d->reflection_extent.y + 1) / 2};
        d->reflection_bytes = needed;
        d->probe_input = state.pool->probe_inputs[slot];
        native_require(d->probe_input.size != 0, "native reflection inputs unavailable");
        params.batch[3] = u32(state.materials.size());
        native_require(params.portal_count <= params.portals.size(), "native reflection portal limit");
        native_require(params.local_probes.x >= 0 && params.local_probes.x <= max_reflection_probes3d,
                       "native reflection probe limit");
        if (area.count)
            native_require(area.ltc && area.ltc->size() >= area_light_ltc_floats * sizeof(f32) && area.emitters &&
                               area.emitters->size() >= u64(area.count) * area_light_floats_emitter * sizeof(f32),
                           "native reflection area lighting buffers too small");
        params.local_probes.z = f32(area.count);
        const auto bytes =
            offsetof(NativeRayReflections, probe_records) + u32(params.local_probes.x) * 24 * sizeof(f32);
        std::memcpy(static_cast<u8*>(state.pool->mapped) + d->probe_input.offset, &params, bytes);
        return state.record_rays(frame, recording, mode, output, nullptr, depth, normals, material, reuse_build, error,
                                 lighting, area);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
void NativeRayScene::collect_probe_queries() {
    auto& state = *_state;
    if (state.valid()) {
        state.device->retire_native();
        state.collect();
    }
}
} // namespace kin::gpu
