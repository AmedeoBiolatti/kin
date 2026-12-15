#include "gpu_atmosphere3d.hpp"

#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_lighting3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <kin/core/hash.hpp>
#include <kin/platform/log.hpp>
#include <utility>

namespace kin::gpu {

namespace {

// The stretches each ray of the fog's sunlit share is walked in (closer together near the camera).
constexpr u32 fog_sun_steps = 16;
// Below this ratio of dimmer to brighter light a changed beam drops its lighting history.
constexpr f32 fog_changed_ratio = .8f;
// fog_volume.comp's Params (Fog3D::volumetric).
struct FogVolumeUniforms {
    f32 eye[4];     // w: the volume's depth
    f32 forward[4]; // w: lights
    f32 ray00[4];   // the top-left corner's ray at view depth 1
    f32 ray_x[4];
    f32 ray_y[4];
    f32 size[4];   // cells; w: the history's share
    f32 jitter[4]; // the points' offset in their cells; w: the lobe's anisotropy
    f32 previous[16];
    f32 previous_eye[4];
    f32 previous_forward[4]; // w: 1 with a history
    FogParamUniforms fog;
    f32 sun[4];       // toward the sun; w: its shadow's strength
    f32 sun_light[4]; // 0: the sun not in the volume
    f32 fill[4];      // toward the fill light
    f32 fill_light[4];
    f32 sun_matrix[4 * 16];
    f32 sun_end[4];
    f32 sun_bias[4];
    f32 sun_shadow[4]; // cascades (0: none), the view depth they reach
    f32 cloud_map[4];  // the clouds' shadow (kin_cloud_shadow's map and toward; toward.w 0: none)
    f32 cloud_toward[4];
    f32 portal_sun[4]; // x: opening count, y: previous images appended after the lights
    PortalSunLight portal[max_portal_sun_maps];
};
static_assert(sizeof(FogVolumeUniforms) == 1840);
// fog_volume_depth.comp's.
struct FogReachUniforms {
    f32 unproject_zw[4];
    f32 sizes[4]; // the columns, the depth's size
    f32 tile[4];  // pixels a column across and down; 0 the tiles' step, 1 the neighbourhood's
};
static_assert(sizeof(FogReachUniforms) == 48);
// fog_volume_integrate.comp's.
struct FogIntegrateUniforms {
    f32 eye[4];
    f32 ray00[4];
    f32 ray_x[4];
    f32 ray_y[4];
    f32 size[4]; // cells; w: 1 - the fog's greatest opacity
};
static_assert(sizeof(FogIntegrateUniforms) == 80);

// clouds_trace.comp's.
struct CloudTraceUniforms {
    f32 to_world[16];
    f32 eye[4]; // w: the frame's number
    f32 size[4];
    CloudParamUniforms clouds;
    AtmosphereUniforms atmosphere;
    FogParamUniforms fog;
    f32 unproject_xy[4]; // the pre-pass's depth to view space (gtao.comp's)
    f32 unproject_zw[4];
    f32 depth[4]; // the depth's size, 1 when it bounds the rays
};
static_assert(sizeof(CloudTraceUniforms) == 464);
// clouds_resolve.comp's.
struct CloudResolveUniforms {
    f32 to_world[16];
    f32 previous[16];
    f32 eye[4];
    f32 size[4]; // the texels, the history's share, 1 with a history
};
static_assert(sizeof(CloudResolveUniforms) == 160);

// cloud_shadow.comp's.
struct CloudShadowUniforms {
    f32 map[4];    // kin_cloud_shadow's
    f32 toward[4]; // w: samples
    f32 size[4];
    CloudParamUniforms clouds;
};
static_assert(sizeof(CloudShadowUniforms) == 224);
// cloud_shadow_screen.comp's.
struct CloudScreenUniforms {
    f32 to_world[16];
    f32 unproject_xy[4];
    f32 unproject_zw[4];
    f32 sizes[4];
    f32 map[4];
    f32 toward[4];
};
static_assert(sizeof(CloudScreenUniforms) == 144);
// clouds_env.frag's.
struct CloudEnvUniforms {
    f32 eye[4];
    f32 target[4];
    CloudParamUniforms clouds;
    AtmosphereUniforms atmosphere;
    FogParamUniforms fog; // (not read)
};
static_assert(sizeof(CloudEnvUniforms) == 352);
// Samples along the sun's ray through the layer for each texel of the clouds' shadow map.
constexpr u32 cloud_shadow_steps = 48;

// sky.frag's slot 1 (slot 0 of sky_velocity_only.frag).
struct SkyUniforms {
    f32 inverse_view_projection[16];
    f32 view_projection[16];
    f32 prior_view_projection[16];
    f32 target[4]; // the picture's size, 1 to show the panorama, 1 when orthographic
    f32 camera[4];
    f32 forward[4];
    f32 disc[4]; // the sun's angular radius, the moon's, the sun disc's radiance over its light, the stars' brightness
    f32 moon_color[4]; // the moon disc's radiance, 1 when drawn
    AtmosphereUniforms atmosphere;
    FogParamUniforms fog;
};
static_assert(sizeof(SkyUniforms) == 416);
// sky_env.frag's.
struct SkyEnvUniforms {
    f32 target[4];
    AtmosphereUniforms atmosphere;
};
static_assert(sizeof(SkyEnvUniforms) == 96);

// How much brighter than the sky's light the moon's disc is drawn: the moon's light is a sky-scale one (0.1 at full
// moon).
constexpr f32 moon_disc_gain = 20.0f;
// The sky's panorama for image-based light: its size (2:1), as the environment filter wants it.
constexpr u32 sky_env_width = 256, sky_env_height = 128;

} // namespace

SDL_GPUGraphicsPipeline* GpuRenderer3D::sky_pipeline(SDL_GPUTextureFormat format, u32 samples, bool velocity) const {
    if (!_sky_available || (velocity && !_sky_velocity_shader)) {
        return nullptr;
    }
    // Reverse Z: the sky is drawn at depth 0 and passes where the depth buffer still holds the far plane (cleared to 0)
    // and nowhere something was drawn (greater than 0). Replaces: it is opaque.
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = (velocity ? _sky_velocity_shader : _sky_shader).handle(),
                                                 .blend = GpuBlendMode::Replace,
                                                 .format = format,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = _depth_format,
                                                 .depth = GpuDepthTest::Test,
                                                 .samples = sample_count(samples),
                                                 .extra_format = velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                                                 .extra_write = velocity});
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::sky_velocity_pipeline(SDL_GPUTextureFormat depth, bool glossy) const {
    if (!_sky_velocity_only_shader) {
        return nullptr;
    }
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = _sky_velocity_only_shader.handle(),
                                                 .blend = GpuBlendMode::Replace,
                                                 .format = hdr_format,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = depth,
                                                 .depth = GpuDepthTest::Test,
                                                 // The sky writes velocity only. Depth zero excludes it from rays.
                                                 .extra_format = glossy ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
                                                                        : SDL_GPU_TEXTUREFORMAT_INVALID});
}

void GpuRenderer3D::fog_under_clouds(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    ctx.fog_sky = scene.sky;
    ctx.fog_look = scene.fog;
    if (!ctx.fog || ctx.surface_only || !_clouds_trace_pipeline || !clouds_possible(scene.clouds, scene.camera)) {
        return;
    }
    // Under clouds covering a share f of the sky round the camera, the air is lit less by the sun and more by the
    // clouds' own light: the sky's colour is (1 - f) of the clear sky's and f of the light the clouds' bases show (half
    // the sky's from above and half the ground's: their ambient terms, in grey), and the sun's glow (1 - f) of its.
    // The fog's passes that walk the sun through the clouds' shadow (fog_volume, fog_sun) keep the scene's.
    // (A map of the game's: its texels are on the GPU only, so its share is taken as the coverage asked for.)
    const f32 f = scene.clouds.weather_map ? std::clamp(scene.clouds.coverage, 0.0f, 1.0f)
                                           : cloud_model::cover_share(scene.clouds, scene.camera.position, scene.time);
    if (f <= 0.0f) {
        return;
    }
    make_cloud_params(ctx);
    const CloudParamUniforms& k = ctx.cloud_params;
    // (Neutral: the clouds' droplets scatter the sky's and the sun's light many times without changing its hue, and
    // under them it is mostly the sun's: their light's luminance in grey.)
    const f32 a = 0.5f * k.detail_offset[3];
    const f32 grey =
        (0.2126f * (k.ambient_top[0] + k.ambient_bottom[0]) + 0.7152f * (k.ambient_top[1] + k.ambient_bottom[1]) +
         0.0722f * (k.ambient_top[2] + k.ambient_bottom[2])) *
        a;
    const LinearRgb base{grey, grey, grey};
    ctx.fog_sky.intensity *= 1.0f - f;
    ctx.fog_sky.night_color = ctx.fog_sky.night_color + base * f;
    ctx.fog_look.sun_scatter *= 1.0f - f;
}

void GpuRenderer3D::sky_environment(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const Sky3D& sky = scene.sky;
    stats.sky_env_generations = _sky_env_generations;
    if (!scene.lights.sky_lights_scene || sky.mode != SkyMode3D::Procedural || !_sky_env_shader || !_filter_pipeline ||
        !_environment_sampler) {
        return;
    }
    // What the panorama is a function of: the sun and moon, the haze, the intensities and the colours. It is made again
    // when any of them has moved by more than the threshold, and not sooner than `light_interval` renders after the
    // last time.
    AtmosphereUniforms atmosphere{};
    fill_atmosphere(atmosphere, sky, scene.lights.sun.direction);
    std::array<f32, 16> key{};
    std::size_t k = 0;
    for (const f32* part : {atmosphere.sun, atmosphere.moon}) {
        for (int i = 0; i < 3; ++i) {
            key[k++] = part[i];
        }
    }
    key[k++] = atmosphere.sun[3];
    key[k++] = atmosphere.shape[0];
    key[k++] = atmosphere.shape[2];
    key[k++] = atmosphere.shape[3];
    for (const f32* part : {atmosphere.ground, atmosphere.night}) {
        for (int i = 0; i < 3 && k < key.size(); ++i) {
            key[k++] = part[i];
        }
    }
    f32 moved = 0.0f;
    for (std::size_t i = 0; i < key.size(); ++i) {
        // Relative to a light of 1 and above: the sun's intensity of 3 moving by a hundredth is a third of a percent.
        moved = std::max(moved, std::abs(key[i] - _sky_key[i]) / std::max(1.0f, std::abs(_sky_key[i])));
    }
    // The clouds in it (Scene3D::clouds): what they are made of, how far the wind has taken them and where the camera
    // is, in shares of their shapes' tile and of a kilometre: a drift of a fraction of a percent of a tile makes it
    // again (every few seconds at the default wind), not every frame.
    const Clouds3D& clouds = scene.clouds;
    const bool with_clouds =
        _clouds_env_shader && _clouds_trace_pipeline && _cloud_noise_pipeline && clouds_possible(clouds, scene.camera);
    std::array<f32, 12> cloud_key{};
    if (with_clouds) {
        const f32 tile = 1.0f / std::max(clouds.shape_scale, 1.0f);
        const Vec3f drift = clouds.wind * scene.time;
        const Vec3f eye = scene.camera.position;
        cloud_key = {1.0f,
                     clouds.coverage,
                     clouds.kind,
                     clouds.bottom * 0.001f,
                     clouds.top * 0.001f,
                     clouds.density * 10.0f,
                     clouds.erosion,
                     drift.x * tile,
                     drift.z * tile,
                     eye.x * tile,
                     eye.z * tile,
                     eye.y * 0.001f};
    }
    for (std::size_t i = 0; i < cloud_key.size(); ++i) {
        moved = std::max(moved, std::abs(cloud_key[i] - _sky_env_clouds[i]));
    }
    // (Another coverage map: made again.)
    const void* weather = with_clouds ? clouds.weather_map.backend().get() : nullptr;
    if (weather != _sky_env_weather) {
        moved = std::max(moved, 1.0f);
    }
    const bool have = _sky_env && _sky_env->filtered;
    const bool changed = !have || moved > sky.light_threshold;
    if (have && (!changed || _sky_env_age < sky.light_interval)) {
        ++_sky_env_age;
        ctx.environment = _sky_env.get();
        ctx.sky_env_used = true;
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    try {
        if (!_sky_env) {
            _sky_env = allocate_environment(sky_env_width, sky_env_height);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the sky's environment not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return;
    }
    SDL_GPUCommandBuffer* commands = ctx.commands;
    // The clouds' noise first (a compute pass: not inside the panorama's).
    const bool draw_clouds = with_clouds && make_cloud_noise(commands, stats);
    SDL_GPUColorTargetInfo target{};
    target.texture = _sky_env->source.handle();
    target.load_op = SDL_GPU_LOADOP_DONT_CARE; // all of it is written
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.cycle = true;
    SDL_GPUGraphicsPipeline* p = fullscreen(_sky_env_shader.handle(), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    if (!p) {
        return;
    }
    if (SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        set_viewport(pass, sky_env_width, sky_env_height);
        SDL_BindGPUGraphicsPipeline(pass, p);
        SkyEnvUniforms u{};
        put(u.target, {static_cast<f32>(sky_env_width), static_cast<f32>(sky_env_height), 0.0f}, 0.0f);
        u.atmosphere = atmosphere;
        SDL_PushGPUFragmentUniformData(commands, 0, &u, sizeof(u));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        // The clouds over it, as the view sees them from the camera (without the fog: the panorama has none).
        SDL_GPUGraphicsPipeline* over =
            draw_clouds ? _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                .fragment = _clouds_env_shader.handle(),
                                                                .blend = GpuBlendMode::Premultiplied,
                                                                .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                                                .layout = GpuVertexLayout::None})
                        : nullptr;
        if (over) {
            make_cloud_params(ctx);
            CloudEnvUniforms cu{};
            put(cu.eye, scene.camera.position, 0.0f);
            put(cu.target, {static_cast<f32>(sky_env_width), static_cast<f32>(sky_env_height), 0.0f}, 0.0f);
            cu.clouds = ctx.cloud_params;
            cu.clouds.sun_light[3] = 0.0f;
            cu.atmosphere = ctx.cloud_atmosphere;
            const std::array<SDL_GPUTextureSamplerBinding, 3> noise{
                SDL_GPUTextureSamplerBinding{_cloud_shape.handle(), _cloud_sampler},
                SDL_GPUTextureSamplerBinding{_cloud_detail.handle(), _cloud_sampler},
                SDL_GPUTextureSamplerBinding{cloud_weather(ctx.scene), _cloud_sampler}};
            SDL_BindGPUGraphicsPipeline(pass, over);
            SDL_BindGPUFragmentSamplers(pass, 0, noise.data(), static_cast<u32>(noise.size()));
            SDL_PushGPUFragmentUniformData(commands, 0, &cu, sizeof(cu));
            SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            stats.clouds_in_sky_light = true;
        }
        SDL_EndGPURenderPass(pass);
    }
    SDL_GenerateMipmapsForGPUTexture(commands, _sky_env->source.handle());
    filter_environment(commands, *_sky_env);
    _sky_key = key;
    _sky_env_clouds = cloud_key;
    _sky_env_weather = weather;
    _sky_env_age = 0;
    ++_sky_env_generations;
    stats.sky_env_generations = _sky_env_generations;
    stats.sky_env_regenerated = true;
    stats.sky_env_cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started).count();
    ctx.environment = _sky_env.get();
    ctx.sky_env_used = true;
}

// The sky triangle into `pass`, which is at the scene's viewport: mode 0 the colour, 1 the colour and the velocity (the
// main pass of temporal anti-aliasing with no pre-pass), 2 the velocity alone (into the pre-pass's, over its depth).
void GpuRenderer3D::draw_sky(FrameCtx& ctx, SDL_GPURenderPass* pass, u32 mode) {
    const GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Sky3D& sky = scene.sky;
    SDL_GPUGraphicsPipeline* p =
        mode == 2 ? sky_velocity_pipeline(_ao_depth_format, ctx.glossy)
                  : sky_pipeline(ctx.taa ? hdr_format : view->_format, ctx.taa ? 1u : view->_samples, mode == 1);
    if (!p) {
        return;
    }
    const bool orthographic = scene.camera.projection == Projection3D::Orthographic;
    SkyUniforms u{};
    // Where each pixel looks: the jittered view-projection (the meshes are drawn with it, and the sky's samples must be
    // where theirs are, or the edge between them would crawl under temporal anti-aliasing), unprojected at the near
    // plane.
    std::memcpy(u.inverse_view_projection, ctx.drawn[0].inverse().m, sizeof(u.inverse_view_projection));
    std::memcpy(u.view_projection, ctx.view_projections[0].m, sizeof(u.view_projection));
    std::memcpy(u.prior_view_projection, (ctx.taa_reset || !ctx.taa ? ctx.view_projections : view->_taa_prior)[0].m,
                sizeof(u.prior_view_projection));
    const bool panorama = sky.mode == SkyMode3D::Image && ctx.environment;
    put(u.target, {static_cast<f32>(view->extent().x), static_cast<f32>(view->extent().y), panorama ? 1.0f : 0.0f},
        orthographic ? 1.0f : 0.0f);
    put(u.camera, scene.camera.position, 1.0f);
    put(u.forward, scene.camera.forward(), 0.0f);
    constexpr f32 degrees_to_radians = 3.14159265f / 180.0f;
    put(u.disc,
        {std::max(sky.sun_size, 0.01f) * 0.5f * degrees_to_radians,
         std::max(sky.moon_size, 0.01f) * 0.5f * degrees_to_radians, sky.sun_disc},
        sky.stars ? sky.star_brightness : 0.0f);
    const bool moon = sky.moon && sky.moon_light > 0.0f;
    put_color(u.moon_color, sky.moon_color * (sky.moon_light * moon_disc_gain), moon ? 1.0f : 0.0f);
    fill_atmosphere(u.atmosphere, sky, scene.lights.sun.direction);
    if (ctx.fog) {
        fill_fog(u.fog, ctx.fog_look, sky, orthographic);
        u.fog.view[2] = ctx.fog_sun || ctx.fog_volume_sun ? 1.0f : 0.0f;
    }
    if (mode != 2) {
        const SDL_GPUTextureSamplerBinding environment =
            ctx.environment && panorama
                ? SDL_GPUTextureSamplerBinding{ctx.environment->specular.handle(), _environment_sampler}
                : SDL_GPUTextureSamplerBinding{_owner->_white.handle(), _owner->_sampler_linear};
        SDL_BindGPUGraphicsPipeline(pass, p);
        SDL_BindGPUFragmentSamplers(pass, 0, &environment, 1);
        SDL_PushGPUFragmentUniformData(ctx.commands, 1, &u, sizeof(u));
    } else {
        SDL_BindGPUGraphicsPipeline(pass, p);
        SDL_PushGPUFragmentUniformData(ctx.commands, 0, &u, sizeof(u));
    }
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
}

bool GpuRenderer3D::fog_sun(SDL_GPUCommandBuffer* commands, GpuView3D& view, FrameCtx& ctx, RenderDebugStats3D& stats) {
    if (!_fog_sun_pipeline || !_fog_sun_apply_shader || !ctx.shadows || !view._ao_depth || !_point_sampler) {
        return false;
    }
    const u32 hw = std::max(1u, (static_cast<u32>(view._size.x) + 1) / 2),
              hh = std::max(1u, (static_cast<u32>(view._size.y) + 1) / 2);
    try {
        if (!view._fog_sun || view._fog_sun.width() != hw || view._fog_sun.height() != hh) {
            view._fog_sun =
                _device->create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the fog's sunlit share could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view._fog_sun = {};
        return false;
    }
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    const Camera3D& camera = scene.camera;
    FogSunUniforms u{};
    std::memcpy(u.to_world, camera.view().inverse().m, sizeof(u.to_world));
    // The inverse of the projection the pre-pass drew with, as gtao.comp reads it.
    const Mat4f inverse = ctx.main_projection.inverse();
    const f32 xy[4] = {inverse.at(0, 0), inverse.at(1, 1), inverse.at(0, 3), inverse.at(1, 3)};
    const f32 zw[4] = {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)};
    std::memcpy(u.unproject_xy, xy, sizeof(xy));
    std::memcpy(u.unproject_zw, zw, sizeof(zw));
    put(u.sizes, {static_cast<f32>(hw), static_cast<f32>(hh), static_cast<f32>(view._ao_depth.width())},
        static_cast<f32>(view._ao_depth.height()));
    put(u.eye, camera.position, 0.0f);
    put(u.forward, camera.forward(), std::clamp(lights.sun_shadow_strength, 0.0f, 1.0f));
    fill_fog(u.fog, scene.fog, scene.sky, false);
    // The cascades as the main pass has them; one map is cascade 0 over the whole area.
    u32 count = 1;
    f32 reach = lights.shadow_distance > 0.0f ? lights.shadow_distance : 100.0f;
    if (ctx.cascades > 1) {
        count = ctx.cascades;
        for (u32 k = 0; k < count; ++k) {
            const ShadowCascade3D& c = ctx.plan.cascade[k];
            std::memcpy(u.shadow_matrix + 16 * k, c.view_projection.m, 16 * sizeof(f32));
            u.cascade_end[k] = c.slice_far;
            u.cascade_bias[k] = std::max(lights.shadow_bias, 0.0f) * c.texel_world / c.depth_range;
        }
        reach = ctx.plan.cascade[count - 1].slice_far;
    } else {
        std::memcpy(u.shadow_matrix, ctx.light_vp.m, 16 * sizeof(f32));
        u.cascade_bias[0] = std::max(lights.shadow_bias, 0.0f) * ctx.texel_world / ctx.depth_range;
    }
    // Each frame's walk offset by the golden ratio under temporal anti-aliasing (which averages them), else fixed.
    const f32 offset = ctx.temporal ? std::fmod(static_cast<f32>(view._taa_frame) * 0.618034f, 1.0f) : 0.0f;
    put(u.shadow, {static_cast<f32>(count), reach, offset}, static_cast<f32>(fog_sun_steps));
    put(u.sun, normalize(lights.sun.direction), 0.0f);
    put_color(u.sun_light, lights.sun.color, 0.0f);
    if (ctx.cloud_map) {
        std::memcpy(u.cloud_map, ctx.cloud_map_at, sizeof(u.cloud_map));
        std::memcpy(u.cloud_toward, ctx.cloud_toward, sizeof(u.cloud_toward));
    }
    ctx.fog_sun_uniforms = u;
    const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_sun.handle(), .cycle = true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    const std::array<SDL_GPUTextureSamplerBinding, 3> samplers{
        SDL_GPUTextureSamplerBinding{view._ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{_shadow_map.handle(), _compare_sampler},
        SDL_GPUTextureSamplerBinding{ctx.cloud_map ? view._cloud_shadow.handle() : _owner->_white.handle(),
                                     _owner->_sampler_linear}};
    SDL_BindGPUComputePipeline(pass, _fog_sun_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), static_cast<u32>(samplers.size()));
    SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (hw + 7) / 8, (hh + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    stats.fog_sun_shadowed = true;
    return true;
}

void GpuRenderer3D::fog_sun_apply(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    // The picture the main pass drew (a float one: see fog_sun's caller), resolved from its samples.
    SDL_GPUTexture* picture = view->_hdr ? view->_scene.handle() : ctx.taa ? view->_taa_in.handle() : nullptr;
    SDL_GPUGraphicsPipeline* p = fullscreen_additive(_fog_sun_apply_shader.handle(), hdr_format);
    if (!picture || !p) {
        return;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = picture;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(ctx.commands, &target, 1, nullptr);
    if (!pass) {
        return;
    }
    set_viewport(pass, view->_size.x, view->_size.y);
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_fog_sun.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_sun_uniforms, sizeof(ctx.fog_sun_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

bool GpuRenderer3D::fog_sun_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                  SDL_GPUTextureFormat format, u32 samples) {
    SDL_GPUGraphicsPipeline* p = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                       .fragment = _fog_sun_apply_shader.handle(),
                                                                       .blend = GpuBlendMode::PremultipliedAdditive,
                                                                       .format = format,
                                                                       .layout = GpuVertexLayout::None,
                                                                       .depth_stencil = depth_format,
                                                                       .samples = sample_count(samples)});
    if (!p)
        return false;
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{ctx.view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{ctx.view->_fog_sun.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_sun_uniforms, sizeof(ctx.fog_sun_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    return true;
}

bool GpuRenderer3D::fog_volume(SDL_GPUCommandBuffer* commands, GpuView3D& view, FrameCtx& ctx,
                               RenderDebugStats3D& stats) {
    if (!_fog_volume_pipeline || !_fog_volume_integrate_pipeline || !_fog_volume_apply_shader || !view._ao_depth ||
        !_point_sampler) {
        return false;
    }
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    const VolumetricFog3D& settings = scene.fog.volumetric;
    // The local maps the main pass reads (none: every light is unshadowed in the fog as it is on surfaces).
    const GpuTexture* local_maps = ctx.local_depth                                             ? ctx.local_depth
                                   : ctx.lights_variant && _local_map && !_local_views.empty() ? &_local_map
                                                                                               : nullptr;
    // The lights the frame chose (those whose reach meets the view), as the light grid has them, their colour times the
    // fog's intensity and their own `volumetric`.
    const f32 intensity = std::max(settings.intensity, 0.0f);
    std::vector<GridLight> list;
    list.reserve(ctx.chosen.size() + ctx.spots.size() + u32(ctx.lu.local[1]) + view._fog_lamp_count);
    for (std::size_t j = 0; j < ctx.chosen.size(); ++j) {
        const PointLightSource3D& l = *ctx.chosen[j].second;
        const f32 k = intensity * std::max(l.volumetric, 0.0f);
        if (k <= 0.0f) {
            continue;
        }
        GridLight g{};
        put(g.at, l.position, l.radius);
        const f32 size = std::max(l.size, 0.01f);
        put_color(g.colour, {l.color.r * k, l.color.g * k, l.color.b * k}, size * size);
        put(g.axis, {}, -2.0f);
        const f32 layer = local_maps && j < ctx.point_layers.size() ? ctx.point_layers[j] : -1.0f;
        put(g.cone, {0.0f, layer, 0.0f}, 0.0f);
        list.push_back(g);
    }
    for (std::size_t s = 0; s < ctx.spots.size(); ++s) {
        const SpotLightSource3D& l = lights.spots[ctx.spots[s]];
        const f32 k = intensity * std::max(l.volumetric, 0.0f);
        if (k <= 0.0f) {
            continue;
        }
        const SpotCone3D cone = spot_cone(l);
        GridLight g{};
        put(g.at, l.position, l.radius);
        const f32 size = std::max(l.size, 0.01f);
        put_color(g.colour, {l.color.r * k, l.color.g * k, l.color.b * k}, size * size);
        put(g.axis, cone.axis, cone.cos_outer);
        const f32 layer = local_maps && s < ctx.spot_layers.size() ? ctx.spot_layers[s] : -1.0f;
        put(g.cone, {cone.scale, layer, 0.0f}, 0.0f);
        list.push_back(g);
    }
    const u32 first_image = static_cast<u32>(list.size());
    std::array<u64, max_spot_lights> sources{};
    decltype(view._fog_lamp_shadows) shadows{};
    for (u32 i = 0; i < u32(ctx.lu.local[1]); ++i) {
        const f32 k = intensity * std::max(ctx.portal_volumetric[i], 0.f);
        if (k <= 0)
            continue;
        sources[list.size() - first_image] = ctx.portal_lamp_keys[i];
        GridLight g = ctx.lu.portal_lamp(i);
        for (int c = 0; c < 3; ++c)
            g.colour[c] *= k;
        if (!local_maps)
            g.cone[1] = -1;
        // Fog has no use for the point/spot flag of a projected lamp. Tell
        // the volume when either half of its map changed since this view's
        // last render. Other views may have used the slot in between.
        g.cone[3] = 0;
        if (g.cone[1] >= 0 && ctx.lu.local[1] > 1 && settings.history > 0) {
            const u32 slot = u32(g.cone[1]);
            const u32 first = portal_lamp_cache + 2 * slot;
            shadows[slot] = {_local_cache[first].revision, _local_cache[first + 1].revision};
            if (shadows[slot] != view._fog_lamp_shadows[slot])
                g.cone[3] = fog_changed_ratio;
        }
        list.push_back(g);
    }
    // The sun and the fill light (VolumetricFog3D::sun_and_moon), scattered as the main pass's fog scatters the sun.
    const Fog3D& fog = scene.fog;
    const auto shines = [](const DirectionalLight3D& l) {
        return l.color.r + l.color.g + l.color.b > 0.0f && length_squared(l.direction) > 0.0f;
    };
    const bool directional = settings.sun_and_moon && fog.sun_scatter > 0.0f;
    const bool sun = directional && shines(lights.sun);
    const bool fill = directional && shines(lights.fill);
    if (list.empty() && !sun && !fill) {
        // Nothing lights the air: nothing to add, and no history to keep (a light coming back starts afresh).
        view._fog_volume_valid = false;
        return false;
    }

    // The volume's shape: tiles of the view by slices of its depth.
    const u32 tile = settings.tile != 0
                         ? std::clamp(settings.tile, 4u, 64u)
                         : std::max(8u, static_cast<u32>(std::lround(static_cast<f32>(view._size.y) / 90.0f)));
    const std::array<u32, 3> cells{(static_cast<u32>(std::max(view._size.x, 1)) + tile - 1) / tile,
                                   (static_cast<u32>(std::max(view._size.y, 1)) + tile - 1) / tile,
                                   std::clamp(settings.slices, 8u, 256u)};
    const f32 depth = std::max(settings.distance, 0.01f);
    try {
        if (!view._fog_volume_sum || view._fog_volume_cells != cells) {
            constexpr SDL_GPUTextureUsageFlags usage =
                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            for (GpuTexture& t : view._fog_volume) {
                t = _device->create_volume(cells[0], cells[1], cells[2], SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                           usage);
            }
            view._fog_volume_sum =
                _device->create_volume(cells[0], cells[1], cells[2], SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
            for (GpuTexture& t : view._fog_volume_reach) {
                t = _device->create_target(cells[0], cells[1], SDL_GPU_TEXTUREFORMAT_R32_FLOAT, usage);
            }
            view._fog_volume_cells = cells;
            view._fog_volume_valid = false;
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the volume of the lights' light in the fog could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view._fog_volume = {};
        view._fog_volume_sum = {};
        view._fog_volume_reach = {};
        view._fog_volume_cells = {};
        view._fog_volume_valid = false;
        return false;
    }

    // The view's rays at view depth 1, from the camera's matrices without the jitter of temporal anti-aliasing.
    const Camera3D& camera = scene.camera;
    const Vec3f eye = camera.position, forward = camera.forward();
    const Mat4f view_projection = camera.view_projection(ctx.aspect);
    const Mat4f to_world = view_projection.inverse();
    const auto ray = [&](f32 x, f32 y) {
        const Vec4f p = to_world * Vec4f{x, y, 0.5f, 1.0f};
        const Vec3f r = Vec3f{p.x / p.w, p.y / p.w, p.z / p.w} - eye;
        return r * (1.0f / dot(r, forward));
    };
    const Vec3f ray00 = ray(-1.0f, 1.0f), ray_x = ray(1.0f, 1.0f) - ray00, ray_y = ray(-1.0f, -1.0f) - ray00;

    // The history is the last frame's volume when it was made in the same shape and depth (and not reset since), from
    // about the same place: a camera that jumped more than a twentieth of the volume's depth or turned more than 30
    // degrees in a frame is a cut (a picture's camera put somewhere new) whose last volume would smear light from
    // elsewhere over the first frames.
    const f32 history = std::clamp(settings.history, 0.0f, 0.98f);
    const bool cut =
        length(eye - view._fog_volume_eye) > 0.05f * depth || dot(forward, view._fog_volume_forward) < 0.866f;
    const bool previous = view._fog_volume_valid && view._fog_volume_depth == depth && history > 0.0f && !cut;
    // Each frame's points moved within their cells by an R2 sequence in three dimensions (the history averages them);
    // without a history, the cells' middles.
    const f32 n = static_cast<f32>(view._fog_volume_frame++ % 4096u);
    const Vec3f jitter =
        history > 0.0f ? Vec3f{std::fmod(0.5f + n * 0.8191725134f, 1.0f), std::fmod(0.5f + n * 0.6710436067f, 1.0f),
                               std::fmod(0.5f + n * 0.5497004779f, 1.0f)}
                       : Vec3f{0.5f, 0.5f, 0.5f};
    FogVolumeUniforms u{};
    const u32 lit_by = static_cast<u32>(list.size());
    const u32 lamp_count = lit_by - first_image;
    // Match images individually, even for two lamps sharing an opening. Consume
    // each match once so adding or removing an identical lamp still registers.
    std::array<u64, max_spot_lights> keys{};
    std::array<bool, max_spot_lights> matched{};
    for (u32 i = 0; i < lamp_count; ++i) {
        auto& image = list[first_image + i];
        const auto& link = ctx.portal_sun.links[u32(image.cone[2]) - 1];
        keys[i] = hash_bytes(&link, sizeof(link), portal_lamp_image_hash(image));
        if (!previous)
            continue;
        u32 j = 0;
        while (j < view._fog_lamp_count && (matched[j] || view._fog_lamps[j].key != keys[i]))
            ++j;
        if (j < view._fog_lamp_count) {
            matched[j] = true;
            continue;
        }
        // Two lamps can exchange positions. Prefer this source's own motion,
        // falling back to the nearest position if it has no previous image.
        const f32 radius = image.at[3];
        f32 motion2 = radius * radius;
        for (u32 k = 0; k < view._fog_lamp_count; ++k) {
            const auto& old = view._fog_lamps[k].image;
            const Vec3f delta{old.at[0] - image.at[0], old.at[1] - image.at[1], old.at[2] - image.at[2]};
            if (view._fog_lamps[k].source == sources[i]) {
                // A spot's falloff can sweep past a cell even when the axis
                // barely moves near a reversal. Start shortening history at
                // a third of the translation threshold. Points have no axis.
                const Vec3f turn{old.axis[0] - image.axis[0], old.axis[1] - image.axis[1], old.axis[2] - image.axis[2]};
                constexpr f32 turn_scale = 3.f;
                motion2 =
                    std::max(length_squared(delta), turn_scale * turn_scale * radius * radius * length_squared(turn));
                break;
            }
            motion2 = std::min(motion2, length_squared(delta));
        }
        // Ramp up from 0.1% to 0.5% of the range so tiny shifts don't amplify jitter.
        const f32 t = std::clamp((std::sqrt(motion2) / radius - .001f) / .004f, 0.f, 1.f);
        image.cone[3] = std::lerp(fog_changed_ratio, .98f, t * t * (3 - 2 * t));
    }
    // Old images are only for rejecting history. Keep them out of the light grid.
    if (previous) {
        for (u32 j = 0; j < view._fog_lamp_count; ++j)
            if (!matched[j])
                list.push_back(view._fog_lamps[j].image);
        u.portal_sun[1] = f32(list.size() - lit_by);
    }
    u.portal_sun[0] = f32(ctx.portal_sun.count);
    std::copy_n(ctx.portal_sun.lights.data(), ctx.portal_sun.count, u.portal);
    put(u.eye, eye, depth);
    put(u.forward, forward, static_cast<f32>(lit_by));
    put(u.ray00, ray00, 0.0f);
    put(u.ray_x, ray_x, 0.0f);
    put(u.ray_y, ray_y, 0.0f);
    put(u.size, {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(cells[2])},
        previous ? history : 0.0f);
    put(u.jitter, jitter, std::clamp(settings.anisotropy, -0.9f, 0.9f));
    std::memcpy(u.previous, view._fog_volume_previous.m, sizeof(u.previous));
    // (w: 1 lights every cell: RenderDebugOptions3D::fog_volume_cull off.)
    put(u.previous_eye, view._fog_volume_eye, scene.debug.fog_volume_cull ? 0.0f : 1.0f);
    put(u.previous_forward, view._fog_volume_forward, previous ? 1.0f : 0.0f);
    fill_fog(u.fog, scene.fog, scene.sky, false);
    if (sun) {
        put(u.sun, normalize(lights.sun.direction),
            ctx.shadows ? std::clamp(lights.sun_shadow_strength, 0.0f, 1.0f) : 0.0f);
        put_color(u.sun_light, lights.sun.color, 0.0f);
    }
    if (fill) {
        put(u.fill, normalize(lights.fill.direction), 0.0f);
        put_color(u.fill_light, lights.fill.color, 0.0f);
    }
    // The sun's cascades as the main pass has them (one map: cascade 0 over the whole area), as fog_sun reads them.
    if (sun && ctx.shadows) {
        u32 count = 1;
        f32 reach = lights.shadow_distance > 0.0f ? lights.shadow_distance : 100.0f;
        if (ctx.cascades > 1) {
            count = ctx.cascades;
            for (u32 k = 0; k < count; ++k) {
                const ShadowCascade3D& c = ctx.plan.cascade[k];
                std::memcpy(u.sun_matrix + 16 * k, c.view_projection.m, 16 * sizeof(f32));
                u.sun_end[k] = c.slice_far;
                u.sun_bias[k] = std::max(lights.shadow_bias, 0.0f) * c.texel_world / c.depth_range;
            }
            reach = ctx.plan.cascade[count - 1].slice_far;
        } else {
            std::memcpy(u.sun_matrix, ctx.light_vp.m, 16 * sizeof(f32));
            u.sun_bias[0] = std::max(lights.shadow_bias, 0.0f) * ctx.texel_world / ctx.depth_range;
        }
        put(u.sun_shadow, {static_cast<f32>(count), reach, 0.0f}, 0.0f);
    }
    if (sun && ctx.cloud_map) {
        std::memcpy(u.cloud_map, ctx.cloud_map_at, sizeof(u.cloud_map));
        std::memcpy(u.cloud_toward, ctx.cloud_toward, sizeof(u.cloud_toward));
    }
    // The local and moon blocks as the main pass's (the moon's cascades only where its map was made).
    const bool moon_map = fill && ctx.moon_cascades > 0 && _moon_map;
    LocalLightUniforms locals_block = ctx.lu;
    if (!moon_map) {
        locals_block.counts[1] = 0.0f;
    }

    if (list.empty()) {
        list.push_back(GridLight{}); // (bound, never read: the count is 0)
    }
    const u32 light_bytes = static_cast<u32>(list.size() * sizeof(GridLight));
    ensure_buffer(_fog_lights, light_bytes, 64 * sizeof(GridLight), SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
    _device->upload_storage_buffer(_fog_lights->handle(), 0, light_bytes, list.data(), /*cycle=*/true);

    // How deep each column's cells are lit: its tile's farthest surface (the pre-pass's depth), then the farthest of
    // its 3 x 3 neighbourhood (the adding pass reads a column's sums bilinearly with its neighbours').
    {
        const Mat4f inverse = ctx.main_projection.inverse();
        FogReachUniforms ru{};
        const f32 zw[4] = {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)};
        std::memcpy(ru.unproject_zw, zw, sizeof(zw));
        put(ru.sizes,
            {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(view._ao_depth.width())},
            static_cast<f32>(view._ao_depth.height()));
        for (u32 step = 0; step < 2; ++step) {
            put(ru.tile,
                {static_cast<f32>(view._ao_depth.width()) / static_cast<f32>(cells[0]),
                 static_cast<f32>(view._ao_depth.height()) / static_cast<f32>(cells[1]), static_cast<f32>(step)},
                0.0f);
            const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_volume_reach[step].handle(),
                                                            .cycle = true};
            SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
            if (!pass) {
                return false;
            }
            const SDL_GPUTextureSamplerBinding in{
                step == 0 ? view._ao_depth.handle() : view._fog_volume_reach[0].handle(), _point_sampler};
            SDL_BindGPUComputePipeline(pass, _fog_volume_depth_pipeline);
            SDL_BindGPUComputeSamplers(pass, 0, &in, 1);
            SDL_PushGPUComputeUniformData(commands, 0, &ru, sizeof(ru));
            SDL_DispatchGPUCompute(pass, (cells[0] + 7) / 8, (cells[1] + 7) / 8, 1);
            SDL_EndGPUComputePass(pass);
        }
    }

    const u32 written = view._fog_volume_written ^ 1u;
    {
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_volume[written].handle(), .cycle = true};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            return false;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 6> samplers{
            SDL_GPUTextureSamplerBinding{local_maps ? local_maps->handle() : _no_shadow.handle(), _compare_sampler},
            SDL_GPUTextureSamplerBinding{view._fog_volume[view._fog_volume_written].handle(), _owner->_sampler_linear},
            SDL_GPUTextureSamplerBinding{sun && ctx.shadows ? _shadow_map.handle() : _no_shadow.handle(),
                                         _compare_sampler},
            SDL_GPUTextureSamplerBinding{moon_map ? _moon_map.handle() : _no_shadow.handle(), _compare_sampler},
            SDL_GPUTextureSamplerBinding{view._fog_volume_reach[1].handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{ctx.cloud_map ? view._cloud_shadow.handle() : _owner->_white.handle(),
                                         _owner->_sampler_linear}};
        SDL_GPUBuffer* buffer = _fog_lights->handle();
        SDL_BindGPUComputePipeline(pass, _fog_volume_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), static_cast<u32>(samplers.size()));
        SDL_BindGPUComputeStorageBuffers(pass, 0, &buffer, 1);
        SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
        SDL_PushGPUComputeUniformData(commands, 1, &locals_block, sizeof(locals_block));
        SDL_DispatchGPUCompute(pass, (cells[0] + 3) / 4, (cells[1] + 3) / 4, (cells[2] + 3) / 4);
        SDL_EndGPUComputePass(pass);
    }
    {
        FogIntegrateUniforms iu{};
        put(iu.eye, eye, depth);
        put(iu.ray00, ray00, 0.0f);
        put(iu.ray_x, ray_x, 0.0f);
        put(iu.ray_y, ray_y, 0.0f);
        put(iu.size, {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(cells[2])},
            1.0f - std::clamp(scene.fog.max_opacity, 0.0f, 1.0f));
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_volume_sum.handle(), .cycle = true};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            return false;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 2> lit{
            SDL_GPUTextureSamplerBinding{view._fog_volume[written].handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._fog_volume_reach[1].handle(), _point_sampler}};
        SDL_BindGPUComputePipeline(pass, _fog_volume_integrate_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, lit.data(), static_cast<u32>(lit.size()));
        SDL_PushGPUComputeUniformData(commands, 0, &iu, sizeof(iu));
        SDL_DispatchGPUCompute(pass, (cells[0] + 7) / 8, (cells[1] + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    view._fog_volume_written = written;
    view._fog_lamp_count = lamp_count;
    for (u32 i = 0; i < lamp_count; ++i)
        view._fog_lamps[i] = {keys[i], sources[i], list[first_image + i]};
    view._fog_lamp_shadows = shadows;
    view._fog_volume_valid = true;
    view._fog_volume_previous = view_projection;
    view._fog_volume_eye = eye;
    view._fog_volume_forward = forward;
    view._fog_volume_depth = depth;

    // What fog_volume_apply reads the sums with: the pre-pass's depth (as it was drawn: jittered) to view depth.
    FogVolumeApplyUniforms& a = ctx.fog_volume_uniforms;
    a = {};
    std::memcpy(a.to_world, camera.view().inverse().m, sizeof(a.to_world));
    const Mat4f inverse = ctx.main_projection.inverse();
    const f32 xy[4] = {inverse.at(0, 0), inverse.at(1, 1), inverse.at(0, 3), inverse.at(1, 3)};
    const f32 zw[4] = {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)};
    std::memcpy(a.unproject_xy, xy, sizeof(xy));
    std::memcpy(a.unproject_zw, zw, sizeof(zw));
    put(a.sizes,
        {static_cast<f32>(view._size.x), static_cast<f32>(view._size.y), static_cast<f32>(view._ao_depth.width())},
        static_cast<f32>(view._ao_depth.height()));
    put(a.forward, forward, depth);
    put(a.cells, {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(cells[2])},
        sun ? 1.0f : 0.0f);
    put(a.eye, eye, 0.0f);
    if (sun) {
        put(a.sun, normalize(lights.sun.direction), 0.0f);
        put_color(a.sun_light, lights.sun.color, 0.0f);
    }
    fill_fog(a.fog, scene.fog, scene.sky, false);
    ctx.fog_volume_sun = sun;
    stats.fog_volume = true;
    stats.fog_volume_lights = lit_by;
    stats.fog_volume_cells = cells[0] * cells[1] * cells[2];
    return true;
}

bool GpuRenderer3D::fog_volume_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                     SDL_GPUTextureFormat format, u32 samples) {
    GpuView3D* view = ctx.view;
    SDL_GPUGraphicsPipeline* p = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                       .fragment = _fog_volume_apply_shader.handle(),
                                                                       .blend = GpuBlendMode::PremultipliedAdditive,
                                                                       .format = format,
                                                                       .layout = GpuVertexLayout::None,
                                                                       .depth_stencil = depth_format,
                                                                       .samples = sample_count(samples)});
    if (!p) {
        return false;
    }
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_fog_volume_sum.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_volume_uniforms, sizeof(ctx.fog_volume_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    return true;
}

void GpuRenderer3D::fog_volume_apply(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    // The picture the main pass drew (a float one: see fog_volume's caller), resolved from its samples.
    SDL_GPUTexture* picture = view->_hdr ? view->_scene.handle() : ctx.taa ? view->_taa_in.handle() : nullptr;
    SDL_GPUGraphicsPipeline* p = fullscreen_additive(_fog_volume_apply_shader.handle(), hdr_format);
    if (!picture || !p) {
        return;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = picture;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(ctx.commands, &target, 1, nullptr);
    if (!pass) {
        return;
    }
    set_viewport(pass, view->_size.x, view->_size.y);
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_fog_volume_sum.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_volume_uniforms, sizeof(ctx.fog_volume_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

void GpuRenderer3D::make_cloud_params(FrameCtx& ctx) {
    if (ctx.cloud_params_made) {
        return;
    }
    ctx.cloud_params_made = true;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    const f32 bottom = std::min(c.bottom, c.top), top = std::max(c.bottom, c.top);
    const f32 radius = std::max(c.planet_radius, 1000.0f);
    // The light the clouds are lit by: the sun while it reaches the layer's top (under the procedural sky, at each
    // cloud's height through the air above it), else the fill light (the moon) when it shines.
    const Lights3D& lights = scene.lights;
    const auto shines = [](const DirectionalLight3D& l) {
        return l.color.r + l.color.g + l.color.b > 0.0f && length_squared(l.direction) > 0.0f;
    };
    const bool atmosphere = scene.sky.enabled && scene.sky.mode == SkyMode3D::Procedural;
    const Vec3f sun = length_squared(lights.sun.direction) > 0.0f ? normalize(lights.sun.direction) : Vec3f{0, 1, 0};
    const bool sun_lights =
        atmosphere ? sun.y + std::sqrt(2.0f * std::max(top, 0.0f) / radius) > -0.01f : shines(lights.sun);
    const bool by_sun = sun_lights || !shines(lights.fill);
    const Vec3f toward = by_sun ? sun : normalize(lights.fill.direction);
    const LinearRgb light_color = by_sun ? lights.sun.color : lights.fill.color;
    LinearRgb above = lights.ambient,
              below = lights.ground_ambient.enabled ? lights.ground_ambient.color : lights.ambient;
    if (atmosphere) {
        _cloud_ambient.update(scene.sky, sun);
        above = _cloud_ambient.ambient;
        below = _cloud_ambient.ground;
    }

    CloudParamUniforms& k = ctx.cloud_params;
    put(k.layer, {bottom, top, 0.5f / radius}, std::max(c.distance, 0.0f));
    put(k.scales,
        {1.0f / std::max(c.shape_scale, 1.0f), 1.0f / std::max(c.detail_scale, 1.0f),
         1.0f / std::max(c.weather_scale, 1.0f)},
        std::clamp(c.erosion, 0.0f, 1.0f));
    put(k.cover, {std::clamp(c.coverage, 0.0f, 1.0f), std::clamp(c.kind, 0.0f, 1.0f), c.density},
        static_cast<f32>(std::clamp(c.steps, 16u, 256u)));
    const f32 time = scene.time;
    put(k.shape_offset, c.wind * -time, static_cast<f32>(std::clamp(c.light_steps, 2u, 16u)));
    put(k.detail_offset, c.wind * (-1.4f * time), std::max(c.ambient, 0.0f));
    k.phase[0] = std::clamp(c.forward, -0.95f, 0.95f);
    k.phase[1] = std::clamp(c.backward, -0.95f, 0.95f);
    k.phase[2] = std::clamp(c.backward_share, 0.0f, 1.0f);
    k.phase[3] = std::clamp(c.multiple_scattering, 0.0f, 0.95f);
    put(k.light, toward, by_sun && atmosphere ? 1.0f : 0.0f);
    put_color(k.light_color, light_color, top - bottom);
    put_color(k.ambient_top, above, 0.0f);
    put_color(k.ambient_bottom, below, atmosphere ? 1.0f : 0.0f);
    put_color(k.sun_light, lights.sun.color, ctx.fog ? 1.0f : 0.0f);
    fill_atmosphere(ctx.cloud_atmosphere, scene.sky, sun);
}

SDL_GPUTexture* GpuRenderer3D::cloud_weather(const Scene3D& scene) const {
    const auto* map = dynamic_cast<const GpuTextureBackend*>(scene.clouds.weather_map.backend().get());
    return map && map->texture() ? map->texture().handle() : _cloud_weather.handle();
}

bool GpuRenderer3D::make_cloud_noise(SDL_GPUCommandBuffer* commands, RenderDebugStats3D& stats) {
    if (_cloud_shape && _cloud_detail && _cloud_weather) {
        return true;
    }
    using cloud_model::Noise;
    constexpr SDL_GPUTextureUsageFlags usage =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    try {
        _cloud_shape = _device->create_volume(cloud_model::shape_size, cloud_model::shape_size, cloud_model::shape_size,
                                              format, usage);
        _cloud_detail = _device->create_volume(cloud_model::detail_size, cloud_model::detail_size,
                                               cloud_model::detail_size, format, usage);
        _cloud_weather = _device->create_target(cloud_model::weather_size, cloud_model::weather_size, format, usage);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' noise could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        _cloud_shape = {};
        _cloud_detail = {};
        _cloud_weather = {};
        return false;
    }
    const std::array<std::pair<const GpuTexture*, Noise>, 2> made{
        {{&_cloud_shape, Noise::Shape}, {&_cloud_detail, Noise::Detail}}};
    for (const auto& [texture, noise] : made) {
        const u32 size = noise == Noise::Shape ? cloud_model::shape_size : cloud_model::detail_size;
        const u32 deep = size;
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = texture->handle(), .cycle = false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            _cloud_shape = {};
            return false;
        }
        const std::array<u32, 4> u{static_cast<u32>(noise), size, deep, 0u};
        SDL_BindGPUComputePipeline(pass, _cloud_noise_pipeline);
        SDL_PushGPUComputeUniformData(commands, 0, u.data(), sizeof(u));
        SDL_DispatchGPUCompute(pass, (size + 3) / 4, (size + 3) / 4, (deep + 3) / 4);
        SDL_EndGPUComputePass(pass);
    }
    // The default coverage map, a plane of noise (cloud_weather.comp).
    {
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = _cloud_weather.handle(), .cycle = false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            _cloud_shape = {};
            return false;
        }
        const std::array<u32, 4> u{cloud_model::weather_size, 0u, 0u, 0u};
        SDL_BindGPUComputePipeline(pass, _cloud_weather_pipeline);
        SDL_PushGPUComputeUniformData(commands, 0, u.data(), sizeof(u));
        SDL_DispatchGPUCompute(pass, (cloud_model::weather_size + 7) / 8, (cloud_model::weather_size + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    stats.clouds_noise_made = true;
    return true;
}

bool GpuRenderer3D::clouds(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    RenderDebugStats3D& stats = ctx.stats;
    const Camera3D& camera = scene.camera;
    const bool wanted = !ctx.surface_only && clouds_possible(c, camera);
    if (!wanted || !_clouds_trace_pipeline || !_clouds_apply_shader) {
        if (wanted) {
            warn_once(_clouds_warned, "3D: volumetric clouds asked for, but this device cannot draw them: not drawn");
        }
        if (view->_clouds_raw) {
            view->_clouds_raw = {};
            view->_clouds_raw_distance = {};
            view->_clouds = {};
            view->_clouds_distance = {};
        }
        view->_cloud_shadow = {};
        view->_cloud_screen = {};
        view->_clouds_valid = false;
        return false;
    }
    SDL_GPUCommandBuffer* commands = ctx.commands;
    if (!make_cloud_noise(commands, stats)) {
        return false;
    }
    // Their shadow, for the pre-pass's surfaces and the fog's sun (both in the pre-pass, after this).
    make_cloud_params(ctx);
    ctx.cloud_map = ctx.cloud_shadow_wanted && cloud_shadow_map(ctx, &ctx.cloud_params);
    if (!ctx.cloud_map) {
        view->_cloud_shadow = {};
        view->_cloud_screen = {};
    }
    return true;
}

bool GpuRenderer3D::clouds_trace(FrameCtx& ctx) {
    if (!ctx.clouds_ready) {
        return false;
    }
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    RenderDebugStats3D& stats = ctx.stats;
    const Camera3D& camera = scene.camera;
    SDL_GPUCommandBuffer* commands = ctx.commands;

    // The walk's size: Clouds3D::resolution of the main pass's.
    const Vec2i extent = view->extent();
    const f32 scale = std::clamp(c.resolution, 0.25f, 1.0f);
    const u32 w = static_cast<u32>(std::max(1L, std::lround(static_cast<f32>(extent.x) * scale)));
    const u32 h = static_cast<u32>(std::max(1L, std::lround(static_cast<f32>(extent.y) * scale)));
    try {
        if (!view->_clouds_raw || view->_clouds_raw.width() != w || view->_clouds_raw.height() != h) {
            constexpr SDL_GPUTextureUsageFlags usage =
                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            view->_clouds_raw = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
            view->_clouds_raw_distance = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, usage);
            for (u32 k = 0; k < 2; ++k) {
                view->_clouds[k] = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
                view->_clouds_distance[k] = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, usage);
            }
            view->_clouds_valid = false;
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' pictures could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view->_clouds_raw = {};
        view->_clouds_raw_distance = {};
        view->_clouds = {};
        view->_clouds_distance = {};
        view->_clouds_valid = false;
        return false;
    }

    // The rays, from the camera's matrices without the jitter of temporal anti-aliasing.
    const Vec3f eye = camera.position, forward = camera.forward();
    const Mat4f view_projection = camera.view_projection(ctx.aspect);
    const Mat4f to_world = view_projection.inverse();
    const f32 bottom = std::min(c.bottom, c.top);

    // The history: the last frame's blend when made at this size (and not reset since), from about the same place (a
    // jump of more than a twentieth of the way to the clouds, or a turn of more than 30 degrees, is a cut).
    const f32 history = std::clamp(c.history, 0.0f, 0.98f);
    const f32 to_clouds = std::max(std::abs(bottom - eye.y), 100.0f);
    const bool cut =
        length(eye - view->_clouds_eye) > 0.05f * to_clouds || dot(forward, view->_clouds_forward) < 0.866f;
    const bool previous = view->_clouds_valid && history > 0.0f && !cut;

    CloudTraceUniforms u{};
    std::memcpy(u.to_world, to_world.m, sizeof(u.to_world));
    put(u.eye, eye, static_cast<f32>(view->_clouds_frame++ % 4096u));
    const f32 orthographic = camera.projection == Projection3D::Orthographic ? 1.0f : 0.0f;
    put(u.size, {static_cast<f32>(w), static_cast<f32>(h), orthographic}, 0.0f);
    u.clouds = ctx.cloud_params;
    u.atmosphere = ctx.cloud_atmosphere;
    if (ctx.fog) {
        fill_fog(u.fog, scene.fog, scene.sky, false);
    }
    // Where the pre-pass drew, each ray stops at the farthest surface its texel covers (a mountain in the clouds, the
    // plane flying through them): the clouds in front of it, none past it.
    const bool depth = ctx.prepass_ran && view->_ao_depth && _point_sampler;
    if (depth) {
        const Unprojection unproject = unproject_coefficients(ctx.main_projection);
        std::memcpy(u.unproject_xy, unproject.xy, sizeof(unproject.xy));
        std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
        put(u.depth, {static_cast<f32>(extent.x), static_cast<f32>(extent.y), 1.0f}, 0.0f); // (the part of it drawn)
    }
    {
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 2> out{
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds_raw.handle(), .cycle = true},
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds_raw_distance.handle(), .cycle = true}};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, out.data(), 2, nullptr, 0);
        if (!pass) {
            return false;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 4> noise{
            SDL_GPUTextureSamplerBinding{_cloud_shape.handle(), _cloud_sampler},
            SDL_GPUTextureSamplerBinding{_cloud_detail.handle(), _cloud_sampler},
            SDL_GPUTextureSamplerBinding{cloud_weather(ctx.scene), _cloud_sampler},
            SDL_GPUTextureSamplerBinding{depth ? view->_ao_depth.handle() : _owner->_white.handle(),
                                         depth ? _point_sampler : _owner->_sampler_linear}};
        SDL_BindGPUComputePipeline(pass, _clouds_trace_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, noise.data(), static_cast<u32>(noise.size()));
        SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    const u32 written = view->_clouds_written ^ 1u;
    {
        CloudResolveUniforms r{};
        std::memcpy(r.to_world, to_world.m, sizeof(r.to_world));
        std::memcpy(r.previous, view->_clouds_previous.m, sizeof(r.previous));
        put(r.eye, eye, orthographic);
        put(r.size, {static_cast<f32>(w), static_cast<f32>(h), history}, previous ? 1.0f : 0.0f);
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 2> out{
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds[written].handle(), .cycle = true},
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds_distance[written].handle(), .cycle = true}};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, out.data(), 2, nullptr, 0);
        if (!pass) {
            return false;
        }
        SDL_GPUSampler* linear = _owner->_sampler_linear;
        const u32 last = view->_clouds_written;
        const std::array<SDL_GPUTextureSamplerBinding, 4> in{
            SDL_GPUTextureSamplerBinding{view->_clouds_raw.handle(), linear},
            SDL_GPUTextureSamplerBinding{view->_clouds_raw_distance.handle(), linear},
            SDL_GPUTextureSamplerBinding{view->_clouds[last].handle(), linear},
            SDL_GPUTextureSamplerBinding{view->_clouds_distance[last].handle(), linear}};
        SDL_BindGPUComputePipeline(pass, _clouds_resolve_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, in.data(), static_cast<u32>(in.size()));
        SDL_PushGPUComputeUniformData(commands, 0, &r, sizeof(r));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    view->_clouds_written = written;
    view->_clouds_valid = true;
    view->_clouds_previous = view_projection;
    view->_clouds_eye = eye;
    view->_clouds_forward = forward;

    // What clouds_apply draws them with: the main pass's (jittered) view-projection, as the meshes are drawn.
    CloudApplyUniforms& a = ctx.clouds_uniforms;
    a = {};
    std::memcpy(a.inverse_view_projection, ctx.drawn[0].inverse().m, sizeof(a.inverse_view_projection));
    std::memcpy(a.view_projection, ctx.drawn[0].m, sizeof(a.view_projection));
    put(a.eye, eye, 0.0f);
    const bool encode = !ctx.taa && view->_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM; // a gamma target
    put(a.target, {static_cast<f32>(extent.x), static_cast<f32>(extent.y), encode ? 1.0f : 0.0f}, orthographic);
    stats.clouds = true;
    stats.clouds_history = previous;
    stats.clouds_texels = w * h;
    stats.clouds_depth_bounded = depth;
    return true;
}

bool GpuRenderer3D::cloud_shadow_map(FrameCtx& ctx, const void* clouds_block) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    const u32 n = std::clamp(c.shadow_resolution, 64u, 2048u);
    try {
        if (!view->_cloud_shadow || view->_cloud_shadow.width() != n) {
            view->_cloud_shadow =
                _device->create_target(n, n, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' shadow map could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view->_cloud_shadow = {};
        return false;
    }
    // The square: on the plane at the layer's middle height, round where the camera's ray toward the sun crosses it
    // (so that what is near the camera is near its middle). The sun's height at least 0.05 for the walk (a sun lower
    // than three degrees lights the ground little).
    const f32 bottom = std::min(c.bottom, c.top), top = std::max(c.bottom, c.top);
    const f32 middle = 0.5f * (bottom + top);
    Vec3f toward = normalize(scene.lights.sun.direction);
    toward.y = std::max(toward.y, 0.05f);
    const Vec3f eye = scene.camera.position;
    const f32 along = (middle - eye.y) / toward.y;
    const f32 extent = std::max(c.shadow_extent, 100.0f);
    CloudShadowUniforms u{};
    put(u.map, {eye.x + toward.x * along, eye.z + toward.z * along, 1.0f / extent}, middle);
    put(u.toward, toward, static_cast<f32>(cloud_shadow_steps));
    put(u.size, {static_cast<f32>(n), 0.0f, 0.0f}, 0.0f);
    std::memcpy(&u.clouds, clouds_block, sizeof(u.clouds));
    std::memcpy(ctx.cloud_map_at, u.map, sizeof(u.map));
    put(ctx.cloud_toward, toward, std::clamp(c.shadow_strength, 0.0f, 1.0f));
    const SDL_GPUStorageTextureReadWriteBinding out{.texture = view->_cloud_shadow.handle(), .cycle = true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(ctx.commands, &out, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    const std::array<SDL_GPUTextureSamplerBinding, 3> noise{
        SDL_GPUTextureSamplerBinding{_cloud_shape.handle(), _cloud_sampler},
        SDL_GPUTextureSamplerBinding{_cloud_detail.handle(), _cloud_sampler},
        SDL_GPUTextureSamplerBinding{cloud_weather(ctx.scene), _cloud_sampler}};
    SDL_BindGPUComputePipeline(pass, _cloud_shadow_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, noise.data(), static_cast<u32>(noise.size()));
    SDL_PushGPUComputeUniformData(ctx.commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (n + 7) / 8, (n + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    ctx.stats.clouds_shadow_map = true;
    return true;
}

bool GpuRenderer3D::cloud_shadow_screen(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    if (!_cloud_screen_pipeline || !view->_ao_depth || !_point_sampler) {
        return false;
    }
    const u32 w = view->_ao_depth.width(), h = view->_ao_depth.height();
    try {
        if (!view->_cloud_screen || view->_cloud_screen.width() != w || view->_cloud_screen.height() != h) {
            view->_cloud_screen = _device->create_target(
                w, h, contact_format, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' shadow could not be laid",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view->_cloud_screen = {};
        return false;
    }
    CloudScreenUniforms u{};
    std::memcpy(u.to_world, ctx.scene.camera.view().inverse().m, sizeof(u.to_world));
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(unproject.xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
    // (Over the part of the targets this view renders.)
    const Vec2i part = view->extent();
    put(u.sizes, {static_cast<f32>(part.x), static_cast<f32>(part.y), static_cast<f32>(part.x)},
        static_cast<f32>(part.y));
    std::memcpy(u.map, ctx.cloud_map_at, sizeof(u.map));
    std::memcpy(u.toward, ctx.cloud_toward, sizeof(u.toward));
    const SDL_GPUStorageTextureReadWriteBinding out{.texture = view->_cloud_screen.handle(), .cycle = true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(ctx.commands, &out, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    const std::array<SDL_GPUTextureSamplerBinding, 3> in{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_cloud_shadow.handle(), _owner->_sampler_linear},
        SDL_GPUTextureSamplerBinding{
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
            ctx.ray_shadow && ctx.contacted ? view->_ray_visibility.handle() :
#endif
            ctx.contacted ? view->_contact_raw.handle()
                          : _owner->_white.handle(),
            _point_sampler}};
    SDL_BindGPUComputePipeline(pass, _cloud_screen_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, in.data(), static_cast<u32>(in.size()));
    SDL_PushGPUComputeUniformData(ctx.commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (static_cast<u32>(part.x) + 7) / 8, (static_cast<u32>(part.y) + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    ctx.stats.clouds_shadowed = true;
    return true;
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::clouds_pipeline(SDL_GPUTextureFormat depth, SDL_GPUTextureFormat format,
                                                        u32 samples, bool velocity) const {
    if (!_clouds_apply_shader) {
        return nullptr;
    }
    // Premultiplied over what is drawn, tested (never written) against the meshes' depth at the clouds' own; the
    // velocity target (the main pass's with TAA and no pre-pass) is left alone: the sky's velocity stands for them.
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = _clouds_apply_shader.handle(),
                                                 .blend = GpuBlendMode::Premultiplied,
                                                 .format = format,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = depth,
                                                 .depth = GpuDepthTest::Test,
                                                 .samples = sample_count(samples),
                                                 .extra_format = velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                                                 .extra_write = false});
}

void GpuRenderer3D::clouds_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                 SDL_GPUTextureFormat format, u32 samples, bool velocity) {
    GpuView3D* view = ctx.view;
    SDL_GPUGraphicsPipeline* p = clouds_pipeline(depth_format, format, samples, velocity);
    if (!p) {
        return;
    }
    SDL_BindGPUGraphicsPipeline(pass, p);
    const u32 at = view->_clouds_written;
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_clouds[at].handle(), _owner->_sampler_linear},
        SDL_GPUTextureSamplerBinding{view->_clouds_distance[at].handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.clouds_uniforms, sizeof(ctx.clouds_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
}

} // namespace kin::gpu
