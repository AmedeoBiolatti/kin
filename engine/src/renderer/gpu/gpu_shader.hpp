#pragma once
// Ported from v0 engine/renderer_gpu. RAII wrapper over an SDL_GPUShader.
#include "gpu_texture.hpp"

#include <SDL3/SDL.h>
#include <filesystem>
#include <kin/core/types.hpp>
#include <span>
#include <string_view>
#include <vector>

namespace kin::gpu {

class GpuDevice;

class GpuShader {
public:
    GpuShader() = default;
    GpuShader(SharedDevice device, SDL_GPUShader* shader, u32 samplers = 0, u32 storage_buffers = 0);
    ~GpuShader();

    GpuShader(const GpuShader&) = delete;
    GpuShader& operator=(const GpuShader&) = delete;
    GpuShader(GpuShader&& other) noexcept;
    GpuShader& operator=(GpuShader&& other) noexcept;

    static GpuShader from_bytes(GpuDevice& device, SDL_GPUShaderStage stage,
                                SDL_GPUShaderFormat format,
                                std::span<const u8> bytes,
                                u32 uniform_buffers = 0,
                                u32 samplers = 0,
                                u32 storage_buffers = 0);
    // One of the engine's own SPIR-V shaders, built into it (embedded_gpu_shader);
    // throws if this build has none by that name (glslc was not found).
    static GpuShader from_embedded(GpuDevice& device, SDL_GPUShaderStage stage,
                                   std::string_view file_name,
                                   u32 uniform_buffers = 0,
                                   u32 samplers = 0,
                                   u32 storage_buffers = 0);
    static GpuShader from_file(GpuDevice& device, SDL_GPUShaderStage stage,
                               SDL_GPUShaderFormat format,
                               const std::filesystem::path& path,
                               u32 uniform_buffers = 0,
                               u32 samplers = 0);

    SDL_GPUShader* handle() const { return _shader; }
    // Fragment sampler slots the shader declares; draws must bind all of them.
    u32 samplers() const { return _samplers; }
    // Fragment storage buffer slots (after the samplers in set 2).
    u32 storage_buffers() const { return _storage_buffers; }
    u32 uniform_buffers() const { return _uniform_buffers; }
    // One of the engine's own: its SPIR-V, for the life of the program (from_embedded); empty for another.
    std::span<const u8> embedded_code() const { return _embedded; }
    bool belongs_to(SDL_GPUDevice* device) const { return _device && *_device == device; }
    explicit operator bool() const { return _shader && _device && *_device; }

private:
    void release();

    SharedDevice _device;
    SDL_GPUShader* _shader = nullptr;
    u32 _samplers = 0;
    u32 _storage_buffers = 0;
    u32 _uniform_buffers = 0;
    std::span<const u8> _embedded;
};

std::vector<u8> read_shader_file(const std::filesystem::path& path);

} // namespace kin::gpu
