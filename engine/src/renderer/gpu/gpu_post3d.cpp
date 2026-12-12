#include "gpu_device.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <kin/renderer/color_grading.hpp>

namespace kin::gpu {

bool GpuRenderer3D::post_pass(SDL_GPUCommandBuffer* commands, const GpuTexture& target, SDL_GPUShader* shader,
                              std::span<const SDL_GPUTexture* const> sources, const std::array<f32, 4>& params,
                              SDL_GPUBuffer* storage) {
    auto* pipeline = fullscreen(shader, target.format());
    if (!pipeline)
        return false;
    SDL_GPUColorTargetInfo colour{};
    colour.texture = target.handle();
    colour.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colour.store_op = SDL_GPU_STOREOP_STORE;
    colour.cycle = true;
    auto* pass = SDL_BeginGPURenderPass(commands, &colour, 1, nullptr);
    if (!pass)
        return false;
    set_viewport(pass, target.width(), target.height());
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    std::array<SDL_GPUTextureSamplerBinding, 2> bindings{};
    for (std::size_t i = 0; i < sources.size(); ++i)
        bindings[i] = {.texture = const_cast<SDL_GPUTexture*>(sources[i]), .sampler = _owner->_sampler_linear};
    SDL_BindGPUFragmentSamplers(pass, 0, bindings.data(), static_cast<u32>(sources.size()));
    if (storage)
        SDL_BindGPUFragmentStorageBuffers(pass, 0, &storage, 1);
    SDL_PushGPUFragmentUniformData(commands, 0, params.data(), sizeof(params));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return true;
}

const GpuTexture* GpuRenderer3D::record_glow(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuTexture& source,
                                             const Glow3D& glow, const GpuTexture* base, f32 threshold,
                                             RenderDebugStats3D& stats) {
    view._glow_used = true;
    const u32 w = source.width(), h = source.height();
    // The levels: half the picture, then each half the one before while both sides stay 8 or more (at most 8); only
    // as many as needed when the glow is not wide (the flares read the third, the dirt's light the fourth).
    u32 levels = 0;
    for (u32 lw = (w + 1) / 2, lh = (h + 1) / 2; levels < 8 && lw >= 8 && lh >= 8; lw = (lw + 1) / 2, lh = (lh + 1) / 2)
        ++levels;
    const bool dirt_on = glow.dirt && glow.dirt_intensity > 0.0f;
    if (!glow.wide)
        levels = std::min(levels, dirt_on ? 4u : 3u);
    if (levels < 2)
        return nullptr;
    constexpr SDL_GPUTextureUsageFlags stored =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    const auto sized = [](const GpuTexture& t, u32 x, u32 y) { return t && t.width() == x && t.height() == y; };
    try {
        view._glow_down.resize(levels);
        view._glow_up.resize(glow.wide ? levels - 1 : 0);
        u32 lw = (w + 1) / 2, lh = (h + 1) / 2;
        for (u32 l = 0; l < levels; ++l, lw = (lw + 1) / 2, lh = (lh + 1) / 2) {
            if (!sized(view._glow_down[l], lw, lh))
                view._glow_down[l] = _device->create_target(lw, lh, hdr_format, stored);
            if (glow.wide && l + 1 < levels && !sized(view._glow_up[l], lw, lh))
                view._glow_up[l] = _device->create_target(lw, lh, hdr_format, stored);
        }
        const GpuTexture& second = view._glow_down[1];
        if (!sized(view._glow_flare, second.width(), second.height()))
            view._glow_flare = _device->create_target(second.width(), second.height(), hdr_format, stored);
        if (!sized(view._glow_streak, second.width(), second.height()))
            view._glow_streak = _device->create_target(second.width(), second.height(), hdr_format, stored);
        if (!sized(view._glow_final, (w + 1) / 2, (h + 1) / 2))
            view._glow_final = _device->create_target((w + 1) / 2, (h + 1) / 2, hdr_format, stored);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: glow targets not made", (LogFields{{.name = "reason", .value = e.what()}}));
        view._glow_down.clear();
        view._glow_up.clear();
        view._glow_flare = {};
        view._glow_streak = {};
        view._glow_final = {};
        return nullptr;
    }
    SDL_GPUSampler* linear = _owner->_sampler_linear;
    u32 dispatches = 0;
    // Down: the first level from the picture (Karis, threshold), the rest from the one before.
    for (u32 l = 0; l < levels; ++l) {
        const f32 params[4] = {l == 0 ? 1.0f : 0.0f, std::max(threshold, 0.0f), 0.0f, 0.0f};
        const SDL_GPUTextureSamplerBinding input{(l == 0 ? source : view._glow_down[l - 1]).handle(), linear};
        if (!compute_pass(commands, _glow_down_pipeline, view._glow_down[l], std::span{&input, 1}, params,
                          sizeof(params)))
            return nullptr;
        ++dispatches;
    }
    // Up (wide): each level mixed with the one below it, from the smallest (whose own light is its "up").
    if (glow.wide) {
        for (u32 l = levels - 1; l-- > 0;) {
            const GpuTexture& below = l + 2 == levels ? view._glow_down[l + 1] : view._glow_up[l + 1];
            const f32 params[4] = {std::clamp(glow.radius, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f};
            const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
                SDL_GPUTextureSamplerBinding{view._glow_down[l].handle(), linear},
                SDL_GPUTextureSamplerBinding{below.handle(), linear}};
            if (!compute_pass(commands, _glow_up_pipeline, view._glow_up[l], inputs, params, sizeof(params)))
                return nullptr;
            ++dispatches;
        }
    }
    // The ghosts and halo (from the third level where there is one: softer), and the streaks (from the second).
    const bool flares = glow.ghosts > 0.0f || glow.halo > 0.0f;
    if (flares) {
        const GpuTexture& bright = view._glow_down[std::min(2u, levels - 1)];
        const f32 params[8] = {
            std::clamp(glow.ghosts, 0.0f, 10.0f),       static_cast<f32>(std::clamp(glow.ghost_count, 1u, 8u)),
            std::clamp(glow.ghost_spacing, 0.0f, 1.0f), 0.0f,
            std::clamp(glow.halo, 0.0f, 10.0f),         std::clamp(glow.halo_width, 0.0f, 1.0f),
            static_cast<f32>(w) / static_cast<f32>(h),  0.0f};
        const SDL_GPUTextureSamplerBinding input{bright.handle(), linear};
        if (!compute_pass(commands, _glow_flare_pipeline, view._glow_flare, std::span{&input, 1}, params,
                          sizeof(params)))
            return nullptr;
        ++dispatches;
    }
    const f32 streaks = std::clamp(glow.streaks, 0.0f, 20.0f);
    if (streaks > 0.0f) {
        const f32 params[4] = {std::clamp(glow.streak_length, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f};
        const SDL_GPUTextureSamplerBinding input{view._glow_down[1].handle(), linear};
        if (!compute_pass(commands, _glow_streak_pipeline, view._glow_streak, std::span{&input, 1}, params,
                          sizeof(params)))
            return nullptr;
        ++dispatches;
    }
    // Together, with the lens dirt lit by a wide level (the fourth: about a sixteenth of the view across).
    const auto* dirt_backend = dirt_on ? dynamic_cast<const GpuTextureBackend*>(glow.dirt.backend().get()) : nullptr;
    const bool dirt = dirt_backend && dirt_backend->texture();
    const GpuTexture& dirt_light =
        glow.wide ? view._glow_up[std::min(3u, levels - 2)] : view._glow_down[std::min(3u, levels - 1)];
    const GpuTexture& glowing = glow.wide ? view._glow_up[0] : *base;
    const f32 params[8] = {flares ? 1.0f : 0.0f,
                           dirt ? std::clamp(glow.dirt_intensity, 0.0f, 10.0f) : 0.0f,
                           0.0f,
                           0.0f,
                           glow.streak_tint.r * streaks,
                           glow.streak_tint.g * streaks,
                           glow.streak_tint.b * streaks,
                           0.0f};
    const std::array<SDL_GPUTextureSamplerBinding, 5> inputs{
        SDL_GPUTextureSamplerBinding{glowing.handle(), linear},
        SDL_GPUTextureSamplerBinding{view._glow_flare.handle(), linear},
        SDL_GPUTextureSamplerBinding{view._glow_streak.handle(), linear},
        SDL_GPUTextureSamplerBinding{dirt_light.handle(), linear},
        SDL_GPUTextureSamplerBinding{dirt ? dirt_backend->texture().handle() : _owner->_white.handle(), linear}};
    if (!compute_pass(commands, _glow_compose_pipeline, view._glow_final, inputs, params, sizeof(params)))
        return nullptr;
    ++dispatches;
    stats.glow_dispatches += dispatches;
    return &view._glow_final;
}

bool GpuRenderer3D::record_bloom(SDL_GPUCommandBuffer* commands, const GpuTexture& source, const GpuTexture& result,
                                 const GpuTexture& scratch, f32 threshold, RenderDebugStats3D& stats) {
    const auto pass = [&](const GpuTexture& target, const GpuTexture& from, const std::array<f32, 4>& params) {
        const SDL_GPUTexture* image = from.handle();
        if (!post_pass(commands, target, _bloom_shader.handle(), std::span{&image, 1}, params))
            return false;
        ++stats.bloom_draws;
        return true;
    };
    const f32 w = static_cast<f32>(result.width()), h = static_cast<f32>(result.height());
    if (!pass(result, source, {0, threshold, 1.f / source.width(), 1.f / source.height()}))
        return false;
    // Exactly the stock extraction plus two across/down Gaussian rounds.
    for (int i = 0; i < 2; ++i) {
        const f32 step = static_cast<f32>(i + 1);
        if (!pass(scratch, result, {1, 0, step / w, 0}) || !pass(result, scratch, {1, 0, 0, step / h}))
            return false;
    }
    return true;
}

bool GpuRenderer3D::record_output(SDL_GPUCommandBuffer* commands, const GpuTexture& source, const GpuTexture& target,
                                  const GpuTexture* bloom, const OutputOptions3D& options, RenderDebugStats3D& stats,
                                  SDL_GPUBuffer* exposure) {
    const auto output = target.format();
    const bool plain = !options.tone_map_sdr;
    const f32 mode = plain ? (output == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ? 3.f : 2.f)
                     : output == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM      ? 0.f
                     : output == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB ? 1.f
                                                                           : 2.f;
    const std::array<const SDL_GPUTexture*, 2> sources{source.handle(), bloom ? bloom->handle() : source.handle()};
    // With an adapted exposure (auto exposure, tonemapped): the variants that multiply it in.
    const bool adapted = exposure && !plain && _output_auto_shader;
    SDL_GPUShader* const shader =
        adapted ? (options.dither && _output_dither_auto_shader ? _output_dither_auto_shader.handle()
                                                                : _output_auto_shader.handle())
        : options.dither && _output_dither_shader ? _output_dither_shader.handle()
                                                  : _output_shader.handle();
    if (!post_pass(commands, target, shader, sources,
                   {bloom ? options.bloom_strength : 0.f, plain ? 1.f : options.exposure, mode, 0},
                   adapted ? exposure : nullptr))
        return false;
    ++stats.output_draws;
    return true;
}

namespace {
// Grade3D's white balance as a matrix on linear sRGB (rows), as Unity's: the white the temperature and tint name (a
// CIE xy near the daylight locus, D65 at 0, 0), adapted to D65 in LMS (von Kries). Exactly the identity at 0, 0.
std::array<std::array<f32, 3>, 3> white_balance(f32 temperature, f32 tint) {
    std::array<std::array<f32, 3>, 3> m{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    if (temperature == 0.0f && tint == 0.0f)
        return m;
    const auto gains = [](f32 t, f32 n) {
        const f32 t1 = std::clamp(t, -1.0f, 1.0f) * (100.0f / 65.0f),
                  t2 = std::clamp(n, -1.0f, 1.0f) * (100.0f / 65.0f);
        const f32 x = 0.31271f - t1 * (t1 < 0.0f ? 0.1f : 0.05f);
        const f32 y = 2.87f * x - 3.0f * x * x - 0.27509507f + t2 * 0.05f;
        const f32 X = x / y, Y = 1.0f, Z = (1.0f - x - y) / y;
        const std::array<f32, 3> lms{0.7328f * X + 0.4296f * Y - 0.1624f * Z, -0.7036f * X + 1.6975f * Y + 0.0061f * Z,
                                     0.0030f * X + 0.0136f * Y + 0.9834f * Z};
        return lms;
    };
    const auto white = gains(temperature, tint), d65 = gains(0.0f, 0.0f);
    static constexpr f32 to_lms[3][3] = {{3.90405e-1f, 5.49941e-1f, 8.92632e-3f},
                                         {7.08416e-2f, 9.63172e-1f, 1.35775e-3f},
                                         {2.31082e-2f, 1.28021e-1f, 9.36245e-1f}};
    static constexpr f32 from_lms[3][3] = {{2.85847e+0f, -1.62879e+0f, -2.48910e-2f},
                                           {-2.10182e-1f, 1.15820e+0f, 3.24281e-4f},
                                           {-4.18120e-2f, -1.18169e-1f, 1.06867e+0f}};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {
            f32 sum = 0.0f;
            for (int k = 0; k < 3; ++k)
                sum += from_lms[r][k] * (d65[k] / white[k]) * to_lms[k][c];
            m[r][c] = sum;
        }
    return m;
}
} // namespace

const GpuTexture* GpuRenderer3D::lut_texture(const std::shared_ptr<const ColorLut>& lut) {
    if (!lut || lut->size() < 2)
        return nullptr;
    std::erase_if(_lut_textures, [](const LutTexture& t) { return t.source.expired(); });
    auto found = std::find_if(_lut_textures.begin(), _lut_textures.end(),
                              [&](const LutTexture& t) { return t.key == lut.get(); });
    if (found == _lut_textures.end()) {
        const i32 n = lut->size();
        Texture texture = _owner->create_texture({n * n, n}, TextureFormat::Rgba8, lut->strip().data());
        if (!texture)
            return nullptr;
        _lut_textures.push_back({lut, lut.get(), std::move(texture)});
        found = std::prev(_lut_textures.end());
    }
    const auto* backend = dynamic_cast<const GpuTextureBackend*>(found->texture.backend().get());
    return backend && backend->texture() ? &backend->texture() : nullptr;
}

bool GpuRenderer3D::record_output_effects(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuTexture& source,
                                          const GpuTexture* bloom, const OutputOptions3D& options,
                                          const CameraEffects3D& effects, SDL_GPUBuffer* exposure,
                                          RenderDebugStats3D& stats) {
    const GpuTexture& target = view._resolved->texture();
    const auto output = target.format();
    const bool plain = !options.tone_map_sdr;
    const f32 mode = plain ? (output == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ? 3.f : 2.f)
                     : output == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM      ? 0.f
                     : output == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB ? 1.f
                                                                           : 2.f;
    const bool adapted = exposure != nullptr && !plain;
    if (!exposure) {
        if (!_effects_no_exposure) {
            try {
                _effects_no_exposure = std::make_shared<GpuBuffer>(
                    _device->create_buffer(exposure_buffer_usage, nullptr, exposure_state_bytes));
            } catch (const std::exception&) {
                return false;
            }
        }
        exposure = _effects_no_exposure->handle();
    }
    const Lens3D& lens = effects.lens;
    const Film3D& film = effects.film;
    const Grade3D& grade = effects.grade;
    const bool look = grade.lut_strength > 0.0f;
    const GpuTexture* lut_a = look ? lut_texture(grade.lut ? grade.lut : grade.lut_to) : nullptr;
    const GpuTexture* lut_b = look && grade.lut ? lut_texture(grade.lut_to) : nullptr;
    const auto& first = grade.lut ? grade.lut : grade.lut_to;
    const auto balance = white_balance(grade.temperature, grade.tint);
    struct {
        f32 a[4], flags[4], lens[4], film[4], balance[3][4], grade[4], lut_size[4];
    } u{};
    const f32 a[4] = {bloom ? options.bloom_strength : 0.f, plain ? 1.f : options.exposure, mode, 0};
    std::memcpy(u.a, a, sizeof(a));
    u.flags[0] = adapted ? 1.0f : 0.0f;
    u.flags[1] = options.dither ? 1.0f : 0.0f;
    u.flags[2] = static_cast<f32>(static_cast<u32>(grade.tone_curve));
    u.flags[3] = static_cast<f32>(view._grain_frame++ % 65536u);
    u.lens[0] = std::clamp(lens.vignette, 0.0f, 1.0f);
    u.lens[1] = std::clamp(lens.vignette_smoothness, 0.01f, 1.0f);
    u.lens[2] = std::clamp(lens.vignette_roundness, 0.0f, 1.0f);
    u.lens[3] = std::clamp(lens.chromatic_aberration, 0.0f, 0.02f);
    u.film[0] = std::clamp(film.grain, 0.0f, 1.0f);
    u.film[1] = std::clamp(film.grain_size, 1.0f, 4.0f);
    u.film[2] = static_cast<f32>(target.width()) / static_cast<f32>(std::max(target.height(), 1u));
    u.film[3] = lut_a ? (lut_b ? 2.0f : 1.0f) : 0.0f;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            u.balance[r][c] = balance[r][c];
    u.grade[0] = std::clamp(grade.contrast, 0.0f, 2.0f);
    u.grade[1] = std::clamp(grade.saturation, 0.0f, 2.0f);
    u.grade[2] = std::clamp(grade.lut_strength, 0.0f, 1.0f);
    u.grade[3] = std::clamp(grade.lut_mix, 0.0f, 1.0f);
    u.lut_size[0] = first ? static_cast<f32>(first->size()) : 0.0f;
    u.lut_size[1] = grade.lut && grade.lut_to ? static_cast<f32>(grade.lut_to->size()) : 0.0f;
    auto* pipeline = fullscreen(_output_effects_shader.handle(), target.format());
    if (!pipeline)
        return false;
    SDL_GPUColorTargetInfo colour{};
    colour.texture = target.handle();
    colour.load_op = SDL_GPU_LOADOP_DONT_CARE;
    colour.store_op = SDL_GPU_STOREOP_STORE;
    colour.cycle = true;
    auto* pass = SDL_BeginGPURenderPass(commands, &colour, 1, nullptr);
    if (!pass)
        return false;
    set_viewport(pass, target.width(), target.height());
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_GPUSampler* linear = _owner->_sampler_linear;
    const std::array<SDL_GPUTextureSamplerBinding, 4> bindings{
        SDL_GPUTextureSamplerBinding{source.handle(), linear},
        SDL_GPUTextureSamplerBinding{bloom ? bloom->handle() : source.handle(), linear},
        SDL_GPUTextureSamplerBinding{lut_a ? lut_a->handle() : _owner->_white.handle(), linear},
        SDL_GPUTextureSamplerBinding{lut_b ? lut_b->handle() : _owner->_white.handle(), linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, bindings.data(), static_cast<u32>(bindings.size()));
    SDL_BindGPUFragmentStorageBuffers(pass, 0, &exposure, 1);
    SDL_PushGPUFragmentUniformData(commands, 0, &u, sizeof(u));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    ++stats.output_draws;
    ++stats.camera_effect_draws;
    return true;
}

bool GpuRenderer3D::finish_view(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuTexture& source, bool plain,
                                bool dither, f32 time, RenderDebugStats3D& stats, const CameraEffects3D* effects) {
    const bool bloom = !plain && view._options.bloom > 0 && view._bloom_a && view._bloom_b;
    // Glow3D shapes the glow (and needs it); else kin's own bloom, as ever.
    const Glow3D* glow = bloom && effects && effects->glow.shapes_glow() ? &effects->glow : nullptr;
    if (glow && !_capabilities.glow) {
        warn_once(_glow_warned, "3D: the glow's shape and the lens' flares asked for, but this device cannot: off");
        glow = nullptr;
    }
    const GpuTexture* glowing = nullptr;
    if (glow && glow->wide)
        glowing = record_glow(commands, view, source, *glow, nullptr, view._options.bloom_threshold, stats);
    if (bloom && !glowing &&
        !record_bloom(commands, source, view._bloom_a, view._bloom_b, view._options.bloom_threshold, stats))
        return false;
    if (glow && !glow->wide)
        glowing = record_glow(commands, view, source, *glow, &view._bloom_a, view._options.bloom_threshold, stats);
    const GpuTexture* bloom_texture = !bloom ? nullptr : glowing ? glowing : &view._bloom_a;
    // Auto exposure meters the picture before the bloom is added (the glow follows the exposure as the scene does).
    // An HDR 2D pipeline (mode 2) tonemaps itself: there is nothing to expose here.
    const bool tonemapped = !plain && view._output_format != hdr_format;
    const bool metered =
        view._options.auto_exposure.enabled && tonemapped && meter_exposure(commands, view, source, time, stats);
    if (effects && effects->lens_film_or_grade()) {
        if (_output_effects_shader)
            return record_output_effects(commands, view, source, bloom_texture,
                                         {.bloom_strength = bloom ? view._options.bloom : 0.f,
                                          .exposure = view._options.exposure,
                                          .tone_map_sdr = !plain,
                                          .dither = dither},
                                         *effects, metered ? view._exposure->handle() : nullptr, stats);
        warn_once(_effects_warned, "3D: the camera's lens, film and grade asked for, but this device cannot: off");
    }
    return record_output(commands, source, view._resolved->texture(), bloom_texture,
                         {.bloom_strength = bloom ? view._options.bloom : 0.f,
                          .exposure = view._options.exposure,
                          .tone_map_sdr = !plain,
                          .dither = dither},
                         stats, metered ? view._exposure->handle() : nullptr);
}

bool GpuRenderer3D::meter_exposure(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuTexture& source, f32 time,
                                   RenderDebugStats3D& stats) {
    if (!_capabilities.auto_exposure) {
        warn_once(_auto_exposure_warned, "3D: auto exposure asked for, but this device cannot do it: off");
        return false;
    }
    const AutoExposure3D& options = view._options.auto_exposure;
    // The histogram's range: 28 stops of luminance from 2^-14 (a moonless night) in 127 bins (bin 0 is black).
    constexpr f32 lowest_log = -14.0f, bins_per_stop = 127.0f / 28.0f;
    if (!view._exposure) {
        try {
            view._exposure = std::make_shared<GpuBuffer>(
                _device->create_buffer(exposure_buffer_usage, nullptr, exposure_state_bytes));
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: auto exposure buffer not made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            return false;
        }
        view._exposure_valid = false;
    }
    // The step since the view's last metered render: Scene3D::time's when it moved forward (at most a second), else
    // the wall clock's (at most a quarter of a second, so a pause does not snap it).
    const auto now = std::chrono::steady_clock::now();
    f32 dt = 0.0f;
    if (view._exposure_valid) {
        const f32 step = time - view._exposure_time;
        dt = view._exposure_time_seen && step > 0.0f && step <= 1.0f
                 ? step
                 : std::min(0.25f, std::chrono::duration<f32>(now - view._exposure_wall).count());
    }
    view._exposure_time = time;
    view._exposure_time_seen = true;
    view._exposure_wall = now;
    const bool reset = !view._exposure_valid;
    const f32 low = std::clamp(options.low, 0.0f, 1.0f), high = std::clamp(options.high, low, 1.0f);
    const f32 min_ev = std::min(options.min_ev, options.max_ev), max_ev = std::max(options.min_ev, options.max_ev);
    const f32 params[12] = {lowest_log,
                            bins_per_stop,
                            low,
                            high,
                            std::log2(std::max(options.key, 1e-6f)),
                            min_ev,
                            max_ev,
                            reset ? 1.0f : 0.0f,
                            1.0f - std::exp(-dt * std::max(options.speed_up, 0.0f)),
                            1.0f - std::exp(-dt * std::max(options.speed_down, 0.0f)),
                            1.0f,
                            options.compensation_ev};
    const SDL_GPUStorageBufferReadWriteBinding state{view._exposure->handle(), false};
    // A new buffer holds nothing yet: cleared first (the adapt shader's mode 0), so the histogram starts at zero.
    if (reset) {
        if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &state, 1)) {
            SDL_BindGPUComputePipeline(pass, _exposure_adapt_pipeline);
            f32 clear[12];
            std::memcpy(clear, params, sizeof(clear));
            clear[10] = 0.0f;
            SDL_PushGPUComputeUniformData(commands, 0, clear, sizeof(clear));
            SDL_DispatchGPUCompute(pass, 1, 1, 1);
            SDL_EndGPUComputePass(pass);
            ++stats.exposure_dispatches;
        } else {
            return false;
        }
    }
    if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &state, 1)) {
        const u32 blocks_x = (source.width() + 1) / 2, blocks_y = (source.height() + 1) / 2;
        SDL_BindGPUComputePipeline(pass, _exposure_histogram_pipeline);
        const SDL_GPUTextureSamplerBinding picture{source.handle(), _owner->_sampler_linear};
        SDL_BindGPUComputeSamplers(pass, 0, &picture, 1);
        const f32 meter[8] = {1.0f / static_cast<f32>(source.width()),
                              1.0f / static_cast<f32>(source.height()),
                              lowest_log,
                              bins_per_stop,
                              std::clamp(options.centre_weight, 0.0f, 1.0f),
                              static_cast<f32>(blocks_x),
                              static_cast<f32>(blocks_y),
                              0.0f};
        SDL_PushGPUComputeUniformData(commands, 0, meter, sizeof(meter));
        SDL_DispatchGPUCompute(pass, (blocks_x + 15) / 16, (blocks_y + 15) / 16, 1);
        SDL_EndGPUComputePass(pass);
        ++stats.exposure_dispatches;
    } else {
        return false;
    }
    // A pass of its own: SDL_GPU orders writes between passes, not between the dispatches of one.
    if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &state, 1)) {
        SDL_BindGPUComputePipeline(pass, _exposure_adapt_pipeline);
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, 1, 1, 1);
        SDL_EndGPUComputePass(pass);
        ++stats.exposure_dispatches;
    } else {
        return false;
    }
    view._exposure_valid = true;
    // Out to the CPU (Renderer3D::exposure), once the last copy has come back: ev, exposure, target, a 16-byte copy.
    if (!view._exposure_read) {
        auto read = std::make_shared<GpuExposureReadback>();
        read->device = _device->shared();
        const SDL_GPUTransferBufferCreateInfo info{
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = 16, .props = 0};
        read->transfer = SDL_CreateGPUTransferBuffer(_device->handle(), &info);
        if (read->transfer)
            view._exposure_read = std::move(read);
    }
    if (view._exposure_read && !view._exposure_read->poll()) {
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            const SDL_GPUBufferRegion from{.buffer = view._exposure->handle(), .offset = 128 * sizeof(u32), .size = 16};
            const SDL_GPUTransferBufferLocation to{.transfer_buffer = view._exposure_read->transfer, .offset = 0};
            SDL_DownloadFromGPUBuffer(copy, &from, &to);
            SDL_EndGPUCopyPass(copy);
            view._exposure_read->recorded = true;
            _exposure_unfenced.push_back(view._exposure_read);
        }
    }
    return true;
}

const GpuTextureBackend* GpuRenderer3D::post_texture(const Texture& texture, bool attachment) const {
    const auto* gpu = dynamic_cast<const GpuTextureBackend*>(texture.backend().get());
    const auto usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | (attachment ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0);
    return gpu && gpu->texture() && gpu->texture().belongs_to(_device->handle()) && !texture.array_layers() &&
                   gpu->texture().format() == hdr_format && (gpu->texture().usage() & usage) == usage
               ? gpu
               : nullptr;
}

bool GpuRenderer3D::render_bloom(const BloomTargets3D& targets, const Texture& source, const BloomOptions3D& options,
                                 RenderDebugStats3D& stats) {
    const auto* input = post_texture(source, false);
    const auto* result = post_texture(targets.result, true);
    const auto* scratch = post_texture(targets.scratch, true);
    if (!_capabilities.bloom_pass || !input || !result || !scratch || result->size() != scratch->size() ||
        source == targets.result || source == targets.scratch || targets.result == targets.scratch ||
        !std::isfinite(options.threshold) || options.threshold < 0)
        return false;
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    _owner->ensure_frame();
    _owner->flush_to_frame();
    for (const auto& t : {source, targets.result, targets.scratch})
        _owner->retain(t);
    input->mark_material_read(_owner->_frame_serial);
    // Both intermediates are read as well as written within the operation.
    result->mark_material_read(_owner->_frame_serial);
    scratch->mark_material_read(_owner->_frame_serial);
    const bool ok = record_bloom(_owner->_frame->command_buffer(), input->texture(), result->texture(),
                                 scratch->texture(), options.threshold, stats);
    result->bump_version();
    scratch->bump_version(); // conservative after a recording failure/partial write too
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return ok;
}

bool GpuRenderer3D::render_output(const RenderTarget& target, const Texture& source, const OutputOptions3D& options,
                                  RenderDebugStats3D& stats) {
    const auto* input = post_texture(source, false);
    const auto* bloom = options.bloom ? post_texture(options.bloom, false) : nullptr;
    const auto* output = dynamic_cast<const GpuTextureBackend*>(target.texture().backend().get());
    if (!_capabilities.output_pass || !input || !output || !output->texture() ||
        !output->texture().belongs_to(_device->handle()) || output->texture().format() != _owner->_target_format ||
        !(output->texture().usage() & SDL_GPU_TEXTUREUSAGE_COLOR_TARGET) || source == target.texture() ||
        (options.bloom && (!bloom || options.bloom == target.texture())) || !std::isfinite(options.exposure) ||
        options.exposure < 0 || !std::isfinite(options.bloom_strength) || options.bloom_strength < 0 ||
        (options.bloom_strength > 0 && !bloom))
        return false;
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    _owner->ensure_frame();
    _owner->flush_to_frame();
    _owner->retain(source);
    _owner->retain(target.texture());
    // A later CPU upload must not overtake this queued write, either.
    output->mark_material_read(_owner->_frame_serial);
    input->mark_material_read(_owner->_frame_serial);
    if (options.bloom_strength > 0) {
        _owner->retain(options.bloom);
        bloom->mark_material_read(_owner->_frame_serial);
    }
    const bool ok = record_output(_owner->_frame->command_buffer(), input->texture(), output->texture(),
                                  options.bloom_strength > 0 ? &bloom->texture() : nullptr, options, stats);
    output->bump_version();
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return ok;
}

} // namespace kin::gpu
