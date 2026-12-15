#include "gpu_pipeline_cache.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <optional>
#include <string>
#include <unordered_set>

namespace kin::gpu {

namespace {

void set_blend(SDL_GPUColorTargetBlendState& blend, GpuBlendMode mode) {
    blend.color_write_mask =
        SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;
    switch (mode) {
    case GpuBlendMode::Replace:
        blend.enable_blend = false;
        break;
    case GpuBlendMode::Additive:
        blend.enable_blend = true;
        blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
        blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    case GpuBlendMode::Multiply:
        blend.enable_blend = true;
        blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR;
        blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
        blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    case GpuBlendMode::Max:
    case GpuBlendMode::Min: {
        // The factors are ignored by MIN and MAX (Vulkan, D3D12, Metal alike).
        const SDL_GPUBlendOp op = mode == GpuBlendMode::Max ? SDL_GPU_BLENDOP_MAX : SDL_GPU_BLENDOP_MIN;
        blend.enable_blend = true;
        blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.color_blend_op = op;
        blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.alpha_blend_op = op;
        break;
    }
    case GpuBlendMode::PremultipliedAdditive:
        blend.enable_blend = true;
        blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
        blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    case GpuBlendMode::Premultiplied:
        blend.enable_blend = true;
        blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
        blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    case GpuBlendMode::Alpha:
    default:
        blend.enable_blend = true;
        blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
        blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        break;
    }
}

} // namespace

GpuPipelineCache::~GpuPipelineCache() {
    destroy();
}

void GpuPipelineCache::forget(SDL_GPUShader* fragment) {
    ++_revision;
    std::erase_if(_entries, [&](const Entry& e) {
        if (e.key.fragment != fragment) {
            return false;
        }
        if (_device && e.pipeline) {
            SDL_ReleaseGPUGraphicsPipeline(_device, e.pipeline);
        }
        return true;
    });
    _failed.clear();
    _index.clear();
    for (std::size_t i = 0; i < _entries.size(); ++i)
        _index.emplace(_entries[i].key, i);
}

void GpuPipelineCache::destroy() {
    ++_revision;
    if (_device) {
        for (Entry& e : _entries) {
            if (e.pipeline) {
                SDL_ReleaseGPUGraphicsPipeline(_device, e.pipeline);
            }
        }
    }
    _entries.clear();
    _index.clear();
    _failed.clear();
}

std::size_t GpuPipelineCache::Hash::operator()(const GpuPipelineKey& key) const {
    u64 h = 0x9E3779B97F4A7C15ull;
    const auto mix = [&](u64 v) {
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    };
    mix(reinterpret_cast<std::uintptr_t>(key.vertex));
    mix(reinterpret_cast<std::uintptr_t>(key.fragment));
    mix(u64(key.blend) | u64(key.layout) << 8 | u64(key.stencil) << 16 | u64(key.depth) << 24 | u64(key.cull) << 32 |
        u64(key.samples) << 40 | u64(key.depth_only) << 48);
    mix(u64(key.format) | u64(key.depth_stencil) << 32);
    return static_cast<std::size_t>(h);
}

SDL_GPUGraphicsPipeline* GpuPipelineCache::get(const GpuPipelineKey& key) {
    if (const auto it = _index.find(key); it != _index.end())
        return _entries[it->second].pipeline;
    if (!_device || !key.vertex || !key.fragment) {
        return nullptr;
    }
    if (const auto it = _failed.find(key); it != _failed.end()) {
        if (it->second > 0) {
            --it->second;
            return nullptr;
        }
        _failed.erase(it);
    }
    const u64 start = SDL_GetTicksNS();
    auto* pipeline = create(key);
    return remember(key, pipeline, SDL_GetTicksNS() - start);
}

void GpuPipelineCache::warm(std::span<const GpuPipelineKey> keys, JobSystem* jobs) {
    if (!_device)
        return;
    std::unordered_set<GpuPipelineKey, Hash> seen;
    struct Pending {
        GpuPipelineKey key;
        SDL_GPUGraphicsPipeline* pipeline = nullptr;
        u64 elapsed = 0;
    };
    std::vector<Pending> pending;
    for (const auto& key : keys) {
        if (key.vertex && key.fragment && !_index.contains(key) && seen.insert(key).second) {
            if (_failed.contains(key))
                get(key); // honour the ordinary retry interval
            else
                pending.push_back({key});
        }
    }
    // Leave small batches, cooperative jobs and other backends on the calling thread.
    if (!KIN_ENABLE_THREADS || pending.size() < 4 || (jobs && !jobs->worker_count()) ||
        SDL_strcmp(SDL_GetGPUDeviceDriver(_device), "vulkan") != 0) {
        for (const auto& entry : pending)
            get(entry.key);
        return;
    }
    // Bound driver memory even on machines with many cores. Games without a job system
    // need the workers only while loading a cold batch.
    std::optional<JobSystem> local;
    if (!jobs)
        jobs = &local.emplace(JobSystemConfig{.workers = 3});
    std::atomic_size_t next = 0;
    jobs->parallel_for(std::min(4, jobs->worker_count() + 1), [&](i32) {
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= pending.size())
                return;
            auto& entry = pending[i];
            const u64 start = SDL_GetTicksNS();
            entry.pipeline = create(entry.key);
            entry.elapsed = SDL_GetTicksNS() - start;
        }
    });
    for (const auto& entry : pending)
        remember(entry.key, entry.pipeline, entry.elapsed);
}

SDL_GPUGraphicsPipeline* GpuPipelineCache::create(const GpuPipelineKey& key) const {
    const GpuVertexLayout layout = key.layout;
    const GpuStencilOp stencil = key.stencil;

    SDL_GPUVertexBufferDescription vb{};
    vb.slot = 0;
    SDL_GPUVertexBufferDescription vbs[2]{};
    SDL_GPUVertexAttribute
        attrs[7]{}; // at most five in the first buffer, whichever layout, and the skin's two in a second
    u32 attr_count = 0;
    u32 slot = 0;
    const auto attribute = [&](SDL_GPUVertexElementFormat format, u32 offset) {
        attrs[attr_count].location = attr_count;
        attrs[attr_count].buffer_slot = slot;
        attrs[attr_count].format = format;
        attrs[attr_count].offset = offset;
        ++attr_count;
    };
    if (layout == GpuVertexLayout::SpriteInstances) {
        vb.pitch = sizeof(GpuSpriteInstance);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_INSTANCE;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuSpriteInstance, x));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuSpriteInstance, u0));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuSpriteInstance, pivot_x));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuSpriteInstance, r));
    } else if (layout == GpuVertexLayout::SdfInstances) {
        vb.pitch = sizeof(GpuSdfInstance);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_INSTANCE;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuSdfInstance, a));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuSdfInstance, tx));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuSdfInstance, radius));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuSdfInstance, fill_r));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuSdfInstance, stroke_r));
    } else if (layout == GpuVertexLayout::ShadowPositions) {
        vb.pitch = 3 * sizeof(f32);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0);
    } else if (layout == GpuVertexLayout::MeshVertices || layout == GpuVertexLayout::SkinnedMeshVertices ||
               layout == GpuVertexLayout::LightmappedMeshVertices) {
        vb.pitch = sizeof(GpuMeshVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(GpuMeshVertex, x));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(GpuMeshVertex, nx));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GpuMeshVertex, u));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuMeshVertex, r));
    } else if (layout == GpuVertexLayout::ShapeVertices) {
        vb.pitch = sizeof(GpuShapeVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GpuShapeVertex, x));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuShapeVertex, r));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT, offsetof(GpuShapeVertex, edge));
    } else if (layout == GpuVertexLayout::ShaderVertices) {
        vb.pitch = sizeof(GpuShaderVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GpuShaderVertex, x));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GpuShaderVertex, u));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuShaderVertex, r));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(GpuShaderVertex, custom));
    } else if (layout != GpuVertexLayout::None) {
        vb.pitch = sizeof(GpuVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GpuVertex, x));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(GpuVertex, u));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuVertex, r));
    }

    vbs[0] = vb;
    u32 buffer_count = layout == GpuVertexLayout::None ? 0 : 1;
    if (layout == GpuVertexLayout::SkinnedMeshVertices) {
        // The joints (read as unsigned integers) and weights (as fractions) of the second buffer, at locations 4 and 5.
        vbs[1].slot = 1;
        vbs[1].pitch = sizeof(GpuSkinVertex);
        vbs[1].input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        slot = 1;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4, offsetof(GpuSkinVertex, j0));
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(GpuSkinVertex, w0));
        buffer_count = 2;
    } else if (layout == GpuVertexLayout::LightmappedMeshVertices) {
        // The lightmap UVs of the second buffer, at location 4.
        vbs[1].slot = 1;
        vbs[1].pitch = 2 * sizeof(f32);
        vbs[1].input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        slot = 1;
        attribute(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, 0);
        buffer_count = 2;
    }
    SDL_GPUVertexInputState vertex_input{};
    vertex_input.num_vertex_buffers = buffer_count;
    vertex_input.vertex_buffer_descriptions = vbs;
    vertex_input.num_vertex_attributes = attr_count;
    vertex_input.vertex_attributes = attrs;

    SDL_GPUColorTargetBlendState blend_state{};
    set_blend(blend_state, key.blend);
    blend_state.color_write_mask = key.write_mask;
    blend_state.enable_color_write_mask = true;
    const bool stencil_write = stencil == GpuStencilOp::Increment || stencil == GpuStencilOp::Decrement;
    if (stencil_write) {
        blend_state.color_write_mask = 0; // only the stencil changes
        blend_state.enable_color_write_mask = true;
    }

    SDL_GPUColorTargetDescription color_target{};
    color_target.format = key.format;
    color_target.blend_state = blend_state;

    SDL_GPUColorTargetDescription color_targets[2]{color_target, {}};
    u32 color_count = key.depth_only ? 0 : 1;
    if (color_count && key.extra_format != SDL_GPU_TEXTUREFORMAT_INVALID) {
        SDL_GPUColorTargetBlendState extra{};
        set_blend(extra, GpuBlendMode::Replace);
        if (!key.extra_write) {
            extra.color_write_mask = 0;
            extra.enable_color_write_mask = true;
        }
        color_targets[1].format = key.extra_format;
        color_targets[1].blend_state = extra;
        color_count = 2;
    }
    SDL_GPUGraphicsPipelineTargetInfo target_info{};
    target_info.num_color_targets = color_count;
    target_info.color_target_descriptions = color_targets;
    target_info.has_depth_stencil_target = key.depth_stencil != SDL_GPU_TEXTUREFORMAT_INVALID;
    target_info.depth_stencil_format = key.depth_stencil;

    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = key.vertex;
    info.fragment_shader = key.fragment;
    info.vertex_input_state = vertex_input;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = key.wireframe ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = key.cull == GpuCull::Back    ? SDL_GPU_CULLMODE_BACK
                                      : key.cull == GpuCull::Front ? SDL_GPU_CULLMODE_FRONT
                                                                   : SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    if (key.depth_bias) {
        info.rasterizer_state.enable_depth_bias = true;
        info.rasterizer_state.depth_bias_constant_factor = 2.0f;
        info.rasterizer_state.depth_bias_slope_factor = 1.0f;
    }
    info.multisample_state.sample_count = key.samples;
    info.target_info = target_info;
    if (key.depth != GpuDepthTest::None && key.depth_stencil != SDL_GPU_TEXTUREFORMAT_INVALID) {
        info.depth_stencil_state.enable_depth_test = true;
        info.depth_stencil_state.enable_depth_write =
            key.depth == GpuDepthTest::TestWrite || key.depth == GpuDepthTest::Overwrite;
        info.depth_stencil_state.compare_op = key.depth == GpuDepthTest::Overwrite
                                                  ? SDL_GPU_COMPAREOP_ALWAYS
                                                  : SDL_GPU_COMPAREOP_GREATER_OR_EQUAL; // reverse Z
    }
    if (stencil != GpuStencilOp::None) {
        // Where the stencil holds the reference: draw, or count one clip in or out there.
        SDL_GPUStencilOpState face{};
        face.fail_op = SDL_GPU_STENCILOP_KEEP;
        face.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
        face.pass_op = stencil == GpuStencilOp::Increment   ? SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP
                       : stencil == GpuStencilOp::Decrement ? SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP
                                                            : SDL_GPU_STENCILOP_KEEP;
        face.compare_op = SDL_GPU_COMPAREOP_EQUAL;
        info.depth_stencil_state.enable_stencil_test = true;
        info.depth_stencil_state.front_stencil_state = face;
        info.depth_stencil_state.back_stencil_state = face;
        info.depth_stencil_state.compare_mask = 0xFF;
        info.depth_stencil_state.write_mask = stencil_write ? 0xFF : 0x00;
    }

    SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(_device, &info);
    if (!pipeline) {
        KIN_LOG_WARN_F("render", "pipeline not made", (LogFields{{.name = "reason", .value = SDL_GetError()}}));
    }
    return pipeline;
}

SDL_GPUGraphicsPipeline* GpuPipelineCache::remember(const GpuPipelineKey& key, SDL_GPUGraphicsPipeline* pipeline,
                                                   u64 elapsed) {
    if (!pipeline) {
        _failed.emplace(key, 1000u);
        return nullptr;
    }
    // Made on first use: worth seeing when it lands mid-game (tens of ms on a
    // cold driver cache).
    KIN_LOG_DEBUG_F(
        "render", "pipeline created",
        (LogFields{{.name = "ms", .value = std::to_string(static_cast<f64>(elapsed) / 1e6)},
                   {.name = "pipelines", .value = std::to_string(_entries.size() + 1)}}));
    _index.emplace(key, _entries.size());
    _entries.push_back(Entry{key, pipeline});
    return pipeline;
}

} // namespace kin::gpu
