#pragma once
#include "gpu_device.hpp"

#include <kin/render3d/scene3d.hpp>
#include <memory>
#include <string>

namespace kin::gpu {
struct NativeGpuTimestamp;
struct NativeRaySceneLimits {
    u32 meshes = 64, instances = 1024;
    u64 bytes = 32ull * 1024 * 1024;
    bool blas_fast_build = false;
};
struct NativeRaySceneStats {
    bool blas_fast_build = false;
    u64 blas_builds = 0, tlas_builds = 0, cache_hits = 0;
    u64 native_bytes = 0, peak_native_bytes = 0;
    u64 buffer_allocations = 0, buffer_frees = 0;
    u64 blas_creations = 0, tlas_creations = 0, descriptor_sets = 0, slot_reuses = 0;
    u32 cached_meshes = 0, instances = 0;
};
// Must match the camera that produced the unjittered geometry attachments.
// Distances and normal offset are world units; direction points toward the selected light.
struct NativeRayShadow {
    Camera3D camera;
    Vec3f toward_light{0, 1, 0};
    f32 max_distance = 100, normal_offset = .002f, min_distance = .001f;
};
// Experimental static opaque caster snapshot. Bound to one fixed-address device on the renderer thread.
// No camera/cluster culling. Changes use fence-retired slots in a fixed native memory arena.
class NativeRayScene {
public:
    NativeRayScene(GpuDevice&, const char* shader_path, NativeRaySceneLimits = {});
    NativeRayScene(GpuDevice&, std::span<const u8> shader, NativeRaySceneLimits = {});
    ~NativeRayScene();
    static bool validate_shadow(Vec2i extent, const NativeRayShadow&, std::string& error);
    NativeRayScene(const NativeRayScene&) = delete;
    bool prepare(const Scene3D&, std::string& error);
    bool recordable(std::string& error) const;
    bool record(GpuFrame&, const GpuTexture& output, const GpuTexture& depth, const GpuTexture& normals,
                std::string& error, const NativeRayShadow& = {}, const std::shared_ptr<NativeGpuTimestamp>& = {});
    void clear();
    NativeRaySceneStats stats() const;

private:
    struct State;
    std::unique_ptr<State> _state;
};
} // namespace kin::gpu
