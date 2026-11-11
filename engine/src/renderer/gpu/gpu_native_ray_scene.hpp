#pragma once
#include "gpu_device.hpp"

#include <kin/render3d/scene3d.hpp>
#include <memory>
#include <string>

namespace kin::gpu {
struct NativeRaySceneLimits {
    u32 meshes = 64, instances = 1024;
    u64 bytes = 32ull * 1024 * 1024;
};
struct NativeRaySceneStats {
    u64 blas_builds = 0, tlas_builds = 0, cache_hits = 0;
    u64 native_bytes = 0, peak_native_bytes = 0;
    u32 cached_meshes = 0, instances = 0;
};
// Experimental static opaque caster snapshot. Bound to one fixed-address device on the renderer thread.
// No camera/cluster culling. Changes create fresh TLAS storage; old submissions retain their snapshot.
class NativeRayScene {
public:
    NativeRayScene(GpuDevice&, const char* shader_path, NativeRaySceneLimits = {});
    ~NativeRayScene();
    NativeRayScene(const NativeRayScene&) = delete;
    bool prepare(const Scene3D&, std::string& error);
    bool record(GpuFrame&, const GpuTexture& output, const GpuTexture& depth, const GpuTexture& normals,
                std::string& error);
    void clear();
    NativeRaySceneStats stats() const;

private:
    struct State;
    std::unique_ptr<State> _state;
};
} // namespace kin::gpu
