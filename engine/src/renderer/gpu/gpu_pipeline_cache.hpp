#pragma once
// Caches SDL_GPU graphics pipelines keyed by what they are made from
// (GpuPipelineKey): shaders, blend mode, colour-target format, vertex layout,
// and the depth, stencil, culling and sample count of the pass they draw in.
// Shared by the 2D path, custom material/effect shaders and 3D views.
#include "gpu_geometry_batch.hpp" // GpuBlendMode

#include <SDL3/SDL.h>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kin {
class JobSystem;
}

namespace kin::gpu {

class GpuShader;

// What a draw does with the depth buffer (3D views). Depth is reverse Z
// (kin/core/math3d.hpp): nearer is greater, so a fragment passes where its
// depth is greater than or equal to what is there.
// Overwrite: no test, every fragment's depth written (a depth target cleared in part, by a draw).
enum class GpuDepthTest : u8 { None, TestWrite, Test, Overwrite };
// Which triangles are not drawn; counter-clockwise ones (as glTF winds them)
// face the front.
enum class GpuCull : u8 { None, Back, Front };

struct GpuPipelineKey {
    SDL_GPUShader* vertex = nullptr;
    SDL_GPUShader* fragment = nullptr;
    GpuBlendMode blend = GpuBlendMode::Alpha;
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID; // the colour target's
    GpuVertexLayout layout = GpuVertexLayout::Triangles;
    // The depth-stencil target attached to the pass (INVALID: none), which
    // `stencil` and `depth` test or write.
    SDL_GPUTextureFormat depth_stencil = SDL_GPU_TEXTUREFORMAT_INVALID;
    GpuStencilOp stencil = GpuStencilOp::None;
    GpuDepthTest depth = GpuDepthTest::None;
    GpuCull cull = GpuCull::None;
    SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1; // the pass's targets'
    // Triangles' edges only; drawn filled where the device has no line fill mode.
    bool wireframe = false;
    // No colour target, depth only (a shadow map); `format` is ignored.
    bool depth_only = false;
    // Pulled toward the camera (reverse Z), drawn over the faces it lies on:
    // wireframes, lines on the ground.
    bool depth_bias = false;
    // A second colour target (3D: the velocity temporal anti-aliasing reads, written by the main pass). Never blended;
    // `extra_write` false masks every channel, so a blended or wireframe draw leaves it as it is.
    SDL_GPUTextureFormat extra_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    bool extra_write = false;
    // A coverage pass can update R while retaining the motion in BA.
    SDL_GPUColorComponentFlags write_mask =
        SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;

    // ShaderFeature bits the fragment shader may do without (GpuPipelineCache::offer): the pipeline it has is one
    // without those the shader knows of once that is made, the whole one until then.
    u32 without = 0;

    friend bool operator==(const GpuPipelineKey&, const GpuPipelineKey&) = default;
};

class GpuPipelineCache {
public:
    GpuPipelineCache();
    ~GpuPipelineCache();

    GpuPipelineCache(const GpuPipelineCache&) = delete;
    GpuPipelineCache& operator=(const GpuPipelineCache&) = delete;

    void init(SDL_GPUDevice* device) { _device = device; }

    // Returns a cached pipeline or creates one. Returns nullptr on failure.
    SDL_GPUGraphicsPipeline* get(const GpuPipelineKey& key);
    // Create missing variants together at load time. Only the device calls can run on workers.
    void warm(std::span<const GpuPipelineKey> keys, JobSystem* jobs);
    // The 2D path's: no depth test, no culling, one sample. `depth_stencil`:
    // the format of the stencil attached to the pass (INVALID: none), which
    // `stencil` tests or writes.
    SDL_GPUGraphicsPipeline* get(SDL_GPUShader* vertex, SDL_GPUShader* fragment, GpuBlendMode blend,
                                 SDL_GPUTextureFormat target_format,
                                 GpuVertexLayout layout = GpuVertexLayout::Triangles,
                                 SDL_GPUTextureFormat depth_stencil = SDL_GPU_TEXTUREFORMAT_INVALID,
                                 GpuStencilOp stencil = GpuStencilOp::None) {
        return get(GpuPipelineKey{.vertex = vertex,
                                  .fragment = fragment,
                                  .blend = blend,
                                  .format = target_format,
                                  .layout = layout,
                                  .depth_stencil = depth_stencil,
                                  .stencil = stencil});
    }

    // Lets pipelines be made without some of `fragment`'s features (gpu_shader_features.hpp). `code` is its SPIR-V,
    // copied with `keep` (up to 32 MB of them: past that a shader stays whole), else it must outlive the cache. A
    // shader with no such constants is left as it is.
    void offer(const GpuShader& fragment, std::span<const u8> code, bool keep);
    // Takes in what the worker has made since the last call (once a frame; not while a pass is recorded).
    void collect();
    // Pipelines asked for and not made yet.
    std::size_t pending() const { return _pending; }

    // How many pipelines are made.
    std::size_t size() const { return _entries.size(); }
    u64 revision() const { return _revision; } // invalidates retained pipeline pointers after forget/destroy

    void destroy();
    // Releases the pipelines made with `fragment` (it is being replaced). SDL
    // keeps them until the GPU is done with them.
    void forget(SDL_GPUShader* fragment);

    // Calls fn(vertex, fragment, blend, format, layout) for each pipeline made
    // without a depth-stencil target (those with one are made when a clip or
    // a 3D view first needs them).
    template <typename Fn> void for_each(Fn&& fn) const {
        for (const Entry& e : _entries) {
            if (e.key.depth_stencil == SDL_GPU_TEXTUREFORMAT_INVALID) {
                fn(e.key.vertex, e.key.fragment, e.key.blend, e.key.format, e.key.layout);
            }
        }
    }

private:
    struct Entry {
        GpuPipelineKey key;
        SDL_GPUGraphicsPipeline* pipeline = nullptr;
    };

    struct Hash {
        std::size_t operator()(const GpuPipelineKey& key) const;
    };

    // The features of one shader, and its modules without some of them.
    struct Features {
        std::vector<u8> kept;
        std::span<const u8> code;
        SDL_GPUShaderCreateInfo info{};
        u32 has = 0;
        std::vector<std::pair<u32, SDL_GPUShader*>> without;
    };
    struct Worker;

    // `fragment`: in place of the key's own.
    SDL_GPUGraphicsPipeline* create(const GpuPipelineKey& key, SDL_GPUShader* fragment = nullptr) const;
    void ask(const GpuPipelineKey& key, Features& features);
    void drop_features(SDL_GPUShader* fragment);
    SDL_GPUGraphicsPipeline* remember(const GpuPipelineKey& key, SDL_GPUGraphicsPipeline* pipeline, u64 elapsed);

    SDL_GPUDevice* _device = nullptr;
    std::vector<Entry> _entries;
    std::unordered_map<GpuPipelineKey, std::size_t, Hash> _index; // into _entries
    // Those that could not be made, and how many times more they are asked for before another try (a draw asks each
    // frame: a driver that refused one is not asked again for each).
    std::unordered_map<GpuPipelineKey, u32, Hash> _failed;
    u64 _revision = 1;
    std::unordered_map<SDL_GPUShader*, Features> _features;
    std::unordered_set<GpuPipelineKey, Hash> _asked; // with `without`: once each, made or not
    std::size_t _pending = 0, _kept_bytes = 0;
    std::unique_ptr<Worker> _worker; // started by the first one asked for
};

} // namespace kin::gpu
