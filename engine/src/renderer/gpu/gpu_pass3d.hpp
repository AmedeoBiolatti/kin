#pragma once

#include "gpu_texture.hpp"

#include <kin/platform/log.hpp>
#include <span>

namespace kin::gpu {

constexpr SDL_GPUTextureFormat hdr_format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
inline SDL_GPUSampleCount sample_count(u32 samples) {
    return samples >= 8   ? SDL_GPU_SAMPLECOUNT_8
           : samples >= 4 ? SDL_GPU_SAMPLECOUNT_4
           : samples >= 2 ? SDL_GPU_SAMPLECOUNT_2
                          : SDL_GPU_SAMPLECOUNT_1;
}

inline constexpr SDL_GPUTextureFormat pick_format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT; // position, id
// Ambient occlusion: the pre-pass's world normals (octahedral, two floats), and the result.
inline constexpr SDL_GPUTextureFormat ao_normal_format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
inline constexpr SDL_GPUTextureFormat ao_format = SDL_GPU_TEXTUREFORMAT_R8G8_UNORM; // full/detail AO
inline constexpr SDL_GPUTextureFormat contact_format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
inline constexpr u64 ao_chain_min_pixels =
    1'500'000; // the linear depth chain pays from about 1080p up (1280 x 720 is 0.92 M, 1920 x 1080 2.07 M)
inline constexpr u32 ao_chain_levels = 5; // the occlusion's linear depth chain
inline constexpr SDL_GPUTextureFormat hiz_format =
    SDL_GPU_TEXTUREFORMAT_R32_FLOAT; // the depth pyramid (Lod3D::occlusion)

// ViewOptions3D::auto_exposure's state (exposure_histogram/adapt.comp): 128 bins, then the exposure and its target.
constexpr u32 exposure_state_bytes = (128 + 4) * sizeof(u32);
constexpr SDL_GPUBufferUsageFlags exposure_buffer_usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                                                          SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                                                          SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;

inline void set_viewport(SDL_GPURenderPass* pass, u32 width, u32 height, f32 min_depth = 0.0f, f32 max_depth = 1.0f) {
    const SDL_GPUViewport viewport{0.0f, 0.0f, static_cast<f32>(width), static_cast<f32>(height), min_depth, max_depth};
    SDL_SetGPUViewport(pass, &viewport);
}

// One compute pass over `target`'s texels in groups of 8 x 8: `inputs` sampled, the uniforms pushed.
// False if the pass could not begin (nothing was recorded).
inline bool compute_pass(SDL_GPUCommandBuffer* commands, SDL_GPUComputePipeline* pipeline, const GpuTexture& target,
                         std::span<const SDL_GPUTextureSamplerBinding> inputs, const void* uniforms, u32 bytes,
                         Vec2i part = {}) { // (`part`: only so much of it, from the top-left)
    const SDL_GPUStorageTextureReadWriteBinding output{
        .texture = target.handle(), .mip_level = 0, .layer = 0, .cycle = false};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    SDL_BindGPUComputePipeline(pass, pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), static_cast<u32>(inputs.size()));
    SDL_PushGPUComputeUniformData(commands, 0, uniforms, bytes);
    const u32 w = part.x > 0 ? static_cast<u32>(part.x) : target.width(),
              h = part.y > 0 ? static_cast<u32>(part.y) : target.height();
    SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

// Says `message` the first time only: `warned` is the caller's flag.
inline void warn_once(bool& warned, const char* message) {
    if (!warned) {
        warned = true;
        KIN_LOG_WARN("render", message);
    }
}

} // namespace kin::gpu
