#include "gpu_compute3d.hpp"

#include "embedded_gpu_shader.hpp"
#include "gpu_shader_features.hpp"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_stdinc.h>
#include <algorithm>
#include <atomic>
#include <kin/core/jobs.hpp>
#include <utility>

namespace kin::gpu {

SDL_GPUComputePipeline* make_compute(SDL_GPUDevice* device, const ComputeShader& shader) {
    const std::span<const unsigned char> code = embedded_gpu_shader(shader.file);
    if (code.empty()) {
        SDL_SetError("shader not built: %.*s", static_cast<int>(shader.file.size()), shader.file.data());
        return nullptr;
    }
    std::vector<u8> edited;
    if (shader.without) {
        edited = shader_without(code, shader.without);
    }
    const ComputeSpec& spec = shader.spec;
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = shader.without ? edited.data() : code.data();
    info.code_size = shader.without ? edited.size() : code.size();
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.num_samplers = spec.samplers;
    info.num_readonly_storage_buffers = spec.readonly_buffers;
    info.num_readwrite_storage_buffers = spec.readwrite_buffers;
    info.num_readwrite_storage_textures = spec.readwrite_textures;
    info.num_uniform_buffers = spec.uniform_buffers;
    info.threadcount_x = spec.threads_x;
    info.threadcount_y = spec.threads_y;
    info.threadcount_z = spec.threads_z;
    return SDL_CreateGPUComputePipeline(device, &info);
}

ComputeBatch::ComputeBatch(SDL_GPUDevice* device, std::span<const ComputeShader> shaders)
    : _device(device), _shaders(shaders) {
    // (Not on phones: a batch holds pipelines the device's formats may rule out, which are then never taken, and their
    // drivers are given no more than they are asked for.)
#if KIN_ENABLE_THREADS && !defined(__ANDROID__)
    if (SDL_strcmp(SDL_GetGPUDeviceDriver(device), "vulkan") != 0) {
        return;
    }
    _made.resize(shaders.size());
    JobSystem jobs{JobSystemConfig{.workers = 3}}; // bounds the driver's memory too, as GpuPipelineCache::warm does
    std::atomic_size_t next = 0;
    jobs.parallel_for(jobs.worker_count() + 1, [&](i32) {
        for (std::size_t i = next.fetch_add(1); i < _shaders.size(); i = next.fetch_add(1)) {
            _made[i].pipeline = make_compute(_device, _shaders[i]);
            if (!_made[i].pipeline) {
                _made[i].error = SDL_GetError();
            }
        }
    });
#endif
}

ComputeBatch::~ComputeBatch() {
    for (const Made& made : _made) {
        if (made.pipeline) {
            SDL_ReleaseGPUComputePipeline(_device, made.pipeline);
        }
    }
}

SDL_GPUComputePipeline* ComputeBatch::take(std::string_view file, u32 without) {
    const auto it = std::ranges::find_if(
        _shaders, [&](const ComputeShader& shader) { return shader.file == file && shader.without == without; });
    if (it == _shaders.end()) {
        SDL_SetError("shader not in the batch: %.*s", static_cast<int>(file.size()), file.data());
        return nullptr;
    }
    if (_made.empty()) {
        return make_compute(_device, *it);
    }
    Made& made = _made[static_cast<std::size_t>(it - _shaders.begin())];
    if (!made.pipeline) {
        SDL_SetError("%s", made.error.c_str());
    }
    return std::exchange(made.pipeline, nullptr);
}

} // namespace kin::gpu
