#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_lighting3d.hpp"
#include "gpu_memory.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_visibility3d.hpp"

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
#include "gpu_vulkan_timing.hpp"
#include "native_ray_shader.hpp"
#endif
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <kin/platform/log.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>

namespace kin::gpu {

namespace {

// The float an IEEE half holds.
f32 from_half(u16 h) {
    const u32 sign = static_cast<u32>(h >> 15) << 31;
    const u32 exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    u32 bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else { // subnormal: normalised
            u32 e = 113, m = mantissa;
            while (!(m & 1024u)) {
                m <<= 1;
                --e;
            }
            bits = sign | (e << 23) | ((m & 1023u) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
    f32 x;
    std::memcpy(&x, &bits, sizeof(x));
    return x;
}

// An IEEE half of `x` (round to nearest, clamped to what a half holds).
u16 to_half(f32 x) {
    u32 bits;
    std::memcpy(&bits, &x, sizeof(bits));
    const u32 sign = (bits >> 16) & 0x8000u;
    if (!(x == x)) {
        return static_cast<u16>(sign | 0x7e00u);
    }
    x = std::clamp(std::abs(x), 0.0f, 65504.0f);
    std::memcpy(&bits, &x, sizeof(bits));
    const i32 exponent = static_cast<i32>((bits >> 23) & 0xffu) - 127 + 15;
    if (exponent <= 0) {
        if (exponent < -10) {
            return static_cast<u16>(sign);
        }
        const u32 mantissa = (bits & 0x7fffffu) | 0x800000u;
        const u32 shift = static_cast<u32>(14 - exponent);
        return static_cast<u16>(sign | ((mantissa + (1u << (shift - 1))) >> shift));
    }
    const u32 rounded = (bits & 0x7fffffu) + 0x1000u;
    return static_cast<u16>(sign | (static_cast<u32>(exponent) << 10) + (rounded >> 13));
}

constexpr u32 environment_samples = 256;
constexpr u32 irradiance_samples = 512;

} // namespace

std::shared_ptr<GpuEnvironment3D> GpuRenderer3D::allocate_environment(u32 w, u32 h) {
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    auto environment = std::make_shared<GpuEnvironment3D>();
    const auto make = [&](u32 w, u32 h, u32 levels, SDL_GPUTextureUsageFlags usage) {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.usage = usage;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = 1;
        info.num_levels = levels;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        SDL_GPUTexture* texture = tracked_create_texture(_device->handle(), &info);
        if (!texture) {
            throw std::runtime_error(std::string{"SDL_CreateGPUTexture failed: "} + SDL_GetError());
        }
        _device->poison_texture(texture, format, w, h, 1, levels,
                                usage); // KIN_POISON_TEXTURES: a debug aid, nothing when unset
        return GpuTexture{_device->shared(), texture, w, h, format};
    };
    // The levels the GPU can fill: by the shorter side, not the longer. A 2:1 picture's 1 x 1 level was
    // never written (SDL's blit chain stops at an empty extent), and the filter's widest lobes read it:
    // whatever its memory held went into the specular levels (stale values, now and then a NaN: a green sky).
    const u32 source_levels = GpuDevice::complete_mip_levels(w, h);
    constexpr SDL_GPUTextureUsageFlags source_usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    environment->source = make(w, h, source_levels, source_usage);
    // The mirror level as wide as the picture, up to 1024; a level more
    // rough each, to the roughest at a sixteenth of that.
    const u32 sw = std::clamp(w, 64u, 1024u);
    u32 levels = 1;
    while (levels < 7 && (sw >> levels) >= 16) {
        ++levels;
    }
    environment->levels = levels;
    environment->specular =
        make(sw, sw / 2, levels, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    environment->irradiance =
        make(64, 32, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    return environment;
}

std::shared_ptr<IBakedLightingBackend3D> GpuRenderer3D::create_baked_lighting(const BakedLightingData3D& baked) {
    if (!_baked_available) {
        return {};
    }
    try {
        auto out = std::make_shared<GpuBakedLighting3D>();
        // The pages: each in the corner of a layer as large as the largest; the placements' scale and offset onto it.
        u32 w = 1, h = 1;
        for (const LightmapPage3D& page : baked.pages) {
            w = std::max(w, static_cast<u32>(page.size.x));
            h = std::max(h, static_cast<u32>(page.size.y));
        }
        const u32 layers = std::max<u32>(1, static_cast<u32>(baked.pages.size()));
        std::vector<u16> halves(static_cast<std::size_t>(w) * h * 4 * layers, 0);
        for (u32 p = 0; p < baked.pages.size(); ++p) {
            const LightmapPage3D& page = baked.pages[p];
            if (page.rgb.size() != 3 * static_cast<std::size_t>(page.size.x) * page.size.y)
                return {};
            for (u32 y = 0; y < static_cast<u32>(page.size.y); ++y) {
                for (u32 x = 0; x < static_cast<u32>(page.size.x); ++x) {
                    const f32* c = page.rgb.data() + 3 * (static_cast<std::size_t>(y) * page.size.x + x);
                    u16* t = halves.data() + 4 * ((static_cast<std::size_t>(p) * h + y) * w + x);
                    t[0] = to_half(c[0]);
                    t[1] = to_half(c[1]);
                    t[2] = to_half(c[2]);
                    t[3] = to_half(1.0f);
                }
            }
        }
        out->pages = _device->create_half_texture(w, h, layers, false, halves);
        std::vector<f32> placements(std::max<std::size_t>(1, baked.placements.size()) * 8, 0.0f);
        for (std::size_t i = 0; i < placements.size() / 8; ++i) {
            f32* r = placements.data() + 8 * i;
            r[4] = -1.0f;
            if (i >= baked.placements.size() || !baked.placements[i].placed())
                continue;
            const LightmapPlacement3D& p = baked.placements[i];
            if (p.page >= baked.pages.size())
                return {};
            const f32 sx = static_cast<f32>(baked.pages[p.page].size.x) / static_cast<f32>(w);
            const f32 sy = static_cast<f32>(baked.pages[p.page].size.y) / static_cast<f32>(h);
            r[0] = p.scale_offset.x * sx;
            r[1] = p.scale_offset.y * sy;
            r[2] = p.scale_offset.z * sx;
            r[3] = p.scale_offset.w * sy;
            r[4] = static_cast<f32>(p.page);
        }
        out->placements = _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, placements.data(),
                                                 static_cast<u32>(placements.size() * sizeof(f32)));
        // The probes: six grids along z: red's, green's then blue's a, b.x, b.y, b.z, then their visibility's x, y and
        // z ways (the + way's mean and mean square, the - way's).
        const BakedProbes3D& probes = baked.probes;
        if (!probes.empty()) {
            const u32 nx = probes.count[0], ny = probes.count[1], nz = probes.count[2];
            const std::size_t n = static_cast<std::size_t>(nx) * ny * nz;
            if (probes.sh.size() != n * 12 || (!probes.visibility.empty() && probes.visibility.size() != n * 12))
                return {};
            std::vector<u16> volume(n * 6 * 4);
            for (u32 c = 0; c < 6; ++c) {
                for (std::size_t probe = 0; probe < n; ++probe) {
                    const std::size_t texel = c * n + probe;
                    for (u32 k = 0; k < 4; ++k) {
                        const f32 value = c < 3                       ? probes.sh[12 * probe + 4 * c + k]
                                          : probes.visibility.empty() ? (k & 1 ? 1e4f : 100.0f)
                                                                      : probes.visibility[12 * probe + 4 * (c - 3) + k];
                        volume[4 * texel + k] = to_half(value);
                    }
                }
            }
            out->probes = _device->create_half_texture(nx, ny, 6 * nz, true, volume);
            out->probe_area = probes.area;
            out->probe_depth = nz;
        } else {
            const std::array<u16, 24> black{};
            out->probes = _device->create_half_texture(1, 1, 6, true, black);
        }
        return out;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: baked lighting not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

std::shared_ptr<IEnvironmentBackend3D> GpuRenderer3D::create_environment(Vec2i size, std::span<const f32> rgb) {
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    if (!_filter_pipeline || !_environment_sampler) {
        return {};
    }
    try {
        const u32 w = static_cast<u32>(size.x), h = static_cast<u32>(size.y);
        std::shared_ptr<GpuEnvironment3D> environment = allocate_environment(w, h);
        std::vector<u16> texels(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
            for (int c = 0; c < 3; ++c) {
                texels[i * 4 + static_cast<std::size_t>(c)] = to_half(rgb[i * 3 + static_cast<std::size_t>(c)]);
            }
            texels[i * 4 + 3] = to_half(1.0f);
        }
        _device->update_texture(environment->source.handle(), 0, 0, w, h, reinterpret_cast<const u8*>(texels.data()), 8,
                                true);
        // KIN_POISON_TEXTURES: the levels to be generated, filled with the poison after level 0's (cycling) upload.
        _device->poison_texture(environment->source.handle(), format, w, h, 1, GpuDevice::complete_mip_levels(w, h),
                                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, SDL_GPU_SAMPLECOUNT_1,
                                /*first_level=*/1);
        _device->generate_mipmaps(environment->source.handle());
        return environment;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: environment not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

std::array<SDL_GPUTextureSamplerBinding, 2> GpuRenderer3D::environment_maps(const FrameCtx& ctx) const {
    const SDL_GPUTextureSamplerBinding white{_owner->_white.handle(), _owner->_sampler_linear};
    if (!ctx.environment)
        return {white, white};
    return {{{ctx.environment->specular.handle(), _environment_sampler},
             {ctx.environment->irradiance.handle(), _environment_sampler}}};
}

// Both stock light passes and native ray hits read the same array, with the environment in layer zero.
SDL_GPUTextureSamplerBinding GpuRenderer3D::reflection_map(const FrameCtx& ctx) {
    return ctx.reflections ? SDL_GPUTextureSamplerBinding{ctx.reflections->handle(), _environment_sampler}
                           : texture_binding(_white_maps, Wrap3D::Repeat, Wrap3D::Repeat, TextureSampler3D{});
}

void GpuRenderer3D::filter_environment(SDL_GPUCommandBuffer* commands, GpuEnvironment3D& environment) {
    // One compute pass a level: the picture's own, then each rougher, then the diffuse.
    const auto filter = [&](const GpuTexture& target, u32 level, u32 mode, f32 roughness, u32 samples) {
        const SDL_GPUStorageTextureReadWriteBinding output{.texture = target.handle(), .mip_level = level};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
        if (!pass) {
            return;
        }
        SDL_BindGPUComputePipeline(pass, _filter_pipeline);
        const SDL_GPUTextureSamplerBinding source{environment.source.handle(), _environment_sampler};
        SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
        const u32 w = std::max(1u, target.width() >> level), h = std::max(1u, target.height() >> level);
        const f32 params[8] = {static_cast<f32>(w),
                               static_cast<f32>(h),
                               roughness,
                               static_cast<f32>(mode),
                               static_cast<f32>(environment.source.width()),
                               static_cast<f32>(environment.source.height()),
                               static_cast<f32>(samples),
                               0.0f};
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    };
    for (u32 level = 0; level < environment.levels; ++level) {
        const f32 roughness =
            environment.levels > 1 ? static_cast<f32>(level) / static_cast<f32>(environment.levels - 1) : 0.0f;
        filter(environment.specular, level, level == 0 ? 0u : 1u, roughness, environment_samples);
    }
    filter(environment.irradiance, 0, 2, 1.0f, irradiance_samples);
    environment.filtered = true;
    ++environment.generation;
}

namespace {
// A float texture of `layers` (an array when more than one) and `levels`, for the reflections.
GpuTexture reflection_texture(GpuDevice& device, u32 w, u32 h, u32 layers, u32 levels, SDL_GPUTextureUsageFlags usage) {
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    SDL_GPUTextureCreateInfo info{};
    info.type = layers > 1 ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = usage;
    info.width = w;
    info.height = h;
    info.layer_count_or_depth = layers;
    info.num_levels = levels;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* texture = tracked_create_texture(device.handle(), &info);
    if (!texture)
        throw std::runtime_error(std::string{"SDL_CreateGPUTexture failed: "} + SDL_GetError());
    device.poison_texture(texture, format, w, h, layers, levels, usage);
    return GpuTexture{device.shared(), texture, w, h, format};
}
} // namespace

std::shared_ptr<IReflectionCaptureBackend3D> GpuRenderer3D::create_reflection_capture(u32 side) {
    if (!_panorama_pipeline || !_filter_pipeline || !_environment_sampler || !_lights_available)
        return {};
    try {
        auto capture = std::make_shared<GpuReflectionCapture3D>();
        capture->side = side;
        ViewOptions3D options;
        options.samples = 1;
        options.hdr = true;
        options.background = colors::black;
        capture->view = create_view({static_cast<i32>(side), static_cast<i32>(side)}, options);
        if (!capture->view)
            return {};
        capture->faces = reflection_texture(*_device, side, side, 6, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        const u32 w = 4 * side, h = 2 * side;
        capture->source = reflection_texture(*_device, w, h, 1, GpuDevice::complete_mip_levels(w, h),
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        return capture;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: reflection capture not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

bool GpuRenderer3D::capture_reflection(IReflectionCaptureBackend3D& base, Scene3D& scene, Vec3f position,
                                       const ReflectionCaptureOptions3D& options, IViewBackend3D* lighting,
                                       RenderDebugStats3D& stats) {
    auto* capture = dynamic_cast<GpuReflectionCapture3D*>(&base);
    if (!capture)
        return false;
    // A capture loaded from a picture (create_reflection_capture_from) gets its view and faces the first time it is
    // captured: a face a quarter of its panorama's width.
    if (!capture->view) {
        try {
            const u32 side = std::max(16u, capture->source.width() / 4);
            ViewOptions3D view_options;
            view_options.samples = 1;
            view_options.hdr = true;
            view_options.background = colors::black;
            capture->view = create_view({static_cast<i32>(side), static_cast<i32>(side)}, view_options);
            capture->faces = reflection_texture(*_device, side, side, 6, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
            capture->side = side;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: reflection capture's views not made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            return false;
        }
    }
    auto* view = dynamic_cast<GpuView3D*>(capture->view.get());
    if (!view)
        return false;
    // Six square views, 90 degrees each, without the overlay or temporal anti-aliasing (each face would be one
    // jittered frame). Global illumination only borrowed from `lighting`'s view (its probes, as they stand): a view's
    // own is made over frames, and a capture's would start dark.
    const Camera3D camera = scene.camera;
    const bool overlay = scene.show_overlay;
    const bool taa = scene.taa.enabled;
    const CameraEffects3D effects = scene.camera_effects; // the eye's, not a probe's
    const bool gi = scene.global_illumination.enabled;
    const auto* lit_by = dynamic_cast<const GpuView3D*>(lighting);
    const bool borrow = gi && lit_by && lit_by != view && lit_by->_gi.lit && lit_by->_gi.irradiance;
    struct Restore { // the caller's scene, on every way out
        Scene3D& scene;
        const Camera3D& camera;
        const CameraEffects3D& effects;
        bool overlay, taa, gi;
        ~Restore() { now(); }
        void now() {
            scene.camera = camera;
            scene.show_overlay = overlay;
            scene.taa.enabled = taa;
            scene.camera_effects = effects;
            scene.global_illumination.enabled = gi;
        }
    };
    Restore restore{scene, camera, effects, overlay, taa, gi};
    std::optional<GiBorrow> lent{std::in_place, *this, borrow ? lit_by : nullptr, _gi_off};
    scene.show_overlay = false;
    scene.taa.enabled = false;
    scene.camera_effects = {};
    scene.global_illumination.enabled = borrow;
    struct Face {
        Vec3f forward, up;
    };
    static constexpr std::array<Face, 6> faces{{{{1, 0, 0}, {0, 1, 0}},
                                                {{-1, 0, 0}, {0, 1, 0}},
                                                {{0, 1, 0}, {0, 0, 1}},
                                                {{0, -1, 0}, {0, 0, -1}},
                                                {{0, 0, 1}, {0, 1, 0}},
                                                {{0, 0, -1}, {0, 1, 0}}}};
    struct Params {
        f32 size[4];
        f32 right[6][4], up[6][4], forward[6][4];
    } params{};
    const u32 side = capture->side;
    params.size[0] = static_cast<f32>(capture->source.width());
    params.size[1] = static_cast<f32>(capture->source.height());
    bool ok = true, flushed = false;
    struct Resume2D { // on every way out after a flush: the 2D draws made after the capture go on in this frame
        GpuRenderer3D& renderer;
        const bool& flushed;
        ~Resume2D() {
            if (flushed)
                renderer.resume_2d();
        }
    } resume{*this, flushed};
    for (u32 f = 0; f < 6 && ok; ++f) {
        Camera3D eye = Camera3D::look_at(position, position + faces[f].forward, 90.0f, faces[f].up);
        eye.z_near = options.z_near;
        eye.z_far = options.z_far > 0.0f ? options.z_far : camera.z_far;
        eye.hidden_id = options.hidden_id;
        put(params.right[f], eye.right(), 0.0f);
        put(params.up[f], eye.up(), 0.0f);
        put(params.forward[f], eye.forward(), 0.0f);
        if (!((options.faces >> f) & 1u))
            continue; // (kept as last captured)
        scene.camera = eye;
        ok = render(*view, scene, stats) && view->_scene;
        if (!ok)
            break;
        _owner->ensure_frame();
        _owner->flush_to_frame();
        flushed = true;
        SDL_GPUCommandBuffer* commands = _owner->_frame->command_buffer();
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            const SDL_GPUTextureLocation from{.texture = view->_scene.handle()};
            const SDL_GPUTextureLocation to{.texture = capture->faces.handle(), .layer = f};
            SDL_CopyGPUTextureToTexture(copy, &from, &to, side, side, 1, false);
            SDL_EndGPUCopyPass(copy);
        } else {
            ok = false;
        }
    }
    lent.reset();
    restore.now();
    if (borrow)
        ++stats.reflection_gi_captures;
    if (!ok)
        return false;
    if (!options.publish) {
        ++stats.reflection_captures;
        return true; // (the faces kept for a later capture to publish)
    }
    // The faces into the panorama, then its mips (the filter reads them as an environment's). (With no face asked for
    // this time there may be no frame yet.)
    _owner->ensure_frame();
    _owner->flush_to_frame();
    flushed = true;
    SDL_GPUCommandBuffer* commands = _owner->_frame->command_buffer();
    const SDL_GPUStorageTextureReadWriteBinding output{.texture = capture->source.handle()};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, _panorama_pipeline);
    const SDL_GPUTextureSamplerBinding source{capture->faces.handle(), _owner->_sampler_linear};
    SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
    SDL_PushGPUComputeUniformData(commands, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (capture->source.width() + 7) / 8, (capture->source.height() + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    SDL_GenerateMipmapsForGPUTexture(commands, capture->source.handle());
    ++capture->captured;
    if ((options.faces & 0x3fu) == 0x3fu)
        capture->last_whole_capture = capture->captured;
    ++stats.reflection_captures;
    return true;
}

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
bool GpuRenderer3D::prepare_glossy(FrameCtx& ctx) {
    auto& view = *ctx.view;
    const auto& scene = ctx.scene;
    if (!ctx.ssr_wanted || !scene.ssr.native_ray_query || !scene.ssr.native_glossy || !ctx.taa ||
        !ctx.previous_storage || view.extent() != view._size || _ao_depth_format != SDL_GPU_TEXTUREFORMAT_D32_FLOAT ||
        !scene.decals().empty() || scene.overlay_if_any() ||
        !SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()), "kin.vulkan.rt.enabled", false))
        return false;
    // TAA replaces MSAA. The guide reuses the ordinary rigid and skinned velocity vertices, but
    // cannot replace a surface's own vertex offsets or alpha program, even on an SSR fallback.
    taa_hash(ctx.glossy_key, ctx.hybrid_reflections);
    taa_hash(ctx.glossy_key, ctx.sky_pass);
    taa_hash(ctx.glossy_key, scene.ssr.intensity);
    taa_hash(ctx.glossy_key, scene.ssr.max_distance);
    taa_hash(ctx.glossy_key, scene.ssr.max_roughness);
    taa_hash(ctx.glossy_key, scene.ssr.native_second_bounce);
    taa_hash(ctx.glossy_key, scene.specular_multiscatter);
    const auto& gi = scene.global_illumination;
    const bool area = gi.enabled && !_gi_borrowed && gi.emitters == GiEmitters3D::Exact;
    taa_hash(ctx.glossy_key, area);
    if (area) {
        taa_hash(ctx.glossy_key, gi.area_lights.max_emitters);
        taa_hash(ctx.glossy_key, gi.area_lights.min_size);
    }
    for (const auto& link : scene.portals)
        taa_hash(ctx.glossy_key, link);
    for (const auto& draw : scene.draws()) {
        if (!draw.count)
            continue;
        if (draw.mesh.morph_target_count() || draw.material.shader)
            return false;
        if (draw.material.surface) {
            const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(draw.material.surface.backend().get());
            if (!surface || surface->offsets() || (surface->masks() && draw.material.blend == Blend3D::Mask))
                return false;
            // The camera updates planar pictures every frame. They have no baked finish.
            const auto* proxy = gi_proxy(draw.material);
            if (!proxy)
                continue;
            taa_hash(ctx.glossy_key, gi_proxy_key(draw.material));
            taa_hash(ctx.glossy_key, bool(proxy->finish));
        }
        // A scrolling normal on transparent water cannot change a distant ray hit.
        // Keep emitter switches even when the mesh is only an area light.
        const auto& m = draw.material;
        if (ctx.hybrid_reflections && !m.emits_light() && !reflection_mesh(draw))
            continue;
        // The receiver's guide cannot detect a change of finish on a distant hit.
        taa_hash(ctx.glossy_key, m.metallic);
        taa_hash(ctx.glossy_key, m.roughness);
        if (m.metallic_roughness || m.normal || m.occlusion) {
            taa_hash(ctx.glossy_key, m.normal_scale);
            taa_hash(ctx.glossy_key, m.uv_scale);
            // A pool can scroll just its normals every frame. Let the per-pixel guide
            // reject changing reflections without clearing the entire view's history.
            if (!ctx.hybrid_reflections || m.metallic_roughness || m.occlusion)
                taa_hash(ctx.glossy_key, m.uv_offset);
            taa_hash(ctx.glossy_key, m.wrap_u);
            taa_hash(ctx.glossy_key, m.wrap_v);
            taa_hash(ctx.glossy_key, sampler_identity(m.texture_samplers[1]));
            taa_hash(ctx.glossy_key, sampler_identity(m.texture_samplers[2]));
            taa_texture_hash(ctx.glossy_key, m.metallic_roughness.backend().get());
            taa_texture_hash(ctx.glossy_key, m.normal.backend().get());
            if (m.occlusion) {
                taa_hash(ctx.glossy_key, m.occlusion_strength);
                taa_hash(ctx.glossy_key, sampler_identity(m.texture_samplers[3]));
                taa_texture_hash(ctx.glossy_key, m.occlusion.backend().get());
            }
        }
        // Switching an emitter changes distant hits even when the receiver
        // is stationary. Continuous fades keep accumulating samples.
        taa_hash(ctx.glossy_key, draw.material.emits_light());
        if (draw.material.emits_light()) {
            if (area)
                taa_hash(ctx.glossy_key, m.double_sided);
            taa_hash(ctx.glossy_key, draw.count);
            taa_hash(ctx.glossy_key, draw.mesh.backend().get());
            taa_hash(ctx.glossy_key, draw.material.emissive_texture.backend().get());
        }
    }
    try {
        ensure_glossy_pipeline();
        if (!_glossy_pipeline || !_glossy_shader)
            return false;
        const u32 w = view._size.x, h = view._size.y;
        // A 16-byte history texel fits the minimum Vulkan storage range up to 4K.
        if (u64(w) * h * 16 > (128ull << 20))
            return false;
        if (!view._glossy_material || view._glossy_material.width() != w || view._glossy_material.height() != h) {
            view._glossy_serial = 0;
            view._glossy_current.reset();
            view._glossy_previous.reset();
            view._glossy_material =
                _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                       SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        }
        constexpr auto usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                               SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        ensure_buffer(view._glossy_current, w * h * 16, 64, usage);
        ensure_buffer(view._glossy_previous, w * h * 16, 64, usage);
        // The trace and resolve must agree on the first frame after a cut or light switch.
        ctx.glossy_history = !ctx.taa_reset && view._glossy_serial &&
                             view._glossy_serial + 1 == view._gpu_render_serial && view._glossy_key == ctx.glossy_key &&
                             length_squared(view._glossy_eye - scene.camera.position) < 1.f &&
                             dot(view._glossy_forward, scene.camera.forward()) > .97f;
        return true;
    } catch (const std::exception&) {
        return false; // keep the ordinary native mirror path
    }
}

bool GpuRenderer3D::resolve_glossy(FrameCtx& ctx) {
    auto& view = *ctx.view;
    const auto& camera = ctx.scene.camera;
    const auto& settings = ctx.scene.ssr;
    const bool history = ctx.glossy_history;
    const auto size = view._size;
    const Vec2f delta{view._glossy_jitter.x - ctx.jitter.x, view._glossy_jitter.y - ctx.jitter.y};
    const Vec4f params[] = {
        {f32(size.x), f32(size.y), history ? 1.f : 0.f, std::clamp(settings.max_roughness, 0.f, 1.f)},
        {delta.x, delta.y, 0, 0}};
    const PassMarker marker{ctx.commands, _gpu_markers, "kin3d.glossy_resolve"};
    const SDL_GPUStorageBufferReadWriteBinding output{.buffer = view._glossy_current->handle()};
    auto* pass = SDL_BeginGPUComputePass(ctx.commands, nullptr, 0, &output, 1);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, _glossy_pipeline);
    const SDL_GPUTextureSamplerBinding maps[] = {{view._glossy_material.handle(), _point_sampler},
                                                 {view._ao_normals.handle(), _point_sampler}};
    SDL_BindGPUComputeSamplers(pass, 0, maps, 2);
    SDL_GPUBuffer* inputs[] = {view._ssr_buffer->handle(), view._glossy_previous->handle()};
    SDL_BindGPUComputeStorageBuffers(pass, 0, inputs, 2);
    SDL_PushGPUComputeUniformData(ctx.commands, 0, params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (size.x + 7) / 8, (size.y + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    std::swap(view._glossy_current, view._glossy_previous);
    view._glossy_serial = view._gpu_render_serial;
    view._glossy_key = ctx.glossy_key;
    view._glossy_jitter = ctx.jitter;
    view._glossy_eye = camera.position;
    view._glossy_forward = camera.forward();
    ctx.stats.ray_glossy_active = true;
    ctx.stats.ray_glossy_history = history;
    return true;
}

// The most copies a reflection scene holds (its bytes are ScreenSpaceReflections3D::max_native_bytes'). Its buffers are
// made for as many as it may hold, so most scenes get the smallest size, and larger ones double it.
static constexpr u32 reflection_instance_limit = 16384, reflection_instance_least = 2048;

const GpuMesh3D* GpuRenderer3D::reflection_mesh(const Scene3D::Draw& draw) {
    const auto& m = draw.material;
    if (!draw.count || draw.skinned != draw.mesh.skinned() || draw.mesh.morph_target_count() ||
        draw.clip == DrawClip3D::whole_if_cut || m.wireframe || m.shader || !m.casts_shadow || !m.receives_shadow ||
        m.unlit || (m.blend != Blend3D::Opaque && m.blend != Blend3D::Mask))
        return nullptr;
    const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
    if (!mesh || mesh->dynamic || mesh->gi_triangles.empty() || !mesh->native_uniform_colour)
        return nullptr;
    if (draw.skinned && mesh->native_skin.size() != mesh->gi_triangles.size())
        return nullptr;
    if (m.surface) {
        const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(m.surface.backend().get());
        if (!surface || surface->offsets() || m.blend != Blend3D::Opaque || mesh->native_vertices.empty())
            return nullptr;
    }
    return mesh;
}

// Pose level zero once per distinct palette, including copies outside the frustum. The private mesh only
// supplies the ray builder. Its content revision replaces the BLAS, whose older snapshots stay in flight.
Mesh3D GpuRenderer3D::reflection_pose(const GpuMesh3D& source, std::span<const Mat4f> joints) {
    const auto frame = _owner->_frame_serial;
    ReflectionPose* slot = nullptr;
    for (auto& pose : _reflection_poses) {
        if (pose.source != source.serial)
            continue;
        if (std::ranges::equal(pose.joints, joints)) {
            slot = &pose;
            break;
        }
        if (pose.frame != frame)
            slot = &pose;
    }
    if (!slot) {
        slot = &_reflection_poses.emplace_back();
        slot->source = source.serial;
        slot->mesh = std::make_shared<GpuMesh3D>(source.device);
        slot->mesh->serial = _next_mesh_serial++;
        slot->mesh->native_uniform_colour = true;
    }
    slot->frame = frame;
    auto& mesh = *slot->mesh;
    if (!std::ranges::equal(slot->joints, joints)) {
        mesh.gi_triangles.resize(source.gi_triangles.size());
        mesh.native_vertices.resize(source.native_vertices.size());
        for (std::size_t i = 0; i < mesh.gi_triangles.size(); ++i) {
            const auto& skin = source.native_skin[i];
            Vec3f position{}, normal{};
            for (u32 k = 0; k < 4; ++k) {
                if (!skin.weights[k])
                    continue;
                if (skin.joints[k] >= joints.size())
                    throw std::runtime_error("invalid reflection skin joint");
                const auto& joint = joints[skin.joints[k]];
                const float weight = skin.weights[k] / 255.f;
                position += joint.apply(source.gi_triangles[i]) * weight;
                if (!mesh.native_vertices.empty())
                    normal += joint.apply_vector(source.native_vertices[i].normal) * weight;
            }
            mesh.gi_triangles[i] = position;
            if (!mesh.native_vertices.empty())
                mesh.native_vertices[i] = {source.native_vertices[i].uv, normalize(normal)};
        }
        slot->joints.assign(joints.begin(), joints.end());
        ++mesh.content;
    }
    const auto count = u32(mesh.gi_triangles.size());
    return Mesh3D{slot->mesh, count, count, {}};
}

void GpuRenderer3D::reflection_geometry(const Scene3D& scene, NativeRayDraws& rigid, u32& proxies) {
    rigid.clear();
    std::size_t total = 0;
    u64 pose_bytes = 0;
    std::unordered_set<const void*> poses;
    for (const auto& draw : scene.draws()) {
        const auto& m = draw.material;
        const auto* mesh = reflection_mesh(draw);
        if (!mesh)
            continue;
        const auto rows = draw.batch ? draw.batch.instances() : scene.instances();
        if (draw.first > rows.size() || draw.count > rows.size() - draw.first)
            throw std::runtime_error("invalid hybrid reflection instance range");
        const Material3D* used = &m;
        if (m.surface) {
            const auto* proxy = gi_proxy(m);
            if (!proxy)
                continue;
            auto& look = rigid.materials.emplace_back();
            used = &look;
            look.double_sided = m.double_sided;
            look.texture = proxy->base;
            // The additional map holds evaluated values. Keep the scalars for a missing bake or a full map table.
            look.roughness = m.roughness;
            look.metallic = m.metallic;
            look.metallic_roughness = proxy->finish;
            look.occlusion = proxy->layers;
            if (proxy->emission) {
                look.emissive_texture = proxy->emission;
                look.set_emission({1, 1, 1});
            }
            proxies += draw.count;
        } else {
            if (m.graph_maps || (m.blend == Blend3D::Mask && !m.texture) ||
                ((m.texture || m.emissive_texture || m.metallic_roughness || m.normal) &&
                 mesh->native_vertices.empty()))
                continue;
        }
        if (draw.count > reflection_instance_limit - total)
            throw std::runtime_error("native instance budget exhausted");
        total += draw.count;
        const bool tinted = !m.surface || m.surface.traits().vertex_color;
        if (draw.skinned) {
            const auto offsets = scene.skin_offsets();
            const auto joints = scene.joint_matrices();
            const auto count = draw.mesh.skin_joint_count();
            if (draw.skin_first > offsets.size() || draw.count > offsets.size() - draw.skin_first)
                throw std::runtime_error("invalid reflection palette range");
            for (u32 i = 0; i < draw.count; ++i) {
                const auto first = offsets[draw.skin_first + i];
                if (!count || first > joints.size() || count > joints.size() - first)
                    throw std::runtime_error("invalid reflection palette");
                auto posed = reflection_pose(*mesh, joints.subspan(first, count));
                // Bound CPU staging before the native arena gets a chance to reject a large crowd.
                if (poses.insert(posed.backend().get()).second) {
                    pose_bytes += mesh->gi_triangles.size() * sizeof(Vec3f);
                    if (pose_bytes > scene.ssr.max_native_bytes)
                        throw std::runtime_error("native pose input budget exhausted");
                }
                rigid.draws.push_back(
                    {&rigid.meshes.emplace_back(std::move(posed)), used, rows.subspan(draw.first + i, 1), tinted});
            }
            continue;
        }
        rigid.draws.push_back({&draw.mesh, used, rows.subspan(draw.first, draw.count), tinted});
    }
    if (rigid.draws.empty())
        throw std::runtime_error("no geometry available for hybrid reflections");
}

void GpuRenderer3D::select_reflection_scene(GpuView3D& view, const Scene3D& source, const NativeRayDraws& geometry) {
    // Views own the arenas. Keep a weak index so closing the last view still releases its native memory.
    std::erase_if(_reflection_scenes, [](const auto& entry) { return entry.rays.expired(); });
    const auto budget = source.ssr.max_native_bytes;
    u64 copies = 0; // (batches' too; more than the limit are refused as the scene is prepared)
    for (const auto& draw : geometry.draws)
        copies += draw.rows.size();
    const u32 needed = static_cast<u32>(std::min<u64>(copies, reflection_instance_limit));
    const auto frame = _owner->_frame_serial;
    ReflectionScene* previous = nullptr;
    for (auto& entry : _reflection_scenes) {
        if (entry.budget != budget || entry.capacity < needed)
            continue;
        auto rays = entry.rays.lock();
        if (!rays || !rays->has_reflection_slot())
            continue;
        if (entry.source == source.draw_identity() && rays->matches_reflection_meshes(geometry)) {
            entry.frame = frame;
            view._reflection_scene = std::move(rays);
            return;
        }
        if (entry.frame != frame && view._reflection_scene == rays)
            previous = &entry;
    }
    // The first user this frame can update its old mesh cache when the scene changes.
    if (previous) {
        previous->source = source.draw_identity();
        previous->frame = frame;
        return;
    }
    const u32 capacity = std::max(reflection_instance_least, std::bit_ceil(needed));
    view._reflection_scene = std::make_shared<NativeRayScene>(
        *_device, native_ray_shader("shadow.comp.spv"),
        NativeRaySceneLimits{.meshes = capacity, .instances = capacity, .bytes = budget});
    _reflection_scenes.push_back({view._reflection_scene, source.draw_identity(), budget, frame, capacity});
}

// What rays from the view need whatever they are for: its camera, and the lights at a hit. Throws where it cannot
// trace.
void GpuRenderer3D::view_ray_params(FrameCtx& ctx, NativeRayReflections& params,
                                    std::array<SDL_GPUTextureSamplerBinding, 5>& lighting) {
    auto& view = *ctx.view;
    const auto& scene = ctx.scene;
    const auto& settings = scene.ssr;
    if (!SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()), "kin.vulkan.rt.enabled", false))
        throw std::runtime_error("native ray queries were not enabled on this device");
    if (_ao_depth_format != SDL_GPU_TEXTUREFORMAT_D32_FLOAT)
        throw std::runtime_error("ray reflections require a D32F prepass");
    if (!scene.decals().empty())
        throw std::runtime_error("ray reflections do not support decals");
    if (!(settings.max_distance > .001f && settings.max_distance <= 65504.f) || !std::isfinite(settings.intensity) ||
        !std::isfinite(settings.max_roughness))
        throw std::runtime_error("invalid ray reflection distance, intensity or roughness");
    const auto& lights = scene.lights;
    const auto& sun = lights.sun;
    const auto toward = length_squared(sun.direction) > 0 ? normalize(sun.direction) : Vec3f{0, 1, 0};
    const auto up = lights.ambient;
    const auto down = lights.ground_ambient.enabled ? lights.ground_ambient.color : up;
    const auto unproject = unproject_coefficients(ctx.main_projection);
    // A projected lamp's link indexes the validated lighting plan. Unlit scenes still need ray portals.
    std::span<const PortalLink3D> links = scene.portals;
    if (ctx.portal_sun.count)
        links = std::span{ctx.portal_sun.links}.first(ctx.portal_sun.count);
    params.portal_count = pack_ray_portals(links, params.portals);
    params.to_world = scene.camera.view().inverse();
    params.unproject_xy = {unproject.xy[0], unproject.xy[1], unproject.xy[2], unproject.xy[3]};
    params.unproject_zw = {unproject.zw[0], unproject.zw[1], unproject.zw[2], unproject.zw[3]};
    const auto extent = view.extent();
    params.sizes = {1.f / (ctx.main_projection.at(1, 1) * extent.y), 0, f32(extent.x), f32(extent.y)};
    params.sun_direction = {toward.x, toward.y, toward.z, std::clamp(lights.sun_shadow_strength, 0.f, 1.f)};
    const f32 sun_degrees = scene.sky.enabled ? std::clamp(scene.sky.sun_size, 0.f, 20.f) : .53f;
    if (!(ctx.baked && sun.bake == LightBake3D::Baked))
        params.sun_colour = {sun.color.r, sun.color.g, sun.color.b, sun_degrees * (3.14159265f / 360.f)};
    params.ambient = {up.r, up.g, up.b, 0};
    params.ground = {down.r, down.g, down.b, 0};
    const auto& fill = lights.fill;
    if (length_squared(fill.direction) > 0 && !(ctx.baked && fill.bake == LightBake3D::Baked)) {
        const auto dir = normalize(fill.direction);
        const auto& shadow = lights.fill_shadow;
        params.fill_direction = {dir.x, dir.y, dir.z, shadow.enabled ? std::clamp(shadow.strength, 0.f, 1.f) : 0.f};
        params.fill_colour = {fill.color.r, fill.color.g, fill.color.b, 0};
    }
    params.fill_colour.w = scene.specular_multiscatter ? 1.f : 0.f;
    // A hit can be behind the eye or across a link. The camera's light grid and shadow slots don't cover it.
    const auto shadow_reach = [](const auto& lamp) {
        return lamp.shadow_enabled ? local_shadow_far(lamp.shadow_distance, lamp.radius) : 0.f;
    };
    auto add_lamps = [&](const auto& lamps) {
        for (const auto& lamp : lamps) {
            if (params.batch[2] == params.lamps.size())
                break;
            if (lamp.radius <= 0 || lamp.color.r + lamp.color.g + lamp.color.b <= 0 ||
                (ctx.baked && lamp.bake == LightBake3D::Baked))
                continue;
            // The ray shader uses the shadow layer component for the shadow reach instead.
            params.lamps[params.batch[2]++] = grid_light(lamp, shadow_reach(lamp));
        }
    };
    add_lamps(lights.points);
    add_lamps(lights.spots);
    // As in voxel lighting, reserve the ordinary lights first and rank images without camera culling.
    // If a non-finite transform was discarded, its link indices are no longer safe to use.
    if (ctx.portal_sun.count && params.portal_count == ctx.portal_sun.count) {
        // The projections can be disjoint even if the planes face each other.
        // Reject impossible pairs here, then test the exact apertures at each hit.
        const auto in_front = [](const PortalPose3D& plane, const PortalPose3D& rectangle) {
            const auto normal = plane.rotation.rotate({0, 0, 1});
            const auto local = rectangle.rotation.conjugate().rotate(normal);
            return dot(normal, rectangle.position - plane.position) +
                       .5f * (std::abs(local.x) * rectangle.size.x + std::abs(local.y) * rectangle.size.y) >
                   1e-4f;
        };
        for (u32 i = 0; i < links.size(); ++i) {
            u32 mask = 0;
            for (u32 j = 0; j < links.size(); ++j)
                if (i != j && in_front(links[i].exit, links[j].entry) && in_front(links[j].entry, links[i].exit))
                    mask |= 1u << j;
            params.portals[i].opening.z = f32(mask);
        }
        const auto spare = params.lamps.size() - params.batch[2];
        const auto images = portal_lamps(scene, ctx.portal_sun, nullptr, ctx.baked != nullptr, spare);
        const auto append = [&](const PortalLamp& lamp, u32 second) {
            auto image = lamp.packed();
            image.cone[1] = shadow_reach(lamp.image);
            image.cone[3] = f32(second); // the native path has no shadow atlas or point-image flag
            params.lamps[params.batch[2]++] = image;
        };
        for (const auto& lamp : images)
            append(lamp, 0);
        // Give the ordinary lamps and first images priority within the same 32 slots.
        for (const auto& lamp : images) {
            for (u32 i = 0; i < links.size() && params.batch[2] < params.lamps.size(); ++i) {
                const auto& opening = params.portals[i].opening;
                if (!(u32(opening.z) & (1u << lamp.link)))
                    continue;
                const auto& [entry, exit] = links[i];
                const auto point = exit.rotation.conjugate().rotate(lamp.image.position - exit.position);
                const Vec3f nearest{std::max(std::abs(point.x) - opening.x, 0.f),
                                    std::max(std::abs(point.y) - opening.y, 0.f), point.z};
                if (point.z <= 1e-4f || length_squared(nearest) >= lamp.image.radius * lamp.image.radius)
                    continue;
                auto twice = lamp;
                twice.link = i;
                twice.image.position = portal_point(exit, entry, lamp.image.position);
                twice.image.direction = portal_rotation(exit, entry).rotate(lamp.image.direction);
                append(twice, lamp.link + 1);
            }
        }
    }
    const auto& source = _gi_borrowed ? *_gi_borrowed : view;
    const auto gi = gi_atlases(source, ctx.gi_lit);
    const auto env = environment_maps(ctx);
    lighting = {gi[0], gi[1], gi[2], reflection_map(ctx), env[1]};
    if (ctx.reflections && ctx.probe_count) {
        params.local_probes = {f32(ctx.probe_count), f32(_reflection_levels - 1), 0, 0};
        std::copy_n(ctx.probe_records.begin(), ctx.probe_count * 24, params.probe_records.begin());
    }
    if (ctx.environment && !ctx.reflections)
        throw std::runtime_error("reflection environment array unavailable");
    if (ctx.environment) {
        // Generated skies are already oriented in scene space, as in the main light pass.
        const auto turn = Mat4f::rotation_y(ctx.sky_env_used ? 0.f : -lights.environment_rotation);
        params.environment = {lights.environment_intensity, f32(ctx.environment->levels - 1), turn.at(0, 0),
                              turn.at(0, 2)};
    }
    if (ctx.gi_lit) {
        gi_uniforms(source, scene.global_illumination.probes.intensity, true, nullptr, &params.probes[0].x);
        params.emission_scale = source._gi.emission_scale;
    }
    params.tuning = {settings.max_distance, .002f, .001f, 0};
}

bool GpuRenderer3D::trace_ray_reflections(FrameCtx& ctx, bool screen) {
    auto& view = *ctx.view;
    const auto& scene = ctx.scene;
    const auto& settings = scene.ssr;
    auto& stats = ctx.stats;
    auto& reason = stats.ray_reflections_fallback;
    try {
        NativeRayReflections params{};
        std::array<SDL_GPUTextureSamplerBinding, 5> lighting;
        view_ray_params(ctx, params, lighting);
        params.batch[0] = settings.native_second_bounce;
        if (ctx.glossy) {
            params.sizes.y = f32(view._gpu_render_serial % 4096 + 1);
            params.batch[1] = ctx.glossy_history;
            params.tuning.w = std::clamp(settings.max_roughness, 0.f, 1.f);
        }
        // Borrowing probes only affects indirect lighting. The lender may have different draws or a different budget.
        const bool shared = stats.ray_gi_active && view._gi.ray_scene;
        auto& geometry = _reflection_draws;
        const struct Release {
            NativeRayDraws& draws;
            ~Release() { draws.clear(); } // it points into the scene, and holds stand-ins
        } release{geometry};
        u32 proxies = 0;
        if (ctx.hybrid_reflections) {
            if (!shared)
                reflection_geometry(scene, geometry, proxies);
            if (screen) {
                params.pyramid_word = ssr_layout(view._size, view.extent()).pyramid_word;
                params.prior_grid = view._ssr_prior_grid;
                params.previous = view._ssr_prior;
                params.local_probes.w = std::clamp(settings.intensity, 0.f, 1.f);
            }
            if (ctx.fog) {
                const auto& fog = scene.fog;
                params.fog = {fog.colour.r, fog.colour.g, fog.colour.b, std::max(fog.density, 0.f)};
                params.ambient.w = std::max(fog.start, 0.f);
                params.ground.w = std::clamp(fog.max_opacity, 0.f, 1.f);
            }
        }
        if (shared || !ctx.hybrid_reflections)
            geometry.assign(scene);
        if (shared)
            view._reflection_scene.reset();
        else
            select_reflection_scene(view, scene, geometry);
        auto& rays = shared ? *view._gi.ray_scene : *view._reflection_scene;
        // Match the main light pass. Borrowed probe volumes do not supply a view's direct area lighting.
        NativeRayArea area;
        if (ctx.gi_lit && view._gi.area_resolved)
            area = {_area_ltc.get(), view._gi.area_shading.get(), view._gi.area_emitter_count};
        const PassMarker marker{ctx.commands, _gpu_markers, "kin3d.ray_reflections"};
        if (!rays.record_reflections(*_owner->_frame, *view._ssr_buffer, view._ao_depth, view._ao_normals,
                                     ctx.glossy ? &view._glossy_material : nullptr, geometry, *this, params, lighting,
                                     area, shared, reason))
            return false;
        if (ctx.glossy && !resolve_glossy(ctx)) {
            reason = "glossy reflection resolve unavailable";
            return false;
        }
        const auto native = rays.stats();
        stats.ray_reflections_shared = shared;
        stats.ray_reflections_active = true;
        stats.ray_reflections_hybrid = ctx.hybrid_reflections;
        stats.ray_reflection_instances = native.instances;
        stats.ray_reflection_proxies = proxies;
        stats.ray_reflections_blas_builds = native.blas_builds;
        stats.ray_reflections_tlas_builds = native.tlas_builds;
        stats.ray_reflections_native_bytes = native.native_bytes;
        return true;
    } catch (const std::exception& e) {
        reason = e.what();
        return false;
    }
}

void GpuRenderer3D::near_light(FrameCtx& ctx) {
    auto& view = *ctx.view;
    auto& g = view._gi;
    auto& stats = ctx.stats;
    const auto& scene = ctx.scene;
    const f32 reach = scene.global_illumination.probes.native_near_reach;
    g.near_lit = false;
    if (!ctx.gi_resolved || !(reach > 0))
        return;
    auto& reason = stats.ray_near_fallback;
    try {
        // One ray a receiver is only worth having averaged over time, and the velocities are the whole view's.
        if (!ctx.temporal || !ctx.previous_storage)
            throw std::runtime_error("near light needs temporal anti-aliasing");
        if (view.extent() != view._size || scene.camera.projection != Projection3D::Perspective || !(reach <= 65504.f))
            throw std::runtime_error("near light needs a perspective view at its full size and a finite reach");
        if (!_near_light_pipeline)
            _near_light_pipeline = make_near_light_pipeline();
        if (!_near_light_pipeline)
            throw std::runtime_error("near light resolve unavailable");
        const u32 w = (u32(view._size.x) + 1) / 2, h = (u32(view._size.y) + 1) / 2;
        if (!g.near_light || g.near_light.width() != w || g.near_light.height() != h) {
            g.near_serial = 0;
            g.near_light =
                _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            constexpr auto usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
            for (auto* buffer : {&g.near_rays, &g.near_current, &g.near_previous})
                buffer->reset();
            // (The bridge asks this of any buffer that rays from the view write.)
            ensure_buffer(g.near_rays, w * h * 16, 64, usage | SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
            ensure_buffer(g.near_current, w * h * 16, 64, usage);
            ensure_buffer(g.near_previous, w * h * 16, 64, usage);
        }
        NativeRayReflections params{};
        std::array<SDL_GPUTextureSamplerBinding, 5> lighting;
        view_ray_params(ctx, params, lighting);
        params.sizes.y = f32(view._gpu_render_serial % 4096);
        params.tuning.w = reach;
        const bool shared = stats.ray_gi_active && g.ray_scene;
        auto& geometry = _reflection_draws;
        const struct Release {
            NativeRayDraws& draws;
            ~Release() { draws.clear(); } // it points into the scene, and holds stand-ins
        } release{geometry};
        if (shared) {
            geometry.assign(scene);
        } else {
            u32 proxies = 0;
            reflection_geometry(scene, geometry, proxies);
            select_reflection_scene(view, scene, geometry);
        }
        NativeRayArea area;
        if (g.area_resolved)
            area = {_area_ltc.get(), g.area_shading.get(), g.area_emitter_count};
        {
            const PassMarker marker{ctx.commands, _gpu_markers, "kin3d.near_light"};
            if (!(shared ? *g.ray_scene : *view._reflection_scene)
                     .record_reflections(*_owner->_frame, *g.near_rays, view._ao_depth, view._ao_normals, nullptr,
                                         geometry, *this, params, lighting, area, shared, reason, true))
                return;
        }
        const bool history = !ctx.taa_reset && g.near_serial && g.near_serial + 1 == view._gpu_render_serial;
        struct Uniforms {
            Mat4f to_world;
            Vec4f unproject_xy, unproject_zw, sizes, jitter;
        } u{params.to_world,
            params.unproject_xy,
            params.unproject_zw,
            {f32(w), f32(h), params.sizes.z, params.sizes.w},
            {g.near_jitter.x - ctx.jitter.x, g.near_jitter.y - ctx.jitter.y, history ? 1.f : 0.f, 0}};
        const PassMarker marker{ctx.commands, _gpu_markers, "kin3d.near_light_resolve"};
        const SDL_GPUStorageTextureReadWriteBinding light{.texture = g.near_light.handle(), .cycle = true};
        const SDL_GPUStorageBufferReadWriteBinding current{.buffer = g.near_current->handle()};
        auto* pass = SDL_BeginGPUComputePass(ctx.commands, &light, 1, &current, 1);
        if (!pass)
            throw std::runtime_error("near light resolve pass unavailable");
        SDL_BindGPUComputePipeline(pass, _near_light_pipeline);
        const SDL_GPUTextureSamplerBinding maps[] = {{g.surface_light.handle(), _point_sampler},
                                                     {view._ao_normals.handle(), _point_sampler}};
        SDL_BindGPUComputeSamplers(pass, 0, maps, 2);
        SDL_GPUBuffer* inputs[] = {g.near_rays->handle(), g.near_previous->handle()};
        SDL_BindGPUComputeStorageBuffers(pass, 0, inputs, 2);
        SDL_PushGPUComputeUniformData(ctx.commands, 0, &u, sizeof(u));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
        std::swap(g.near_current, g.near_previous);
        g.near_serial = view._gpu_render_serial;
        g.near_jitter = ctx.jitter;
        g.near_lit = stats.ray_near_active = true;
        stats.ray_near_history = history;
    } catch (const std::exception& e) {
        reason = e.what();
    }
}
#endif

bool GpuRenderer3D::ssr_trace(FrameCtx& ctx) {
    GpuView3D& view = *ctx.view;
    const SsrLayout layout = ssr_layout(view._size, view.extent());
    try {
        ensure_buffer(view._ssr_buffer, layout.words * 4, 64,
                      SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                          SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: screen-space reflections' buffer not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return false;
    }
    if (!ctx.prepass_ran || !view._ao_depth || !view._ao_normals)
        return false;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (ctx.scene.ssr.native_ray_query) {
        // Both traces use the same three words per pixel. A rejected ray pass leaves a completed SSR
        // trace untouched. The previous picture is replaced only after the native pass consumes it.
        const bool screen = ctx.hybrid_reflections && view._ssr_seen && trace_screen_reflections(ctx);
        if (trace_ray_reflections(ctx, screen)) {
            if (!ctx.glossy)
                ssr_pyramid(ctx, true);
            return true;
        }
        if (ctx.hybrid_reflections)
            return screen;
    }
#endif
    return view._ssr_seen && trace_screen_reflections(ctx);
}

bool GpuRenderer3D::trace_screen_reflections(FrameCtx& ctx) {
    auto& view = *ctx.view;
    const auto& scene = ctx.scene;
    const auto& settings = scene.ssr;
    const SsrLayout layout = ssr_layout(view._size, view.extent());
    struct Uniforms {
        f32 view[16], projection[16];
        f32 unproject_xy[4], unproject_zw[4];
        f32 sizes[4], shape[4], colour[4];
    } u{};
    const Mat4f camera_view = scene.camera.view();
    std::memcpy(u.view, camera_view.m, sizeof(u.view));
    std::memcpy(u.projection, ctx.main_projection.m, sizeof(u.projection));
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(u.unproject_xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(u.unproject_zw));
    u.sizes[0] = static_cast<f32>(layout.w);
    u.sizes[1] = static_cast<f32>(layout.h);
    u.sizes[2] = static_cast<f32>(view.extent().x);
    u.sizes[3] = static_cast<f32>(view.extent().y);
    u.shape[0] = std::max(settings.thickness, 1e-3f);
    u.shape[1] = std::max(settings.max_distance, 0.1f);
    u.shape[2] = static_cast<f32>(std::clamp(settings.steps, 8u, 128u));
    u.shape[3] = std::clamp(settings.intensity, 0.0f, 1.0f);
    u.colour[2] = ctx.temporal ? 1.0f : 0.0f;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const PassMarker marker{commands, _gpu_markers, "kin3d.ssr"};
    const SDL_GPUStorageBufferReadWriteBinding output{.buffer = view._ssr_buffer->handle()};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, _ssr_pipeline);
    const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
        {{view._ao_depth.handle(), _point_sampler}, {view._ao_normals.handle(), _point_sampler}}};
    SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), static_cast<u32>(inputs.size()));
    SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (layout.w + 7) / 8, (layout.h + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    ctx.stats.ssr_traces = 1;
    return true;
}

void GpuRenderer3D::ssr_pyramid(FrameCtx& ctx, bool reflection) {
    GpuView3D& view = *ctx.view;
    view._ssr_seen = false;
    if (!view._ssr_buffer || !_ssr_pyramid_pipeline || !ctx.prepass_ran || !view._ao_depth)
        return;
    // The frame's lit picture, linear where there is one: the temporal resolve's, the HDR view's, else the view's own
    // output (sRGB-encoded where the shader encoded it).
    SDL_GPUTexture* source = nullptr;
    bool encoded = false;
    if (reflection) {
        // The prepass reads the trace words in place. Keep a valid sampler bound for the picture variant.
        source = view._ao_normals.handle();
        view._ssr_seen = false; // only the completed post-resolve pyramid can become next frame's SSR history
    } else if (ctx.taa && ctx.shown)
        source = ctx.shown->handle();
    else if (view._hdr && view._scene)
        source = view._scene.handle();
    else if (view._resolved) {
        source = view._resolved->texture().handle();
        encoded = view._format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    }
    if (!source)
        return;
    const SsrLayout layout = ssr_layout(view._size, view.extent());
    if (view._ssr_buffer->size() < layout.words * 4)
        return;
    // Level 0 reads the part of the picture this render filled.
    const f32 share_x = static_cast<f32>(view.extent().x) / static_cast<f32>(std::max(view._size.x, 1)),
              share_y = static_cast<f32>(view.extent().y) / static_cast<f32>(std::max(view._size.y, 1));
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const PassMarker marker{commands, _gpu_markers, reflection ? "kin3d.reflection_filter" : "kin3d.ssr_picture"};
    // Level 0 from the picture, each level after from the one before: a pass each (each reads the one before's writes).
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
        {{source, _owner->_sampler_linear}, {view._ao_depth.handle(), _point_sampler}}};
    u32 w = layout.pw, h = layout.ph, first = layout.pyramid_word, before = first, bw = w, bh = h;
    if (reflection) {
        bw = layout.w;
        bh = layout.h;
    }
    for (u32 level = 0; level < layout.levels; ++level) {
        const SDL_GPUStorageBufferReadWriteBinding output{.buffer = view._ssr_buffer->handle()};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
        if (!pass)
            return;
        SDL_BindGPUComputePipeline(pass, _ssr_pyramid_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), static_cast<u32>(inputs.size()));
        const f32 params[16] = {static_cast<f32>(w),
                                static_cast<f32>(h),
                                static_cast<f32>(bw),
                                static_cast<f32>(bh),
                                static_cast<f32>(first),
                                static_cast<f32>(before),
                                level == 0 ? 1.0f : 0.0f,
                                encoded ? 1.0f : 0.0f,
                                share_x,
                                share_y,
                                view._options.compress && !view._hdr && !ctx.taa ? 1.0f : 0.0f,
                                reflection ? 1.f : 0.f,
                                unproject.zw[0],
                                unproject.zw[1],
                                unproject.zw[2],
                                unproject.zw[3]};
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
        before = first;
        bw = w;
        bh = h;
        first += w * h * 2;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    if (reflection) {
        ctx.reflection_filtered = true;
        return;
    }
    view._ssr_prior = ctx.view_projections[0];
    view._ssr_prior_y = ctx.scene.camera.projection_matrix(ctx.aspect).at(1, 1);
    view._ssr_prior_grid = {static_cast<i32>(layout.pw), static_cast<i32>(layout.ph)};
    view._ssr_prior_levels = layout.levels;
    view._ssr_seen = true;
}

bool GpuRenderer3D::read_environment(const IEnvironmentBackend3D* environment, std::vector<f32>& rgb, Vec2i& size) {
    const auto* own = environment ? dynamic_cast<const GpuEnvironment3D*>(environment) : _sky_env.get();
    if (!own || !own->source)
        return false;
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    const u32 w = own->source.width(), h = own->source.height();
    std::vector<u8> texels;
    if (!_device->read_texture_region(own->source, 0, 0, w, h, 8, texels) || texels.size() < std::size_t(w) * h * 8)
        return false;
    rgb.resize(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i)
        for (std::size_t c = 0; c < 3; ++c) {
            u16 half;
            std::memcpy(&half, &texels[i * 8 + c * 2], sizeof(half));
            rgb[i * 3 + c] = from_half(half);
        }
    size = {static_cast<i32>(w), static_cast<i32>(h)};
    return true;
}

bool GpuRenderer3D::read_reflection_capture(IReflectionCaptureBackend3D& base, std::vector<f32>& rgb, Vec2i& size) {
    auto* capture = dynamic_cast<GpuReflectionCapture3D*>(&base);
    if (!capture || !capture->source || capture->captured == 0)
        return false;
    // What is recorded so far (the capture's renders among it) goes to the GPU first, as before a pick's read-back.
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    const u32 w = capture->source.width(), h = capture->source.height();
    std::vector<u8> texels;
    if (!_device->read_texture_region(capture->source, 0, 0, w, h, 8, texels) || texels.size() < std::size_t(w) * h * 8)
        return false;
    rgb.resize(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i)
        for (std::size_t c = 0; c < 3; ++c) {
            u16 half;
            std::memcpy(&half, &texels[i * 8 + c * 2], sizeof(half));
            rgb[i * 3 + c] = from_half(half);
        }
    size = {static_cast<i32>(w), static_cast<i32>(h)};
    return true;
}

std::shared_ptr<IReflectionCaptureBackend3D> GpuRenderer3D::create_reflection_capture_from(Vec2i size,
                                                                                           std::span<const f32> rgb) {
    if (!_panorama_pipeline || !_filter_pipeline || !_environment_sampler || !_lights_available)
        return {};
    try {
        const u32 w = static_cast<u32>(size.x), h = static_cast<u32>(size.y);
        auto capture = std::make_shared<GpuReflectionCapture3D>();
        capture->source = reflection_texture(*_device, w, h, 1, GpuDevice::complete_mip_levels(w, h),
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        std::vector<u16> texels(std::size_t(w) * h * 4);
        for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
            for (std::size_t c = 0; c < 3; ++c)
                texels[i * 4 + c] = to_half(rgb[i * 3 + c]);
            texels[i * 4 + 3] = to_half(1.0f);
        }
        _device->update_texture(capture->source.handle(), 0, 0, w, h, reinterpret_cast<const u8*>(texels.data()), 8,
                                true);
        _device->generate_mipmaps(capture->source.handle());
        capture->captured = 1; // (as if captured: the renders that use it filter it)
        return capture;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: reflection capture not loaded",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

void GpuRenderer3D::prepare_reflections(FrameCtx& ctx) {
    ctx.probe_count = 0;
    ctx.offscreen_probes = 0;
    ctx.reflections = nullptr;
    const Lights3D& lights = ctx.scene.lights;
    if (!_lights_available || !_filter_pipeline || ctx.surface_only)
        return;
    // Reserve the camera's choices first. Secondary rays can hit boxes behind the eye or across a portal.
    bool rays = false;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    rays = ctx.ssr_wanted && ctx.scene.ssr.native_ray_query && !lights.reflection_probes.empty() &&
           SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()), "kin.vulkan.rt.enabled", false);
#endif
    struct Chosen {
        const ReflectionProbeSource3D* probe;
        std::shared_ptr<IReflectionCaptureBackend3D> capture;
        f32 distance, volume;
        bool offscreen;
    };
    std::vector<Chosen> chosen;
    const GpuView3D* view = ctx.view;
    const f32 aspect = static_cast<f32>(view->extent().x) / static_cast<f32>(std::max(view->extent().y, 1));
    const GpuFrustum frustum = frustum_of(ctx.scene.camera.view_projection(aspect));
    for (const ReflectionProbeSource3D& probe : lights.reflection_probes) {
        const auto& backend = probe.capture.backend();
        const auto* capture = dynamic_cast<const GpuReflectionCapture3D*>(backend.get());
        if (!capture || capture->captured == 0 || !(probe.intensity > 0.0f) ||
            !(probe.extent.x > 0.0f && probe.extent.y > 0.0f && probe.extent.z > 0.0f))
            continue;
        const Vec3f centre = probe.position + probe.box_offset;
        const bool offscreen = ctx.scene.cull && !sphere_in(frustum, centre, length(probe.extent));
        if (offscreen && !rays)
            continue;
        chosen.push_back({&probe, backend, length(centre - ctx.scene.camera.position),
                          probe.extent.x * probe.extent.y * probe.extent.z, offscreen});
    }
    std::stable_sort(chosen.begin(), chosen.end(), [](const Chosen& a, const Chosen& b) {
        if (a.offscreen != b.offscreen)
            return !a.offscreen;
        return a.probe->priority != b.probe->priority ? a.probe->priority > b.probe->priority : a.distance < b.distance;
    });
    if (chosen.size() > max_reflection_probes3d)
        chosen.resize(max_reflection_probes3d);
    // Blended in that order on the GPU: the higher priority, then the smaller box, first.
    std::stable_sort(chosen.begin(), chosen.end(), [](const Chosen& a, const Chosen& b) {
        return a.probe->priority != b.probe->priority ? a.probe->priority > b.probe->priority : a.volume < b.volume;
    });
    if (!ctx.environment && chosen.empty())
        return;
    try {
        // The array: the environment's specular size and levels (256 x 128 without one); made again when they change.
        const u32 w = ctx.environment ? ctx.environment->specular.width() : 256u;
        const u32 levels = ctx.environment ? ctx.environment->levels : 5u;
        if (!_reflections || _reflections.width() != w || _reflection_levels != levels) {
            _reflections =
                reflection_texture(*_device, w, w / 2, 1 + max_reflection_probes3d, levels + 1,
                                   SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            _reflection_levels = levels;
            _reflection_environment = nullptr;
            _reflection_layers = {};
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: reflection array not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return;
    }
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const u32 w = _reflections.width(), h = _reflections.height();
    // Layer 0: the environment's specular, copied when it was filtered again.
    if (ctx.environment && (_reflection_environment != ctx.environment ||
                            _reflection_environment_generation != ctx.environment->generation)) {
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            for (u32 level = 0; level < _reflection_levels; ++level) {
                const SDL_GPUTextureLocation from{.texture = ctx.environment->specular.handle(), .mip_level = level};
                const SDL_GPUTextureLocation to{.texture = _reflections.handle(), .mip_level = level};
                SDL_CopyGPUTextureToTexture(copy, &from, &to, std::max(1u, w >> level), std::max(1u, h >> level), 1,
                                            false);
            }
            SDL_EndGPUCopyPass(copy);
            _reflection_environment = ctx.environment;
            _reflection_environment_generation = ctx.environment->generation;
        }
    }
    // A layer each probe: the one its capture is in, else a free one, else the one read longest ago (not this render).
    ++_reflection_renders;
    const auto same = [](const std::weak_ptr<IReflectionCaptureBackend3D>& a,
                         const std::shared_ptr<IReflectionCaptureBackend3D>& b) {
        return !a.owner_before(b) && !b.owner_before(a);
    };
    for (const Chosen& c : chosen) {
        u32 layer = max_reflection_probes3d;
        for (u32 i = 0; i < max_reflection_probes3d && layer == max_reflection_probes3d; ++i)
            if (same(_reflection_layers[i].capture, c.capture) && !_reflection_layers[i].capture.expired())
                layer = i;
        if (layer == max_reflection_probes3d) {
            u64 oldest = ~u64{0};
            for (u32 i = 0; i < max_reflection_probes3d; ++i) {
                const ReflectionLayer& l = _reflection_layers[i];
                const u64 age = l.capture.expired() ? 0 : l.used;
                if (l.used != _reflection_renders && age < oldest) {
                    oldest = age;
                    layer = i;
                }
            }
            _reflection_layers[layer] = {c.capture, 0, 0};
        }
        ReflectionLayer& slot = _reflection_layers[layer];
        slot.used = _reflection_renders;
        const auto& capture = static_cast<const GpuReflectionCapture3D&>(*c.capture);
        if (slot.generation != capture.captured) {
            // Filtered into the array's layer as an environment's levels are, and one level more: what a diffuse
            // surface facing each way receives (over pi), as an environment's irradiance (8 x 4 at the sky's size: it
            // is smooth).
            for (u32 level = 0; level <= _reflection_levels; ++level) {
                const bool diffuse = level == _reflection_levels;
                const SDL_GPUStorageTextureReadWriteBinding output{
                    .texture = _reflections.handle(), .mip_level = level, .layer = 1 + layer};
                SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
                if (!pass)
                    return;
                SDL_BindGPUComputePipeline(pass, _filter_pipeline);
                const SDL_GPUTextureSamplerBinding source{capture.source.handle(), _environment_sampler};
                SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
                const u32 lw = std::max(1u, w >> level), lh = std::max(1u, h >> level);
                const f32 roughness =
                    _reflection_levels > 1 ? static_cast<f32>(level) / static_cast<f32>(_reflection_levels - 1) : 0.0f;
                const f32 params[8] = {static_cast<f32>(lw),
                                       static_cast<f32>(lh),
                                       diffuse ? 1.0f : roughness,
                                       diffuse      ? 2.0f
                                       : level == 0 ? 0.0f
                                                    : 1.0f,
                                       static_cast<f32>(capture.source.width()),
                                       static_cast<f32>(capture.source.height()),
                                       static_cast<f32>(diffuse ? irradiance_samples : environment_samples),
                                       0.0f};
                SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
                SDL_DispatchGPUCompute(pass, (lw + 7) / 8, (lh + 7) / 8, 1);
                SDL_EndGPUComputePass(pass);
            }
            slot.generation = capture.captured;
            ++ctx.stats.reflection_filters;
        }
        // Its record (kin_probe_reflection): the boxes' world-to-local rows and centre, the influence box and blend,
        // the parallax box (0: none) and intensity, where it was captured and its layer (negative: it gives no diffuse
        // light, ReflectionProbeSource3D::diffuse).
        const ReflectionProbeSource3D& probe = *c.probe;
        const Vec3f centre = probe.position + probe.box_offset;
        // (the rows of the matrix that turns world into local are where the rotation turns the axes)
        const Vec3f row_x = probe.rotation.rotate({1, 0, 0}), row_y = probe.rotation.rotate({0, 1, 0}),
                    row_z = probe.rotation.rotate({0, 0, 1});
        const Vec3f parallax =
            !probe.parallax ? Vec3f{}
            : (probe.parallax_extent.x > 0.0f && probe.parallax_extent.y > 0.0f && probe.parallax_extent.z > 0.0f)
                ? probe.parallax_extent
                : probe.extent;
        f32* r = ctx.probe_records.data() + std::size_t(ctx.probe_count) * 24;
        put(r, row_x, centre.x);
        put(r + 4, row_y, centre.y);
        put(r + 8, row_z, centre.z);
        put(r + 12, probe.extent, std::max(probe.blend, 0.0f));
        put(r + 16, parallax, probe.intensity);
        put(r + 20, probe.position, static_cast<f32>(1 + layer) * (probe.diffuse ? 1.0f : -1.0f));
        if (c.offscreen)
            ctx.offscreen_probes |= 1u << ctx.probe_count;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        if (rays && ctx.scene.ssr.native_glossy) {
            taa_hash(ctx.glossy_key, c.capture.get());
            // A live probe publishes a rolling set of faces. Refilter every publication,
            // but only reset the entire view on replacement or a full recapture.
            taa_hash(ctx.glossy_key, capture.last_whole_capture);
            taa_hash(ctx.glossy_key, r, 24 * sizeof(f32));
        }
#endif
        ++ctx.probe_count;
    }
    ctx.reflections = &_reflections;
    if (ctx.probe_count > u32(std::popcount(ctx.offscreen_probes)))
        ctx.lights_variant = true;
    ctx.stats.reflection_probes = ctx.probe_count;
}

} // namespace kin::gpu
