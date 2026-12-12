#pragma once

#include "gpu_buffer.hpp"
#include "gpu_shader.hpp"

#include <chrono>
#include <kin/render3d/backend3d.hpp>
#include <memory>
#include <optional>
#include <vector>

namespace kin {
class GpuRenderer2DBackend;
}

namespace kin::gpu {
struct GpuSharedFence;

struct GpuExposureReadback {
    SharedDevice device;
    SDL_GPUTransferBuffer* transfer = nullptr;
    std::shared_ptr<GpuSharedFence> fence;
    bool recorded = false; // downloaded into in commands not yet fenced
    std::optional<f32> value;
    GpuExposureReadback() = default;
    GpuExposureReadback(const GpuExposureReadback&) = delete;
    GpuExposureReadback& operator=(const GpuExposureReadback&) = delete;
    ~GpuExposureReadback();
    // Reads the copy if its fence has signalled (never waits); true when one is in flight.
    bool poll();
};

struct PostProgram3D {
    std::vector<u8> code;
    GpuShader shader;
};

// Targets and temporal state belong to one view. No draw lists or mesh state enter the recorder.
struct GpuPostView3D {
    std::shared_ptr<PostProgram3D> custom_bloom, filter;
    std::array<f32, 4> bloom_params{}, filter_params{};
    bool before_temporal = false;
    GpuTexture filtered;
    GpuTexture _bloom_a, _bloom_b; // HDR with bloom: half size
    // ViewOptions3D::auto_exposure: the histogram and the adapted exposure (exposure_histogram/adapt.comp), whether it
    // holds a metered exposure yet, and the clocks the time between renders is measured with.
    std::shared_ptr<GpuBuffer> _exposure;
    bool _exposure_valid = false;
    bool _exposure_time_seen = false;
    f32 _exposure_time = 0.0f;
    std::chrono::steady_clock::time_point _exposure_wall{};
    std::shared_ptr<GpuExposureReadback> _exposure_read;
    u32 _grain_frame = 0; // Film3D::grain's pattern, a new one each render
    // With Glow3D (made by the first render that asks): the chain's levels down (half the view's size, then each half
    // the one before) and up, the ghosts and halo and the streaks (the second level's size), and the glow the output
    // reads (half the view's size); all RGBA16F. Whether this render used them (for age_targets).
    std::vector<GpuTexture> _glow_down, _glow_up;
    GpuTexture _glow_flare, _glow_streak, _glow_final; // dedicated final target only in reference mode
    bool _glow_used = false;
};

// Non-owning inputs, valid only while recording the current view.
struct GpuPostFrame3D {
    GpuPostView3D& state;
    const ViewOptions3D& options;
    const GpuTexture& target;
    bool reference = false;
};

class GpuPost3D {
public:
    GpuPost3D(GpuRenderer2DBackend& owner, GpuDevice& device, const GpuShader& fullscreen_shader,
              const RendererCapabilities3D& capabilities)
        : _owner(&owner), _device(&device), _fullscreen_shader(fullscreen_shader), _capabilities(capabilities) {}
    SDL_GPUGraphicsPipeline* fullscreen(SDL_GPUShader* fragment, SDL_GPUTextureFormat format) const;
    const char* configure(GpuPostView3D&, const ViewEffects3D&, Vec2i extent);
    GpuTexture linear_target(Vec2i size);
    bool filter(SDL_GPUCommandBuffer*, GpuPostView3D&, const GpuTexture& colour, const GpuTexture& depth,
                const GpuTexture& normals);
    void warm_up(GpuPostFrame3D view, bool hdr, const CameraEffects3D& effects, bool dither);
    const GpuTexture* bloom(SDL_GPUCommandBuffer*, GpuPostFrame3D, const GpuTexture&, RenderDebugStats3D&,
                            const CameraEffects3D&);
    bool finish_view(SDL_GPUCommandBuffer*, GpuPostFrame3D, const GpuTexture&, bool plain, bool dither,
                     RenderDebugStats3D&, const CameraEffects3D&, const GpuTexture* bloom, bool metered);
    // The output with the lens, film and grade on (finish_view's when any is).
    bool record_output_effects(SDL_GPUCommandBuffer*, GpuPostFrame3D view, const GpuTexture& source,
                               const GpuTexture* bloom, const OutputOptions3D&, const CameraEffects3D& effects,
                               SDL_GPUBuffer* exposure, RenderDebugStats3D&);
    // Glow3D over `source`: the glow the output reads (half size), or null where it cannot (kin's own bloom then).
    // `base` is kin's own bloom, already recorded, when the glow is not wide.
    const GpuTexture* record_glow(SDL_GPUCommandBuffer*, GpuPostFrame3D view, const GpuTexture& source,
                                  const Glow3D& glow, const GpuTexture* base, f32 threshold, RenderDebugStats3D&);
    // A Grade3D LUT's strip as a texture, uploaded once while the LUT lives.
    const GpuTexture* lut_texture(const std::shared_ptr<const ColorLut>& lut);
    // ViewOptions3D::auto_exposure: meters `source` into the view's exposure buffer and adapts it; false (the view is
    // output with its plain exposure) where it can't.
    bool meter_exposure(SDL_GPUCommandBuffer* commands, GpuPostFrame3D view, const GpuTexture& source, f32 time,
                        RenderDebugStats3D&);
    bool post_pass(SDL_GPUCommandBuffer*, const GpuTexture&, SDL_GPUShader*, std::span<const SDL_GPUTexture* const>,
                   const std::array<f32, 4>&, SDL_GPUBuffer* storage = nullptr);
    bool record_bloom(SDL_GPUCommandBuffer*, const GpuTexture& source, const GpuTexture& result,
                      const GpuTexture& scratch, f32 threshold, RenderDebugStats3D&);
    bool record_output(SDL_GPUCommandBuffer*, const GpuTexture& source, const GpuTexture& target,
                       const GpuTexture* bloom, const OutputOptions3D&, RenderDebugStats3D&,
                       SDL_GPUBuffer* exposure = nullptr);

private:
    std::shared_ptr<PostProgram3D> program(std::span<const u8> code, u32 samplers);
    std::vector<std::shared_ptr<PostProgram3D>> _programs;
    // The native renderer initializes the embedded shaders and retires the compute pipelines.
    friend class GpuRenderer3D;
    GpuRenderer2DBackend* _owner;
    GpuDevice* _device;
    const GpuShader& _fullscreen_shader;
    const RendererCapabilities3D& _capabilities;
    GpuShader _bloom_shader;         // bloom.frag
    GpuShader _output_shader;        // view_output.frag
    GpuShader _output_dither_shader; // view_output_dither.frag: view_output.frag with a dither, for a view with a sky
    // ViewOptions3D::auto_exposure: the output's variants that read the adapted exposure, and the metering.
    GpuShader _output_auto_shader;                                  // view_output_auto.frag
    GpuShader _output_dither_auto_shader;                           // view_output_dither_auto.frag
    SDL_GPUComputePipeline* _exposure_histogram_pipeline = nullptr; // exposure_histogram.comp
    SDL_GPUComputePipeline* _exposure_adapt_pipeline = nullptr;     // exposure_adapt.comp
    bool _auto_exposure_warned = false;
    std::vector<std::weak_ptr<GpuExposureReadback>> _exposure_unfenced; // recorded this frame, fenced at its submit
    // CameraEffects3D's lens, film and grade: view_output_effects.frag, a storage buffer to bind where the view has no
    // adapted exposure, the LUTs' textures (by the LUT they were made from), and whether it was asked for in vain.
    GpuShader _output_effects_shader;
    std::shared_ptr<GpuBuffer> _effects_no_exposure;
    struct LutTexture {
        std::weak_ptr<const ColorLut> source;
        const ColorLut* key = nullptr;
        Texture texture;
    };
    std::vector<LutTexture> _lut_textures;
    bool _effects_warned = false;
    // Glow3D: glow_down/_up/_flare/_streak/_compose.comp.
    SDL_GPUComputePipeline* _glow_down_pipeline = nullptr;
    SDL_GPUComputePipeline* _glow_up_pipeline = nullptr;
    SDL_GPUComputePipeline* _glow_flare_pipeline = nullptr;
    SDL_GPUComputePipeline* _glow_streak_pipeline = nullptr;
    SDL_GPUComputePipeline* _glow_compose_pipeline = nullptr;
    bool _glow_warned = false;
};
} // namespace kin::gpu
