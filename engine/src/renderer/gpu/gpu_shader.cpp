#include "gpu_shader.hpp"
#include "embedded_gpu_shader.hpp"

#include "gpu_device.hpp"
#include "gpu_memory.hpp"

#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace kin::gpu {

namespace {

std::runtime_error sdl_error(std::string_view prefix) {
    std::string message{prefix};
    message += ": ";
    message += SDL_GetError();
    return std::runtime_error(message);
}

} // namespace

GpuShader::GpuShader(SharedDevice device, SDL_GPUShader* shader, u32 samplers, u32 storage_buffers)
    : _device(std::move(device)), _shader(shader), _samplers(samplers), _storage_buffers(storage_buffers) {}

GpuShader::~GpuShader() {
    release();
}

GpuShader::GpuShader(GpuShader&& other) noexcept
    : _device(std::exchange(other._device, {})), _shader(std::exchange(other._shader, nullptr)),
      _samplers(std::exchange(other._samplers, 0u)), _storage_buffers(std::exchange(other._storage_buffers, 0u)),
      _uniform_buffers(std::exchange(other._uniform_buffers, 0u)), _embedded(std::exchange(other._embedded, {})) {}

GpuShader& GpuShader::operator=(GpuShader&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    release();
    _device = std::exchange(other._device, {});
    _shader = std::exchange(other._shader, nullptr);
    _samplers = std::exchange(other._samplers, 0u);
    _storage_buffers = std::exchange(other._storage_buffers, 0u);
    _uniform_buffers = std::exchange(other._uniform_buffers, 0u);
    _embedded = std::exchange(other._embedded, {});
    return *this;
}

GpuShader GpuShader::from_bytes(GpuDevice& device, SDL_GPUShaderStage stage,
                                SDL_GPUShaderFormat format,
                                std::span<const u8> bytes,
                                u32 uniform_buffers,
                                u32 samplers,
                                u32 storage_buffers) {
    if (bytes.empty()) {
        throw std::runtime_error("GpuShader::from_bytes failed: bytecode is empty");
    }

    SDL_GPUShaderCreateInfo info{};
    info.code = bytes.data();
    info.code_size = bytes.size();
    info.entrypoint = "main";
    info.format = format;
    info.stage = stage;
    info.num_uniform_buffers = uniform_buffers;
    info.num_samplers = samplers;
    info.num_storage_buffers = storage_buffers;

    SDL_GPUShader* shader = tracked_create_shader(device.handle(), &info);
    if (!shader) {
        throw sdl_error("SDL_CreateGPUShader failed");
    }
    GpuShader made{device.shared(), shader, samplers, storage_buffers};
    made._uniform_buffers = uniform_buffers;
    return made;
}

GpuShader GpuShader::from_file(GpuDevice& device, SDL_GPUShaderStage stage,
                               SDL_GPUShaderFormat format,
                               const std::filesystem::path& path,
                               u32 uniform_buffers,
                               u32 samplers) {
    const std::vector<u8> bytes = read_shader_file(path);
    return from_bytes(device, stage, format, bytes, uniform_buffers, samplers);
}

GpuShader GpuShader::from_embedded(GpuDevice& device, SDL_GPUShaderStage stage, std::string_view file_name,
                                   u32 uniform_buffers, u32 samplers, u32 storage_buffers) {
    const std::span<const unsigned char> bytes = embedded_gpu_shader(file_name);
    if (bytes.empty()) {
        throw std::runtime_error("shader " + std::string{file_name} +
                                 " is not built into this engine (glslc was not found when it was built)");
    }
    GpuShader made =
        from_bytes(device, stage, SDL_GPU_SHADERFORMAT_SPIRV, bytes, uniform_buffers, samplers, storage_buffers);
    made._embedded = bytes;
    return made;
}

void GpuShader::release() {
    if (_device && *_device && _shader) {
        tracked_release_shader(*_device, _shader);
    }
    _device = nullptr;
    _shader = nullptr;
    _samplers = 0;
}

std::vector<u8> read_shader_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("Failed to open shader file: " + path.string());
    }
    const std::streamsize size = file.tellg();
    if (size <= 0) {
        throw std::runtime_error("Shader file is empty: " + path.string());
    }
    std::vector<u8> bytes(static_cast<std::size_t>(size));
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) {
        throw std::runtime_error("Failed to read shader file: " + path.string());
    }
    return bytes;
}

} // namespace kin::gpu
