#include "embedded_gpu_shader.hpp"
#include "gpu_atmosphere3d.hpp"
#include "gpu_compute3d.hpp"
#include "gpu_device.hpp"
#include "gpu_light_grid3d.hpp"
#include "gpu_memory.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <initializer_list>
#include <kin/platform/log.hpp>
#include <kin/renderer/color.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kin::gpu {

namespace {

struct DepthFormat {
    SDL_GPUTextureFormat format;
    u32 bits;
    bool floating;
};

// Reverse Z keeps a float depth buffer precise out to the far plane; the
// fixed-point ones lose detail with distance.
constexpr std::array<DepthFormat, 3> depth_formats{{
    {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, 32, true},
    {SDL_GPU_TEXTUREFORMAT_D24_UNORM, 24, false},
    {SDL_GPU_TEXTUREFORMAT_D16_UNORM, 16, false},
}};

const DepthFormat* best_depth_format(SDL_GPUDevice* device) {
    for (const DepthFormat& depth : depth_formats) {
        if (SDL_GPUTextureSupportsFormat(device, depth.format, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
            return &depth;
        }
    }
    return nullptr;
}

// Samples a pixel can take with both `colour` and `depth` at that count.
u32 max_samples(SDL_GPUDevice* device, SDL_GPUTextureFormat colour, SDL_GPUTextureFormat depth) {
    constexpr std::array<std::pair<SDL_GPUSampleCount, u32>, 3> counts{
        {{SDL_GPU_SAMPLECOUNT_8, 8}, {SDL_GPU_SAMPLECOUNT_4, 4}, {SDL_GPU_SAMPLECOUNT_2, 2}}};
    for (const auto& [count, samples] : counts) {
        if (SDL_GPUTextureSupportsSampleCount(device, colour, count) &&
            SDL_GPUTextureSupportsSampleCount(device, depth, count)) {
            return samples;
        }
    }
    return 1;
}

// A family is usable only if the driver accepts every required pipeline. Keep
// unrelated effects out of the batch and release partial results on failure.
struct ComputeTarget {
    SDL_GPUComputePipeline*& destination;
    ComputeShader shader;
};

bool make_group(SDL_GPUDevice* handle, std::initializer_list<ComputeTarget> targets) {
    std::vector<ComputeShader> shaders;
    shaders.reserve(targets.size());
    for (const auto& target : targets)
        shaders.push_back(target.shader);
    ComputeBatch batch{handle, shaders};
    for (const auto& target : targets) {
        target.destination = batch.take(target.shader.file, target.shader.without);
        if (!target.destination) {
            for (const auto& made : targets)
                if (made.destination)
                    SDL_ReleaseGPUComputePipeline(handle, std::exchange(made.destination, nullptr));
            return false;
        }
    }
    return true;
}

} // namespace

// Warm-up and the first stock render use the same selection. The capability
// bits start with device support and remember a driver rejection across views.
void GpuRenderer3D::ensure_effect_pipelines(const GpuView3D& view, const Scene3D& scene, bool contact) {
    auto* handle = _device->handle();
    const auto& ao = scene.ambient_occlusion;
    if (ao.enabled && _capabilities.ambient_occlusion && !_gtao_pipeline)
        _capabilities.ambient_occlusion =
            make_group(handle, {
                                   {_gtao_pipeline, {.file = "gtao.comp.spv", .spec = {.samplers = 3}}},
                                   {_ao_blur_pipeline, {.file = "ao_blur.comp.spv", .spec = {.samplers = 2}}},
                               });
    if (contact && _capabilities.contact_shadows && !_contact_pipeline)
        _capabilities.contact_shadows =
            make_group(handle, {
                                   {_contact_pipeline, {.file = "contact.comp.spv", .spec = {.samplers = 2}}},
                                   {_contact_blur_pipeline, {.file = "contact_blur.comp.spv", .spec = {.samplers = 2}}},
                               });
    if (ao.enabled && _capabilities.ambient_occlusion) {
        if (ao.half_resolution && !_tried_upsample) {
            _tried_upsample = true;
            _ao_upsample_pipeline = make_compute(handle, {.file = "ao_upsample.comp.spv", .spec = {.samplers = 3}});
        }
        const bool both = contact && _capabilities.contact_shadows;
        if (both && !_tried_joint_blur) {
            _tried_joint_blur = true;
            _ao_blur_both_pipeline = make_compute(
                handle, {.file = "ao_blur_both.comp.spv", .spec = {.samplers = 3, .readwrite_textures = 2}});
        }
        // The linear depth chain is only used above the same threshold as compute_occlusion.
        const auto size = view.extent();
        if (!_tried_ao_chain && u64(size.x) * u64(size.y) >= ao_chain_min_pixels) {
            _tried_ao_chain = true;
            if (SDL_GPUTextureSupportsFormat(handle, hiz_format, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE))
                make_group(handle,
                           {
                               {_gtao_chain_pipeline, {.file = "gtao_chain.comp.spv", .spec = {.samplers = 3}}},
                               {_ao_blur_chain_pipeline, {.file = "ao_blur_chain.comp.spv", .spec = {.samplers = 2}}},
                               {_ao_chain_pipeline,
                                {.file = "ao_depth_chain.comp.spv",
                                 .spec = {.samplers = 1,
                                          .readwrite_textures = ao_chain_levels,
                                          .threads_x = 16,
                                          .threads_y = 16}}},
                           });
        }
        if (both && _ao_chain_pipeline && !_tried_joint_chain) {
            _tried_joint_chain = true;
            make_group(
                handle,
                {
                    {_contact_blur_chain_pipeline, {.file = "contact_blur_chain.comp.spv", .spec = {.samplers = 2}}},
                    {_ao_blur_both_chain_pipeline,
                     {.file = "ao_blur_both_chain.comp.spv", .spec = {.samplers = 3, .readwrite_textures = 2}}},
                });
        }
    }
    ensure_camera_pipelines(view, scene);
    if (!_tried_clouds && clouds_possible(scene.clouds, scene.camera))
        ensure_cloud_pipelines();
}

// The GPU cut needs storage-compatible buffers from mesh creation. Delay the
// pipelines until a clustered draw actually requests a GPU cut.
void GpuRenderer3D::ensure_cluster_pipelines(bool occlusion) {
    auto* handle = _device->handle();
    if (_gpu_clusters && !_gc_cull &&
        !make_group(handle,
                    {
                        {_gc_cull,
                         {.file = "cluster_cull.comp.spv",
                          .spec = {.readonly_buffers = 3,
                                   .readwrite_buffers = 3,
                                   .readwrite_textures = 0,
                                   .threads_x = 64,
                                   .threads_y = 1}}},
                        {_gc_scan,
                         {.file = "cluster_scan.comp.spv",
                          .spec = {.readwrite_buffers = 2, .readwrite_textures = 0, .threads_x = 256, .threads_y = 1}}},
                        {_gc_args,
                         {.file = "cluster_args.comp.spv",
                          .spec = {.readonly_buffers = 2,
                                   .readwrite_buffers = 1,
                                   .readwrite_textures = 0,
                                   .threads_x = 64,
                                   .threads_y = 1}}},
                        {_gc_gather,
                         {.file = "cluster_gather.comp.spv",
                          .spec = {.readonly_buffers = 5,
                                   .readwrite_buffers = 2,
                                   .readwrite_textures = 0,
                                   .threads_x = 64,
                                   .threads_y = 1}}},
                    })) {
        _gpu_clusters = _capabilities.gpu_driven_clusters = false;
        _occlusion_available = _capabilities.occlusion_culling = false;
    }
    if (!occlusion || !_occlusion_available || _gc_cull_occ)
        return;
    _occlusion_available = _capabilities.occlusion_culling = false;
    if (!make_group(handle, {
                                {_gc_cull_occ,
                                 {.file = "cluster_cull_occ.comp.spv",
                                  .spec = {.samplers = 12,
                                           .readonly_buffers = 5,
                                           .readwrite_buffers = 4,
                                           .readwrite_textures = 0,
                                           .threads_x = 64,
                                           .threads_y = 1}}},
                                {_hiz_depth_pipeline, {.file = "hiz_depth.comp.spv", .spec = {.samplers = 1}}},
                                {_hiz_reduce_pipeline,
                                 {.file = "hiz_reduce.comp.spv",
                                  .spec = {.samplers = 1, .readwrite_textures = 4, .threads_x = 16, .threads_y = 16}}},
                            }))
        return;
    try {
        for (GpuTexture& spare : _hiz_spare)
            spare = _device->create_target(1, 1, hiz_format,
                                           SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        _occlusion_available = _capabilities.occlusion_culling = true;
    } catch (const std::exception&) {
        _hiz_spare = {};
    }
}

void GpuRenderer3D::ensure_fog_and_reflections(const Scene3D& scene, bool float_picture) {
    if (!_prepass_available || scene.camera.projection != Projection3D::Perspective)
        return;
    auto& device = *_device;
    auto* handle = device.handle();
    if (!_tried_ssr && scene.ssr.enabled && _ssr_dummy && _lights_available) {
        _tried_ssr = true;
        _ssr_pipeline =
            make_compute(handle, {.file = "ssr_trace.comp.spv",
                                  .spec = {.samplers = 2, .readwrite_buffers = 1, .readwrite_textures = 0}});
        if (_ssr_pipeline)
            _ssr_pyramid_pipeline =
                make_compute(handle, {.file = "ssr_pyramid.comp.spv",
                                      .spec = {.samplers = 2, .readwrite_buffers = 1, .readwrite_textures = 0}});
    }
    if (!float_picture || !_fog_available)
        return;
    // The fog's sunlight through the sun's shadows (Fog3D::sun_shadows), on what the pre-pass drew: without it, the
    // sun's in-scattering stays unshadowed.
    if (!_tried_fog_sun && scene.fog.enabled && scene.fog.sun_shadows && scene.fog.sun_scatter > 0.0f) {
        _tried_fog_sun = true;
        try {
            _fog_sun_apply_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                             "fog_sun_apply.frag.spv", /*uniform_buffers=*/1,
                                                             /*samplers=*/2);
            _fog_sun_pipeline = make_compute(handle, {.file = "fog_sun.comp.spv", .spec = {.samplers = 3}});
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: the fog's shadowed sunlight not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    // The lights' light in the fog's air (Fog3D::volumetric): two volumes of RGBA16F written and sampled.
    if (!_tried_fog_volume && fog_volume_possible(scene.fog, scene.camera)) {
        _tried_fog_volume = true;
        try {
            constexpr SDL_GPUTextureUsageFlags usage =
                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            if (!SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_3D,
                                              usage)) {
                throw std::runtime_error("no RGBA16F storage volume");
            }
            _fog_volume_apply_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                "fog_volume_apply.frag.spv", /*uniform_buffers=*/1,
                                                                /*samplers=*/2);
            if (!make_group(handle, {
                                        {_fog_volume_pipeline,
                                         {.file = "fog_volume.comp.spv",
                                          .spec = {.samplers = 6,
                                                   .readonly_buffers = 1,
                                                   .threads_x = 4,
                                                   .threads_y = 4,
                                                   .threads_z = 4,
                                                   .uniform_buffers = 2}}},
                                        {_fog_volume_integrate_pipeline,
                                         {.file = "fog_volume_integrate.comp.spv", .spec = {.samplers = 2}}},
                                        {_fog_volume_depth_pipeline,
                                         {.file = "fog_volume_depth.comp.spv", .spec = {.samplers = 1}}},
                                    })) {
                throw std::runtime_error(std::string{"compute pipelines not made: "} + SDL_GetError());
            }
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: the lights' light in the fog not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
}

void GpuRenderer3D::ensure_morph_pipeline() {
    if (!_tried_morph) {
        _tried_morph = true;
        auto* handle = _device->handle();
        _morph_pipeline = make_compute(handle, {.file = "morph_blend.comp.spv",
                                                .spec = {.readonly_buffers = 2,
                                                         .readwrite_buffers = 1,
                                                         .readwrite_textures = 0,
                                                         .threads_x = 64,
                                                         .threads_y = 1}});
    }
}

bool GpuRenderer3D::ensure_probe_copy_pipeline() {
    if (!_tried_probe_copy) {
        _tried_probe_copy = true;
        auto* handle = _device->handle();
        _probe_copy_pipeline = make_compute(handle, {.file = "probe_copies.comp.spv",
                                                     .spec = {.samplers = 1,
                                                              .readonly_buffers = 1,
                                                              .readwrite_buffers = 1,
                                                              .readwrite_textures = 0,
                                                              .threads_x = 64,
                                                              .threads_y = 1}});
    }
    return _probe_copy_pipeline != nullptr;
}

bool GpuRenderer3D::ensure_environment_filter() {
    if (!_tried_filter && _environment_sampler) {
        _tried_filter = true;
        auto* handle = _device->handle();
        if (SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE))
            _filter_pipeline = make_compute(handle, {.file = "env_filter.comp.spv", .spec = {.samplers = 1}});
    }
    return _filter_pipeline != nullptr;
}

bool GpuRenderer3D::ensure_panorama_pipeline() {
    if (!_tried_panorama && _lights_available && ensure_environment_filter()) {
        _tried_panorama = true;
        auto* handle = _device->handle();
        if (SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                             SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE) &&
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE))
            _panorama_pipeline = make_compute(handle, {.file = "probe_panorama.comp.spv", .spec = {.samplers = 1}});
    }
    return _panorama_pipeline != nullptr;
}

void GpuRenderer3D::ensure_camera_pipelines(const GpuView3D& view, const Scene3D& scene) {
    auto* handle = _device->handle();
    const auto& effects = scene.camera_effects;
    if (scene.taa.enabled || effects.motion_blur.enabled)
        ensure_temporal_pipeline();
    if (effects.motion_blur.enabled && _capabilities.motion_blur && !_blur_prepare_pipeline)
        _capabilities.motion_blur = make_group(
            handle,
            {
                {_blur_prepare_pipeline, {.file = "motion_blur_prepare.comp.spv", .spec = {.samplers = 2}}},
                {_blur_tiles_pipeline, {.file = "motion_blur_tiles.comp.spv", .spec = {.samplers = 1}}},
                {_blur_neighbours_pipeline, {.file = "motion_blur_neighbours.comp.spv", .spec = {.samplers = 1}}},
                {_blur_gather_pipeline, {.file = "motion_blur.comp.spv", .spec = {.samplers = 3}}},
            });
    const bool temporal =
        (_capabilities.temporal_aa && scene.taa.enabled) || (_capabilities.motion_blur && effects.motion_blur.enabled);
    if (effects.depth_of_field.enabled && _capabilities.depth_of_field && !_dof_focus_pipeline &&
        (temporal || view._hdr) && scene.camera.projection == Projection3D::Perspective)
        _capabilities.depth_of_field = make_group(
            handle,
            {
                {_dof_focus_pipeline, {.file = "dof_focus.comp.spv", .spec = {.samplers = 2}}},
                {_dof_prepare_pipeline,
                 {.file = "dof_prepare.comp.spv", .spec = {.samplers = 3, .readwrite_textures = 2}}},
                {_dof_tiles_pipeline, {.file = "dof_tiles.comp.spv", .spec = {.samplers = 1, .uniform_buffers = 0}}},
                {_dof_spread_pipeline, {.file = "dof_spread.comp.spv", .spec = {.samplers = 1}}},
                {_dof_gather_pipeline,
                 {.file = "dof_gather.comp.spv", .spec = {.samplers = 3, .readwrite_textures = 2}}},
                {_dof_combine_pipeline, {.file = "dof_combine.comp.spv", .spec = {.samplers = 5}}},
            });
    if (view._post._bloom_a && !view._post.custom_bloom && effects.glow.shapes_glow() && _capabilities.glow &&
        !_post._glow_down_pipeline)
        _capabilities.glow = make_group(
            handle, {
                        {_post._glow_down_pipeline, {.file = "glow_down.comp.spv", .spec = {.samplers = 1}}},
                        {_post._glow_up_pipeline, {.file = "glow_up.comp.spv", .spec = {.samplers = 2}}},
                        {_post._glow_flare_pipeline, {.file = "glow_flare.comp.spv", .spec = {.samplers = 1}}},
                        {_post._glow_streak_pipeline, {.file = "glow_streak.comp.spv", .spec = {.samplers = 1}}},
                        {_post._glow_compose_pipeline, {.file = "glow_compose.comp.spv", .spec = {.samplers = 5}}},
                    });
    if (view._options.auto_exposure.enabled && view._hdr && view._output_format != hdr_format &&
        _capabilities.auto_exposure && !_post._exposure_histogram_pipeline)
        _capabilities.auto_exposure = make_group(
            handle, {
                        {_post._exposure_histogram_pipeline,
                         {.file = "exposure_histogram.comp.spv",
                          .spec = {.samplers = 1,
                                   .readwrite_buffers = 1,
                                   .readwrite_textures = 0,
                                   .threads_x = 16,
                                   .threads_y = 16}}},
                        {_post._exposure_adapt_pipeline,
                         {.file = "exposure_adapt.comp.spv",
                          .spec = {.readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 128, .threads_y = 1}}},
                    });
}

void GpuRenderer3D::ensure_temporal_pipeline() {
    if (!_capabilities.temporal_aa || _taa_pipeline)
        return;
    auto* handle = _device->handle();
    _taa_pipeline = make_compute(handle, {.file = "taa.comp.spv", .spec = {.samplers = 6, .readwrite_textures = 2}});
    if (!_taa_pipeline)
        _capabilities.temporal_aa = _capabilities.temporal_upscaling = _capabilities.motion_blur = false;
}

bool GpuRenderer3D::ensure_upscaling_pipelines() {
    if (_capabilities.temporal_upscaling && !_taau_pipeline) {
        ensure_temporal_pipeline();
        auto* handle = _device->handle();
        if (_capabilities.temporal_upscaling)
            _capabilities.temporal_upscaling = make_group(
                handle,
                {
                    {_taau_pipeline, {.file = "taau.comp.spv", .spec = {.samplers = 7, .readwrite_textures = 3}}},
                    {_taau_output_pipeline, {.file = "taau_output.comp.spv", .spec = {.samplers = 2}}},
                });
    }
    return _capabilities.temporal_upscaling;
}

bool GpuRenderer3D::ensure_subsurface_pipeline() {
    if (_capabilities.subsurface && !_sss_scatter_pipeline) {
        auto* handle = _device->handle();
        _sss_scatter_pipeline = make_compute(handle, {.file = "subsurface_scatter.comp.spv", .spec = {.samplers = 2}});
        _capabilities.subsurface = _sss_scatter_pipeline != nullptr;
    }
    return _capabilities.subsurface;
}

void GpuRenderer3D::ensure_cloud_pipelines() {
    _tried_clouds = true;
    if (!std::ranges::binary_search(embedded_gpu_shader_files(), "clouds_trace.comp.spv"))
        return;
    GpuDevice& device = *_device;
    auto* handle = device.handle();
    constexpr ComputeShader cloud_compute[] = {
        {.file = "cloud_noise.comp.spv", .spec = {.threads_x = 4, .threads_y = 4, .threads_z = 4}},
        {.file = "clouds_trace.comp.spv", .spec = {.samplers = 4, .readwrite_textures = 2}},
        {.file = "cloud_weather.comp.spv", .spec = {}},
        {.file = "clouds_resolve.comp.spv", .spec = {.samplers = 4, .readwrite_textures = 2}},
        {.file = "cloud_shadow.comp.spv", .spec = {.samplers = 3}},
        {.file = "cloud_shadow_screen.comp.spv", .spec = {.samplers = 3}},
    };
    // Scene3D::clouds: RGBA8 noise volumes written by compute, the walk's RGBA16F and R32F storage pictures.
    try {
        constexpr SDL_GPUTextureUsageFlags usage =
            SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        if (!SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTURETYPE_3D,
                                          usage) ||
            !SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                          usage) ||
            !SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTURETYPE_2D, usage)) {
            throw std::runtime_error("no RGBA8 storage volume or RGBA16F/R32F storage texture");
        }
        _clouds_apply_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "clouds_apply.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/2);
        _clouds_env_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "clouds_env.frag.spv",
                                                      /*uniform_buffers=*/1, /*samplers=*/3);
        ComputeBatch compute{handle, cloud_compute};
        _cloud_noise_pipeline = compute.take("cloud_noise.comp.spv");
        _cloud_weather_pipeline = compute.take("cloud_weather.comp.spv");
        _clouds_trace_pipeline = compute.take("clouds_trace.comp.spv");
        _clouds_resolve_pipeline = compute.take("clouds_resolve.comp.spv");
        // Their shadow: the map, and its share on what the pre-pass drew (an R8 storage picture: where ambient
        // occlusion's targets can be made).
        _cloud_shadow_pipeline = compute.take("cloud_shadow.comp.spv");
        _cloud_screen_pipeline = compute.take("cloud_shadow_screen.comp.spv");
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = info.mag_filter = SDL_GPU_FILTER_LINEAR;
        info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        info.address_mode_u = info.address_mode_v = info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        _cloud_sampler = SDL_CreateGPUSampler(handle, &info);
        if (!_cloud_noise_pipeline || !_cloud_weather_pipeline || !_clouds_trace_pipeline ||
            !_clouds_resolve_pipeline || !_cloud_sampler) {
            throw std::runtime_error(std::string{"compute pipelines not made: "} + SDL_GetError());
        }
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: volumetric clouds not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        for (SDL_GPUComputePipeline** p :
             {&_cloud_noise_pipeline, &_clouds_trace_pipeline, &_clouds_resolve_pipeline, &_cloud_shadow_pipeline,
              &_cloud_screen_pipeline, &_cloud_weather_pipeline}) {
            if (*p) {
                SDL_ReleaseGPUComputePipeline(handle, *p);
                *p = nullptr;
            }
        }
    }
}

#ifndef KIN_OMIT_GPU_PARTICLES
bool GpuRenderer3D::ensure_particle_pipelines() {
    if (!_capabilities.gpu_particles || _particle_simulate)
        return _capabilities.gpu_particles;
    GpuDevice& device = *_device;
    auto* handle = device.handle();
    try {
        _particle_gpu_temporal_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu_temporal.vert.spv", 4, 0, 3);
        _particle_gpu_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu.vert.spv", 2, 0, 2);
        _particle_gpu_light =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu_light.vert.spv", 3, 0, 2);
        _particle_gpu_shadow =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu_shadow.vert.spv", 2, 0, 2);
        _composition_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_composition.vert.spv", 3, 0, 4);
        _composition_fragment =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_composition.frag.spv", 3, 5, 2);
        _composition_reactive = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                         "particle_composition_reactive.frag.spv", 3, 5, 2);
        _composition_atlas_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_atlas.frag.spv", 1, 1);
        _capabilities.gpu_particles = make_group(
            handle, {
                        {_particle_simulate,
                         {.file = "particle_simulate.comp.spv",
                          .spec = {.readwrite_buffers = 2, .readwrite_textures = 0, .threads_x = 64, .threads_y = 1}}},
                        {_particle_order_init,
                         {.file = "particle_order_init.comp.spv",
                          .spec = {.readonly_buffers = 1,
                                   .readwrite_buffers = 1,
                                   .readwrite_textures = 0,
                                   .threads_x = 256,
                                   .threads_y = 1}}},
                        {_particle_order_merge,
                         {.file = "particle_order_merge.comp.spv",
                          .spec = {.readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 256, .threads_y = 1}}},
                        {_composition_gather,
                         {.file = "particle_composition_gather.comp.spv",
                          .spec = {.readonly_buffers = 3,
                                   .readwrite_buffers = 2,
                                   .readwrite_textures = 0,
                                   .threads_x = 64,
                                   .threads_y = 1}}},
                        {_composition_keys,
                         {.file = "particle_composition_keys.comp.spv",
                          .spec = {.readonly_buffers = 2,
                                   .readwrite_buffers = 1,
                                   .readwrite_textures = 0,
                                   .threads_x = 256,
                                   .threads_y = 1}}},
                        {_composition_args,
                         {.file = "particle_composition_args.comp.spv",
                          .spec = {.readonly_buffers = 2,
                                   .readwrite_buffers = 1,
                                   .readwrite_textures = 0,
                                   .threads_x = 64,
                                   .threads_y = 1}}},
                    });
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: GPU particles not available", (LogFields{{.name = "reason", .value = e.what()}}));
        _capabilities.gpu_particles = false;
    }
    return _capabilities.gpu_particles;
}
#endif

bool GpuRenderer3D::supported(SDL_GPUDevice* device) {
    return device && best_depth_format(device);
}

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
void GpuRenderer3D::ensure_glossy_pipeline() {
    if (!_glossy_shader)
        _glossy_shader =
            GpuShader::from_embedded(*_device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_glossy.frag.spv", 1, 2);
    if (!_glossy_pipeline)
        _glossy_pipeline = make_compute(
            _device->handle(),
            {.file = "glossy_resolve.comp.spv",
             .spec = {.samplers = 2, .readonly_buffers = 2, .readwrite_buffers = 1, .readwrite_textures = 0}});
}

SDL_GPUComputePipeline* GpuRenderer3D::make_near_light_pipeline() const {
    return make_compute(_device->handle(), {.file = "near_light_resolve.comp.spv",
                                            .spec = {.samplers = 2, .readonly_buffers = 2, .readwrite_buffers = 1}});
}
#endif

GpuRenderer3D::GpuRenderer3D(GpuRenderer2DBackend& owner, GpuDevice& device)
    : _owner(&owner), _device(&device), _post(owner, device, _fullscreen_shader, _capabilities) {
    // Use the actual embedded inventory for both local and offline SPIR-V.
    // Omitted groups are normal, and should not produce driver failures or warnings.
    const auto built = [](std::string_view name) {
        return std::ranges::binary_search(embedded_gpu_shader_files(), name);
    };
    const bool lighting = built("mesh_light.frag.spv");
    _capabilities.shared_preparation = true;
    for (std::size_t i = 0; i < _srgb_to_linear.size(); ++i) {
        _srgb_to_linear[i] = srgb_to_linear(static_cast<f32>(i) / 255.0f);
    }
    SDL_GPUDevice* handle = device.handle();
    const DepthFormat* depth = best_depth_format(handle);
    if (!depth) {
        KIN_LOG_WARN("render", "3D: the device has no depth format");
        return;
    }
    // Every render needs both mesh shaders. Fail construction before allocating
    // the optional pipelines, so the owner can report that 3D is unavailable.
    _vertex_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh.vert.spv",
                                              /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/1);
    _fragment_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh.frag.spv",
                                                /*uniform_buffers=*/2, /*samplers=*/10);
    _depth_format = depth->format;
    _capabilities.depth_bits = depth->bits;
    _capabilities.morph_targets = true; // a vertex buffer rewritten by an upload: every device
    _capabilities.depth_float = depth->floating;
    _capabilities.max_samples = max_samples(handle, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, _depth_format);
    _capabilities.max_samples_hdr = max_samples(handle, hdr_format, _depth_format);
    // SDL makes its devices with anisotropic filtering (Vulkan's samplerAnisotropy, which promises 16; Direct3D 12's
    // and Metal's most is 16).
    _capabilities.max_anisotropy = 16;
    // Metal's samplers have no mip bias (SDL drops it there).
    _capabilities.texture_lod_bias = std::string_view(device.driver_name()) != "metal";
    // Shadow maps: a depth format that can also be sampled, as an array (a
    // layer a cascade; one layer is the single map).
    for (const SDL_GPUTextureFormat format : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREFORMAT_D16_UNORM}) {
        if (SDL_GPUTextureSupportsFormat(handle, format, SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
            _shadow_format = format;
            break;
        }
    }
    const char* name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(handle), SDL_PROP_GPU_DEVICE_NAME_STRING, "");
    {
        std::string lowered = name ? name : "";
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const char* software : {"llvmpipe", "lavapipe", "swiftshader", "microsoft basic render"}) {
            if (lowered.find(software) != std::string::npos) {
                _capabilities.software = true;
            }
        }
    }
    KIN_LOG_INFO_F(
        "render", "3D views available",
        (LogFields{{.name = "device", .value = name ? name : ""},
                   {.name = "depth_bits", .value = std::to_string(_capabilities.depth_bits)},
                   {.name = "max_samples", .value = std::to_string(_capabilities.max_samples)},
                   {.name = "max_samples_hdr", .value = std::to_string(_capabilities.max_samples_hdr)},
                   {.name = "shadows", .value = _shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID ? "true" : "false"}}));
    try {
        _shadow_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "shadow.frag.spv");
        // The shadow vertex shaders also read a cascade's list of copies.
        _shadow_mask_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_mask.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
        _shadow_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "shadow_mask.frag.spv",
                                                       /*uniform_buffers=*/1, /*samplers=*/1);
        _shadow_vertex_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow.vert.spv",
                                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
        _fullscreen_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "fullscreen.vert.spv");
        _portal_shadow_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "portal_shadow.frag.spv", 1, 0);
        _post._bloom_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "bloom.frag.spv",
                                                       /*uniform_buffers=*/1, /*samplers=*/1);
        _post._output_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/2);
        _pick_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "pick.frag.spv");
        _pick_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "pick_mask.frag.spv",
                                                     /*uniform_buffers=*/1, /*samplers=*/1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: some view effects unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _sun_unclipped_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_unclipped.vert.spv", 1, 0, 2);
        _sun_mask_unclipped_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_mask_unclipped.vert.spv", 1, 0, 2);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: using general sun shadow shaders",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _shadow_restore_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "shadow_restore.frag.spv", 1, 1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: static shadow depth reuse unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _visibility_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "visibility.frag.spv", 2, 0);
        _visibility_mask_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "visibility_mask.frag.spv", 2, 1);
        _capabilities.visibility_pass =
            bool(_visibility_shader) && bool(_visibility_mask_shader) && bool(_vertex_shader) &&
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: visibility masks unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    {
        try {
            _indexed_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_indexed.vert.spv", 1, 0, 2);
            _indexed_unlit_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_unlit_indexed.vert.spv", 1, 0, 2);
            _indexed_unlit_textured_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                      "mesh_unlit_textured_indexed.vert.spv", 1, 0, 2);
            _indexed_prepass_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_indexed.vert.spv", 1, 0, 2);
            _retained_enabled = true;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: retained instances unavailable",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    if (built("mesh_material.vert.spv")) {
        try {
            _draw_material_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material.vert.spv", 1, 0, 2);
            const std::array<const char*, 4> names{"mesh_material.frag.spv", "mesh_material_fog.frag.spv",
                                                   "mesh_material_light.frag.spv", "mesh_material_light_fog.frag.spv"};
            for (u32 i = 0; i < (lighting ? names.size() : 2u); ++i)
                _draw_material_fragments[i] = GpuShader::from_embedded(
                    device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 2 + u32(i & 1) + u32(i >= 2),
                    (i >= 2 ? 15 : 10) + u32(i & 1), i >= 2 ? 6 : 1); // (a fog one: uFogVolume)
            _draw_materials_available = true;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: retained draw materials unavailable",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
        try {
            const std::array<const char*, 4> names{"mesh_material_opaque.frag.spv", "mesh_material_opaque_fog.frag.spv",
                                                   "mesh_material_opaque_light.frag.spv",
                                                   "mesh_material_opaque_light_fog.frag.spv"};
            for (u32 i = 0; i < (lighting ? names.size() : 2u); ++i)
                _opaque_material_fragments[i] = GpuShader::from_embedded(
                    device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 2 + u32(i & 1) + u32(i >= 2),
                    (i >= 2 ? 15 : 10) + u32(i & 1), i >= 2 ? 6 : 1);
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: discard-free opaque materials unavailable; using general shaders",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    {
        try {
            _unlit_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_unlit.vert.spv", 1, 0, 1);
            _unlit_textured_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_unlit_textured.vert.spv", 1, 0, 1);
            _unlit_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_unlit.frag.spv", 2, 0);
            _unlit_textured_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_unlit_textured.frag.spv", 2, 1);
            _unlit_mask_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_unlit_mask.frag.spv", 2, 0);
            _unlit_textured_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                   "mesh_unlit_textured_mask.frag.spv", 2, 1);
            _unlit_available = true;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: unlit specialization unavailable",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    // Skinned meshes (Scene3D::draw_skinned): the same placing with the vertex posed by its joints first. Storage
    // buffers: the instances, [the shadow vertex shaders' list of copies,] the frame's joint matrices and each copy's
    // first one.
    try {
        _mesh_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/3);
        // The velocity variants also read the copies' matrices of the frame before, and the joints of the frame before
        // with where each copy's start there.
        _mesh_skinned_velocity_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_skinned_velocity.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/6);
        _prepass_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/3);
        _prepass_velocity_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/6);
        _shadow_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/4);
        _shadow_mask_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_mask_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/4);
        _skinning_available = true;
        _capabilities.skinning = true;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: skinned meshes not drawn", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // Ambient occlusion and contact shadows: a pre-pass and compute shaders, needing a depth
    // that can be sampled, a two-float colour target and an R8 storage
    // texture. Without any of them it is off (said once, when asked for).
    try {
        _prepass_vertex_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass.vert.spv",
                                                          /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/1);
        _prepass_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass.frag.spv");
        _prepass_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_mask.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/1);
        for (const SDL_GPUTextureFormat format : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREFORMAT_D24_UNORM}) {
            if (SDL_GPUTextureSupportsFormat(handle, format, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
                _ao_depth_format = format;
                break;
            }
        }
        if (_ao_depth_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
            throw std::runtime_error("no depth format that can be sampled");
        }
        if (!SDL_GPUTextureSupportsFormat(handle, ao_normal_format, SDL_GPU_TEXTURETYPE_2D,
                                          SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
            throw std::runtime_error("no two-float colour target");
        }
        _capabilities.geometry_pass =
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        SDL_GPUSamplerCreateInfo point{};
        point.min_filter = point.mag_filter = SDL_GPU_FILTER_NEAREST;
        point.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        point.address_mode_u = point.address_mode_v = point.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        _point_sampler = SDL_CreateGPUSampler(handle, &point);
        if (!_point_sampler)
            throw std::runtime_error(SDL_GetError());
        _prepass_available = true;
        // The two effects share depth and normals, but have distinct storage formats and pipelines.
        constexpr auto storage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        _capabilities.ambient_occlusion =
            built("gtao.comp.spv") && SDL_GPUTextureSupportsFormat(handle, ao_format, SDL_GPU_TEXTURETYPE_2D, storage);
        _capabilities.contact_shadows =
            built("contact.comp.spv") &&
            SDL_GPUTextureSupportsFormat(handle, contact_format, SDL_GPU_TEXTURETYPE_2D, storage);
        // Decals read the pre-pass's depth and normals: made with it.
        if (built("decal.vert.spv")) {
            try {
                _decal_vertex_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "decal.vert.spv",
                                             /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/1);
                _decal_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "decal.frag.spv",
                                                         /*uniform_buffers=*/4, /*samplers=*/14);
                _decal_baked_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "decal_baked.frag.spv",
                                             /*uniform_buffers=*/4, /*samplers=*/15);
                _decal_cover_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "decal_cover.frag.spv",
                                             /*uniform_buffers=*/1, /*samplers=*/4);
                _capabilities.decals = true;
            } catch (const std::exception& e) {
                KIN_LOG_INFO_F("render", "3D: decals not available",
                               (LogFields{{.name = "reason", .value = e.what()}}));
            }
        }
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: depth and normal prepass not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // HDR post effects can use the regular depth prepass even without a temporal resolve.
    const bool hdr_storage =
        SDL_GPUTextureSupportsFormat(handle, hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
        SDL_GPUTextureSupportsFormat(handle, hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    // Temporal anti-aliasing: the velocity pre-pass, four-float colour targets
    // to draw it into and a float storage texture for the history, over what
    // the pre-pass already needs.
    if (_prepass_available && hdr_storage) {
        try {
            _prepass_velocity_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity.vert.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
            _prepass_velocity_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_velocity.frag.spv");
            try { // optional: without them a morphing mesh's velocity is its copy's alone
                _prepass_velocity_morph_vertex_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_morph.vert.spv",
                                             /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/3);
                if (_skinning_available)
                    _prepass_velocity_morph_skinned_vertex_shader = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_morph_skinned.vert.spv",
                        /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/7);
            } catch (const std::exception& e) {
                KIN_LOG_INFO_F("render", "3D: morph target velocity not available",
                               (LogFields{{.name = "reason", .value = e.what()}}));
            }
            _prepass_velocity_mask_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_velocity_mask.frag.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/1);
            _mesh_velocity_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_velocity.vert.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
            _mesh_velocity_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity.frag.spv",
                                         /*uniform_buffers=*/2, /*samplers=*/10);
            _reactive_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "taa_reactive.frag.spv", 1, 1);
            _capabilities.temporal_aa = true;
            _taa_depth_sampled =
                SDL_GPUTextureSupportsFormat(handle, _depth_format, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: temporal anti-aliasing not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    _capabilities.temporal_upscaling =
        _capabilities.temporal_aa && _taa_depth_sampled &&
        SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    // Motion blur reads the temporal resolve's velocity. Depth of field can also read the prepass.
    _capabilities.motion_blur = _capabilities.temporal_aa && built("motion_blur.comp.spv");
    _capabilities.depth_of_field = hdr_storage && _prepass_available && built("dof_focus.comp.spv");
    _capabilities.glow = hdr_storage && built("glow_down.comp.spv");
    // Subsurface scattering: the spread in compute over four-half targets, the add-back a full-screen draw; it reads
    // the pre-pass's depth (so needs the ambient occlusion's targets).
    if (hdr_storage && _prepass_available && built("subsurface_combine.frag.spv")) {
        try {
            _sss_combine_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                           "subsurface_combine.frag.spv", /*uniform_buffers=*/0,
                                                           /*samplers=*/1);
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: subsurface scattering not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    _capabilities.subsurface = bool(_sss_combine_shader);
    // The local-light variants bind the area buffers even without GI. Native reflection
    // queries also need a valid 3D texture when there are no probes.
    if (lighting) {
        try {
            const std::array<u8, 64> zeros{};
            _area_dummy = std::make_shared<GpuBuffer>(
                device.create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, zeros.data(), zeros.size()));
            if (built("gi_clear.comp.spv") || built("glossy_resolve.comp.spv")) {
                _gi_none = device.create_volume(1, 1, 1, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                                SDL_GPU_TEXTUREUSAGE_SAMPLER);
                device.update_texture(_gi_none.handle(), 0, 0, 1, 1, zeros.data(), 8, true);
            }
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: lighting fallback resources unavailable",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
        // Decide before making meshes whether compute needs to read their buffers.
        if (_area_dummy && _gi_none && built("gi_clear.comp.spv"))
            make_gi();
    }
    // Fog and the sky (P3a): the fog variants of the stock mesh shaders (one more uniform block, in the slot custom
    // parameters have elsewhere), the sky pass's shaders, the panorama pass of the sky's image-based light. Each its
    // own try: a device without them draws as before (said once when a scene asks).
    try {
        // (One sampler more than the plain variants: the fog volume's sums, uFogVolume.)
        _mesh_fog_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_fog.frag.spv",
                                                    /*uniform_buffers=*/3, /*samplers=*/11);
        if (_mesh_velocity_shader) {
            _mesh_velocity_fog_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity_fog.frag.spv",
                                         /*uniform_buffers=*/3, /*samplers=*/11);
        }
        // What uFogVolume reads without a volume (never sampled then: the fog block's view.w is 0).
        _no_fog_volume =
            _device->create_volume(1, 1, 1, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _fog_available = true;
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: fog not available", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _sky_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "sky.frag.spv",
                                               /*uniform_buffers=*/2, /*samplers=*/1);
        if (_mesh_velocity_shader) {
            _sky_velocity_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                            "sky_velocity.frag.spv", /*uniform_buffers=*/2,
                                                            /*samplers=*/1);
            _sky_velocity_only_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "sky_velocity_only.frag.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0);
        }
        _sky_available = true;
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: sky not available", (LogFields{{.name = "reason", .value = e.what()}}));
    }
#ifndef KIN_OMIT_GPU_PARTICLES
    // Particles (P3c): billboards from a storage buffer, fogged in the vertex shader; the soft variant reads the
    // pre-pass's depth.
    if (built("particle.vert.spv")) {
        try {
            _particle_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle.vert.spv", /*uniform_buffers=*/2,
                                         /*samplers=*/0, /*storage_buffers=*/1);
            _particle_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/1);
            if (_capabilities.temporal_aa)
                _particle_temporal_vertex =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_temporal.vert.spv", 4, 0, 2);
            _particle_reactive_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_reactive.frag.spv", 1, 1);
            _particle_light_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_light.vert.spv", 3, 0, 1);
            _particle_light_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_light.frag.spv", 1, 1);
            _particle_reactive_light_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                       "particle_reactive_light.frag.spv", 1, 1);
            _capabilities.gpu_particles = true;
            _particles_available = true;
            _capabilities.particles = true;
            try {
                _particle_soft_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                 "particle_soft.frag.spv", /*uniform_buffers=*/1,
                                                                 /*samplers=*/2);
                _particle_soft_reactive_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                          "particle_soft_reactive.frag.spv", 1, 2);
                _particle_soft_light_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                       "particle_soft_light.frag.spv", 1, 2);
                _particle_soft_reactive_light_shader = GpuShader::from_embedded(
                    device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_reactive_light.frag.spv", 1, 2);
                _soft_particles_available = true;
                _capabilities.soft_particles = true;
            } catch (const std::exception& e) {
                KIN_LOG_INFO_F("render", "3D: soft particles not available",
                               (LogFields{{.name = "reason", .value = e.what()}}));
            }
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: particles not available", (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    if (_particles_available && _shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID) {
        try {
            _particle_shadow_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_shadow.vert.spv", 2, 0, 1);
            _particle_shadow_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_shadow.frag.spv", 3, 5);
            _particle_soft_shadow_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_shadow.frag.spv", 3, 5);
            _particle_reactive_shadow_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                        "particle_reactive_shadow.frag.spv", 3, 5);
            _particle_soft_reactive_shadow_shader = GpuShader::from_embedded(
                device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_reactive_shadow.frag.spv", 3, 5);
            _particle_cast_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_cast.frag.spv", 1, 1);
            _capabilities.particle_shadows = true;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: particle shadows not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
#endif
    try {
        // The camera's lens, film and grade (CameraEffects3D): the output's variant with them (two LUTs and the
        // adapted exposure's buffer, always bound).
        _post._output_effects_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output_effects.frag.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/4, /*storage_buffers=*/1);
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: the camera's lens, film and grade not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _post._output_dither_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                               "view_output_dither.frag.spv", /*uniform_buffers=*/1,
                                                               /*samplers=*/2);
        _sky_env_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "sky_env.frag.spv",
                                                   /*uniform_buffers=*/1, /*samplers=*/0);
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: image-based light from the sky not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // The cluster cut in compute (Scene3D::debug.gpu_culling): four compute pipelines over storage buffers, and buffers
    // that are storage and index or indirect arguments at once. Unsupported devices use the CPU cut.
    if (built("cluster_cull.comp.spv")) {
        {
            bool usable = true;
            for (const SDL_GPUBufferUsageFlags usage :
                 {SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                  SDL_GPU_BUFFERUSAGE_INDIRECT | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                  SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                  SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ,
                  SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ}) {
                const SDL_GPUBufferCreateInfo probe{.usage = usage, .size = 256, .props = 0};
                if (SDL_GPUBuffer* buffer = tracked_create_buffer(handle, &probe)) {
                    tracked_release_buffer(handle, buffer);
                } else {
                    usable = false;
                }
            }
            // The indirect draws carry the copy's slot as the argument's first instance and the vertex shader reads
            // instances[first + gl_InstanceIndex]: Vulkan's gl_InstanceIndex and Metal's instance_id include it,
            // Direct3D 12's SV_InstanceID does not (SDL_GPU promises nothing), so there every clustered copy would
            // take slot 0's transform. The cut stays on the CPU on any other driver.
            const std::string_view driver = device.driver_name();
            if (usable && driver != "vulkan" && driver != "metal") {
                usable = false;
                KIN_LOG_INFO_F("render",
                               "3D: cluster cut in compute off on this driver (its indirect draws' first instance "
                               "does not reach the vertex shader): the CPU cuts",
                               (LogFields{{.name = "driver", .value = std::string{driver}}}));
            }
            _gpu_clusters = usable;
        }
        _capabilities.gpu_driven_clusters = _gpu_clusters;
        // Occlusion culling (Lod3D::occlusion): the cut's second build, and the depth pyramid's two compute shaders
        // over R32F storage textures; it also uses the pre-pass's sampled depth and the point sampler.
        if (_gpu_clusters && _prepass_available &&
            SDL_GPUTextureSupportsFormat(handle, hiz_format, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
            _occlusion_available = true;
        }
        _capabilities.occlusion_culling = _occlusion_available;
        if (!_gpu_clusters) {
            KIN_LOG_INFO("render", "3D: cluster cut in compute not available on this device: the CPU cuts");
        }
    }
    {
        // Image-based light: compute filters an environment into mips; sampled
        // by direction, so u wraps and v stops at the poles.
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = SDL_GPU_FILTER_LINEAR;
        info.mag_filter = SDL_GPU_FILTER_LINEAR;
        info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        info.max_lod = 1000.0f;
        info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        _environment_sampler = SDL_CreateGPUSampler(handle, &info);
    }
    if (_shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID) {
        // Bilinear comparisons: each tap is itself four, softening the edge.
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = SDL_GPU_FILTER_LINEAR;
        info.mag_filter = SDL_GPU_FILTER_LINEAR;
        info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.enable_compare = true;
        info.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL; // reverse Z: lit where nothing nearer the sun
        _compare_sampler = SDL_CreateGPUSampler(handle, &info);
        try {
            _no_shadow = device.create_target_array(
                1, 1, 1, _shadow_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        } catch (const std::exception&) {
            _shadow_format = SDL_GPU_TEXTUREFORMAT_INVALID;
        }
    }
    // Spot lights and the shadows of lights that are not the sun (P3b): the light variants of the stock mesh shaders.
    // They sample two more depth arrays (the dummy `_no_shadow` where there is no map), and global illumination's
    // light on the view (G5; dummies where there is none), so they need the shadow format;
    // absent, and the features off (said once, when a scene asks).
    if (lighting && _area_dummy && _shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID && _no_shadow) {
        try {
            // (And the light grid's two storage buffers: its lights, its cells and their lists.)
            // (And the area lights' LTC tables and emitters, for their reflections.)
            _mesh_light_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_light.frag.spv",
                                                          /*uniform_buffers=*/3,
                                                          /*samplers=*/15, /*storage_buffers=*/5);
            _mesh_light_fog_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                              "mesh_light_fog.frag.spv", /*uniform_buffers=*/4,
                                                              /*samplers=*/16, /*storage_buffers=*/5);
            if (_mesh_velocity_shader) {
                _mesh_velocity_light_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity_light.frag.spv",
                                             /*uniform_buffers=*/3, /*samplers=*/15, /*storage_buffers=*/5);
                _mesh_velocity_light_fog_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity_light_fog.frag.spv",
                                             /*uniform_buffers=*/4, /*samplers=*/16, /*storage_buffers=*/5);
            }
            _lights_available = true;
            // Baked lighting's variants (Scene3D::baked_lighting): the light variants' layout, the bake's pages and
            // probes in the GI's first two samplers; the lightmapped vertex shaders read one more storage buffer.
            if (built("mesh_baked.frag.spv")) {
                try {
                    _lightmap_vertex =
                        GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_lightmap.vert.spv", 1, 0, 2);
                    if (_retained_enabled)
                        _lightmap_indexed_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                            "mesh_lightmap_indexed.vert.spv", 1, 0, 3);
                    if (_mesh_velocity_shader)
                        _velocity_lightmap_vertex = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_velocity_lightmap.vert.spv", 1, 0, 3);
                    const std::array<const char*, 4> baked{"mesh_baked.frag.spv", "mesh_baked_fog.frag.spv",
                                                           "mesh_velocity_baked.frag.spv",
                                                           "mesh_velocity_baked_fog.frag.spv"};
                    for (u32 i = 0; i < 4; ++i) {
                        if (i >= 2 && !_mesh_velocity_light_shader)
                            continue;
                        // (Six storage buffers: the light variants' five and the copies' probe light, KinProbeCopies.)
                        _baked_fragments[i] = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, baked[i],
                                                                       3 + (i & 1), 15 + (i & 1), 6);
                    }
                    auto none = std::make_shared<GpuBakedLighting3D>();
                    const std::array<u16, 4> black{};
                    const std::array<u16, 24> black6{};
                    none->pages = device.create_half_texture(1, 1, 1, false, black);
                    none->probes = device.create_half_texture(1, 1, 6, true, black6);
                    const std::array<f32, 8> nowhere{0, 0, 0, 0, -1, 0, 0, 0};
                    none->placements = device.create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nowhere.data(),
                                                            sizeof(nowhere));
                    _no_baked_lighting = std::move(none);
                    // The copies' probe light (probe_copies.comp) and a buffer with none in it (cover -1).
                    std::array<f32, 16> no_copy;
                    no_copy.fill(-1.0f);
                    _probe_copy_dummy = std::make_shared<GpuBuffer>(device.create_buffer(
                        SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, no_copy.data(), sizeof(no_copy)));
                    _baked_available = true;
                } catch (const std::exception& e) {
                    KIN_LOG_WARN_F("render", "3D: baked lighting unavailable",
                                   (LogFields{{.name = "reason", .value = e.what()}}));
                }
            }
            // Temporal anti-aliasing over retained tables (each row's matrix of the frame before after the visible
            // rows' indices): all of these, or TAA streams every copy as before.
            if (_retained_enabled && _mesh_velocity_light_shader && _prepass_velocity_vertex_shader &&
                _draw_materials_available) {
                try {
                    _velocity_indexed_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                        "mesh_velocity_indexed.vert.spv", 1, 0, 3);
                    _draw_material_velocity_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material_velocity.vert.spv", 1, 0, 3);
                    _prepass_velocity_indexed_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_indexed.vert.spv", 1, 0, 3);
                    if (_baked_available)
                        _velocity_lightmap_indexed_vertex = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_velocity_lightmap_indexed.vert.spv", 1, 0, 4);
                    const std::array<const char*, 4> names{"mesh_material_opaque_velocity.frag.spv",
                                                           "mesh_material_opaque_velocity_fog.frag.spv",
                                                           "mesh_material_opaque_velocity_light.frag.spv",
                                                           "mesh_material_opaque_velocity_light_fog.frag.spv"};
                    for (u32 i = 0; i < names.size(); ++i) // (mesh_material_opaque*.frag's resources)
                        _opaque_material_velocity_fragments[i] = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 2 + u32(i & 1) + u32(i >= 2),
                            (i >= 2 ? 15 : 10) + u32(i & 1), i >= 2 ? 6 : 1);
                    _taa_retained_available = true;
                } catch (const std::exception& e) {
                    KIN_LOG_WARN_F("render", "3D: retained instances under temporal anti-aliasing unavailable",
                                   (LogFields{{.name = "reason", .value = e.what()}}));
                }
            }
            // Merged draws with baked lighting (mesh_material_lightmap*.vert, mesh_material_opaque*_baked*.frag).
            if (_baked_available && _draw_materials_available && _taa_retained_available) {
                try {
                    _draw_material_lightmap_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material_lightmap.vert.spv", 1, 0, 3);
                    _draw_material_velocity_lightmap_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material_velocity_lightmap.vert.spv", 1, 0, 4);
                    const std::array<const char*, 4> names{"mesh_material_opaque_baked.frag.spv",
                                                           "mesh_material_opaque_baked_fog.frag.spv",
                                                           "mesh_material_opaque_velocity_baked.frag.spv",
                                                           "mesh_material_opaque_velocity_baked_fog.frag.spv"};
                    for (u32 i = 0; i < names.size(); ++i) // (mesh_material_opaque_light*.frag's resources)
                        _opaque_material_baked_fragments[i] = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 3 + (i & 1), 15 + (i & 1), 7);
                    _baked_materials_available = true;
                } catch (const std::exception& e) {
                    KIN_LOG_WARN_F("render", "3D: merged draws with baked lighting unavailable",
                                   (LogFields{{.name = "reason", .value = e.what()}}));
                }
            }
            // What the light variants bind where they read nothing: no screen-space reflections (their last storage
            // buffer) and no reflection array (binding 6, a 2D array: a one-layer white one, never a 2D texture).
            _ssr_dummy = std::make_shared<GpuBuffer>(
                _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, 64));
            if (!_white_maps) {
                static constexpr u8 white[4] = {255, 255, 255, 255};
                const u8* const layer = white;
                _white_maps = create_map_array({1, 1}, {&layer, 1});
            }
            _capabilities.local_shadows = true;
            _capabilities.max_point_lights = _capabilities.max_spot_lights = max_grid_lights;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: spot lights and local shadows not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    const auto offer = [&](const GpuShader& shader) {
        if (shader)
            _owner->_pipelines.offer(shader, shader.embedded_code(), /*keep=*/false);
    };
    for (const GpuShader* shader :
         {&_fragment_shader, &_mesh_fog_shader, &_mesh_light_shader, &_mesh_light_fog_shader, &_mesh_velocity_shader,
          &_mesh_velocity_fog_shader, &_mesh_velocity_light_shader, &_mesh_velocity_light_fog_shader})
        offer(*shader);
    for (const auto* shaders :
         {&_draw_material_fragments, &_opaque_material_fragments, &_opaque_material_velocity_fragments,
          &_opaque_material_baked_fragments, &_baked_fragments})
        std::ranges::for_each(*shaders, offer);
    _capabilities.surface_pass = _depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT && _vertex_shader && _fragment_shader;
    _capabilities.sun_shadow_pass =
        _shadow_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT && _shadow_shader && _shadow_vertex_shader;
    _capabilities.local_shadow_pass = _capabilities.sun_shadow_pass && _lights_available;
    _capabilities.material_inputs = bool(_vertex_shader && _fragment_shader);
    _capabilities.surface_stages = _capabilities.surface_pass;
    _capabilities.surface_particles = _capabilities.surface_pass && _particles_available;
    _capabilities.surface_soft_particles = _capabilities.surface_particles && _soft_particles_available;
    _capabilities.bloom_pass =
        _post._bloom_shader &&
        SDL_GPUTextureSupportsFormat(_device->handle(), hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    _capabilities.output_pass =
        _post._output_shader && SDL_GPUTextureSupportsFormat(_device->handle(), hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                                             SDL_GPU_TEXTUREUSAGE_SAMPLER);
    _capabilities.custom_bloom = _capabilities.bloom_pass && _capabilities.output_pass;
    _capabilities.camera_filter = _prepass_available && _capabilities.output_pass && _capabilities.bloom_pass;
    // ViewOptions3D::auto_exposure: the metering's two compute pipelines and the output's variants that read it.
    if (_capabilities.output_pass && built("view_output_auto.frag.spv")) {
        try {
            _post._output_auto_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output_auto.frag.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/2, /*storage_buffers=*/1);
            if (_post._output_dither_shader)
                _post._output_dither_auto_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output_dither_auto.frag.spv",
                                             /*uniform_buffers=*/1, /*samplers=*/2, /*storage_buffers=*/1);
            _capabilities.auto_exposure = bool(_post._output_auto_shader);
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: auto exposure not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
}

GpuRenderer3D::~GpuRenderer3D() {
#ifndef KIN_OMIT_GPU_PARTICLES
    if (_particle_simulate)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _particle_simulate);
    if (_particle_order_init)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _particle_order_init);
    if (_particle_order_merge)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _particle_order_merge);
    for (auto* pipeline : {_composition_gather, _composition_keys, _composition_args})
        if (pipeline)
            SDL_ReleaseGPUComputePipeline(_device->handle(), pipeline);
#endif
    release_gi_pipelines();
    if (_compare_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _compare_sampler);
    }
    if (_environment_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _environment_sampler);
    }
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (_glossy_pipeline)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _glossy_pipeline);
    if (_near_light_pipeline)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _near_light_pipeline);
#endif
    for (SDL_GPUComputePipeline* compute : {_probe_copy_pipeline,
                                            _filter_pipeline,
                                            _panorama_pipeline,
                                            _ssr_pipeline,
                                            _ssr_pyramid_pipeline,
                                            _ao_blur_chain_pipeline,
                                            _ao_blur_both_chain_pipeline,
                                            _gtao_pipeline,
                                            _gtao_chain_pipeline,
                                            _ao_chain_pipeline,
                                            _ao_blur_pipeline,
                                            _ao_blur_both_pipeline,
                                            _ao_upsample_pipeline,
                                            _contact_pipeline,
                                            _contact_blur_pipeline,
                                            _contact_blur_chain_pipeline,
                                            _fog_sun_pipeline,
                                            _taa_pipeline,
                                            _taau_pipeline,
                                            _taau_output_pipeline,
                                            _blur_prepare_pipeline,
                                            _blur_tiles_pipeline,
                                            _blur_neighbours_pipeline,
                                            _blur_gather_pipeline,
                                            _dof_focus_pipeline,
                                            _dof_prepare_pipeline,
                                            _dof_tiles_pipeline,
                                            _dof_spread_pipeline,
                                            _dof_gather_pipeline,
                                            _dof_combine_pipeline,
                                            _post._glow_down_pipeline,
                                            _post._glow_up_pipeline,
                                            _post._glow_flare_pipeline,
                                            _post._glow_streak_pipeline,
                                            _post._glow_compose_pipeline,
                                            _sss_scatter_pipeline,
                                            _gc_cull,
                                            _gc_scan,
                                            _gc_args,
                                            _gc_gather,
                                            _gc_cull_occ,
                                            _hiz_depth_pipeline,
                                            _hiz_reduce_pipeline,
                                            _post._exposure_histogram_pipeline,
                                            _post._exposure_adapt_pipeline,
                                            _morph_pipeline}) {
        if (compute) {
            SDL_ReleaseGPUComputePipeline(_device->handle(), compute);
        }
    }
    for (SDL_GPUComputePipeline* compute :
         {_fog_volume_pipeline, _fog_volume_integrate_pipeline, _fog_volume_depth_pipeline, _cloud_noise_pipeline,
          _clouds_trace_pipeline, _clouds_resolve_pipeline, _cloud_shadow_pipeline, _cloud_screen_pipeline,
          _cloud_weather_pipeline}) {
        if (compute) {
            SDL_ReleaseGPUComputePipeline(_device->handle(), compute);
        }
    }
    if (_cloud_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _cloud_sampler);
    }
    if (_point_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _point_sampler);
    }
    for (const auto& [key, sampler] : _samplers) {
        if (sampler) {
            SDL_ReleaseGPUSampler(_device->handle(), sampler);
        }
    }
}

} // namespace kin::gpu
