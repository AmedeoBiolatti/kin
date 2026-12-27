#pragma once

#include <SDL3/SDL_gpu.h>
#include <cstddef>
#include <kin/core/types.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kin::gpu {

// All compute shaders use one uniform block. Resource counts and workgroup
// dimensions are explicit for each; unspecified create-info fields stay zero.
struct ComputeSpec {
    u32 samplers = 0;
    u32 readonly_buffers = 0, readwrite_buffers = 0;
    u32 readwrite_textures = 1;
    u32 threads_x = 8, threads_y = 8, threads_z = 1;
    u32 uniform_buffers = 1;
};

// One of the engine's own compute shaders (embedded_gpu_shader), `without` some of its features
// (gpu_shader_features.hpp).
struct ComputeShader {
    std::string_view file;
    ComputeSpec spec;
    u32 without = 0;
};

// Null, with SDL_GetError saying why, where it is not built in or the driver refuses it.
SDL_GPUComputePipeline* make_compute(SDL_GPUDevice* device, const ComputeShader& shader);

// Pipelines wanted together: a driver without them in its cache takes from a few ms to over a second for each, so they
// are made on a few threads at once where it can (threaded Vulkan builds), else each as it is taken. `shaders` (kept
// by the caller) goes slowest first, so that a long one does not start last.
class ComputeBatch {
public:
    ComputeBatch(SDL_GPUDevice* device, std::span<const ComputeShader> shaders);
    ~ComputeBatch(); // releases those not taken
    ComputeBatch(const ComputeBatch&) = delete;
    ComputeBatch& operator=(const ComputeBatch&) = delete;

    // The caller's from then on; as make_compute's.
    SDL_GPUComputePipeline* take(std::string_view file, u32 without = 0);

private:
    struct Made {
        SDL_GPUComputePipeline* pipeline = nullptr;
        std::string error; // SDL's is the making thread's
    };
    SDL_GPUDevice* _device;
    std::span<const ComputeShader> _shaders;
    std::vector<Made> _made; // empty: made as they are taken
};

} // namespace kin::gpu
