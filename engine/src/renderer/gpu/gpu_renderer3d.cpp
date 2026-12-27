#include "gpu_renderer3d.hpp"

#include "gpu_atmosphere3d.hpp"
#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_visibility3d.hpp"

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
#include "gpu_vulkan_timing.hpp"
#include "native_ray_shader.hpp"
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <kin/core/profile.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/frame_graph3d.hpp>
#include <optional>
#include <string>

namespace kin::gpu {

bool GpuRenderer3D::render_lit_by(IViewBackend3D& base, const Scene3D& scene, const IViewBackend3D& lit_by,
                                  RenderDebugStats3D& stats) {
    const auto* source = dynamic_cast<const GpuView3D*>(&lit_by);
    const bool gi = scene.global_illumination.enabled && source != &base;
    const bool borrow = gi && source && source->_gi.lit && source->_gi.irradiance;
    const GiBorrow lent{*this, borrow ? source : nullptr, gi && !borrow};
    return render(base, scene, stats);
}

void GpuRenderer3D::ensure_buffer(std::shared_ptr<GpuBuffer>& buffer, u32 bytes, u32 minimum,
                                  SDL_GPUBufferUsageFlags usage) {
    if (!buffer || buffer->size() < bytes) {
        const u32 size = std::max({bytes, buffer ? buffer->size() * 2 : 0u, minimum});
        buffer = std::make_shared<GpuBuffer>(_device->create_buffer(usage, nullptr, size));
    }
}

void GpuRenderer3D::resume_2d() {
    _owner->_batch.begin(_owner->current_target(), _owner->_clear_color, /*do_clear=*/false);
}

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
void GpuRenderer3D::select_ray_shadow(FrameCtx& ctx) {
    auto& view = *ctx.view;
    const auto& scene = ctx.scene;
    const auto& options = scene.lights.ray_query_shadow;
    auto& stats = ctx.stats;
    stats.ray_shadow_active = false;
    stats.ray_shadow_blas_fast_build = false;
    stats.ray_shadow_fallback.clear();
    stats.ray_shadow_blas_builds = stats.ray_shadow_tlas_builds = 0;
    stats.ray_shadow_native_bytes = stats.ray_shadow_peak_native_bytes = 0;
    stats.ray_shadow_buffer_allocations = stats.ray_shadow_buffer_frees = 0;
    stats.ray_shadow_blas_creations = stats.ray_shadow_tlas_creations = 0;
    stats.ray_shadow_descriptor_sets = stats.ray_shadow_slot_reuses = 0;
    if (!options.enabled) {
        if (view._ray_scene)
            view._ray_scene->clear();
        view._ray_visibility = {};
        return;
    }
    auto& reason = stats.ray_shadow_fallback;
    try {
        const auto require = [](bool value, const char* why) {
            if (!value)
                throw std::runtime_error(why);
        };
        require(SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()), "kin.vulkan.rt.enabled", false),
                "native ray queries were not enabled on this device");
        require(!scene.taa.enabled && view._samples == 1 && view.extent() == view._size,
                "ray shadows require a full-size single-sample unjittered view");
        require(_prepass_available && _ao_depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                "ray shadows require sampled D32F depth and RG16F normals");
        const auto area = scene.lights.shadow_area.size();
        require(ctx.sun_shines && scene.lights.sun_shadow_strength > 0 && area.x > 0 && area.y >= 0 && area.z > 0,
                "sun shadows are inactive or the shadow area is empty");
        require(!scene.global_illumination.enabled && !_gi_borrowed && !scene.fog.enabled && scene.decals().empty(),
                "ray shadows do not yet support GI, fog or decals");
        require(scene.portals.empty(), "linked portals require the raster sun shadow maps");
        const auto* overlay = scene.overlay_if_any();
        require(!overlay ||
                    (overlay->draws().empty() && overlay->particle_draws().empty() && !overlay->weather.active()),
                "ray shadows do not yet support overlay receivers");
        require(scene.particle_draws().empty() && !scene.weather.active(),
                "ray shadows do not yet support particle receivers");
        for (const auto& draw : scene.draws())
            require(!draw.count ||
                        (draw.material.blend == Blend3D::Opaque && !draw.material.shader && !draw.material.surface),
                    "ray shadows require stock opaque receivers");
        const NativeRayShadow shadow{.camera = scene.camera,
                                     .toward_light = scene.lights.sun.direction,
                                     .max_distance = options.max_distance,
                                     .normal_offset = options.normal_offset,
                                     .min_distance = options.min_distance};
        if (!NativeRayScene::validate_shadow(view._size, shadow, reason))
            throw std::runtime_error(reason);
        if (!view._ray_scene || view._ray_budget != options.max_native_bytes ||
            view._ray_fast_build != options.blas_fast_build) {
            view._ray_scene.reset();
            view._ray_scene = std::make_unique<NativeRayScene>(
                *_device, native_ray_shader("shadow.comp.spv"),
                NativeRaySceneLimits{.bytes = options.max_native_bytes, .blas_fast_build = options.blas_fast_build});
            view._ray_budget = options.max_native_bytes;
            view._ray_fast_build = options.blas_fast_build;
        }
        if (!view._ray_scene->prepare(scene, reason))
            throw std::runtime_error(reason);
        if (!view._ray_scene->recordable(reason))
            throw std::runtime_error(reason);
        require(ensure_ao_targets(view, scene.ambient_occlusion.half_resolution, ctx.ao_wanted, false, false),
                "ray shadow receiver attachments could not be allocated");
        if (!view._ray_visibility || view._ray_visibility.width() != unsigned(view._size.x) ||
            view._ray_visibility.height() != unsigned(view._size.y))
            view._ray_visibility =
                _device->create_target(view._size.x, view._size.y, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        ctx.ray_shadow = true;
        ctx.contact_wanted = false; // the full RT visibility replaces the short screen-space march
        const auto native = view._ray_scene->stats();
        stats.ray_shadow_blas_fast_build = native.blas_fast_build;
        stats.ray_shadow_blas_builds = native.blas_builds;
        stats.ray_shadow_tlas_builds = native.tlas_builds;
        stats.ray_shadow_native_bytes = native.native_bytes;
        stats.ray_shadow_peak_native_bytes = native.peak_native_bytes;
        stats.ray_shadow_buffer_allocations = native.buffer_allocations;
        stats.ray_shadow_buffer_frees = native.buffer_frees;
        stats.ray_shadow_blas_creations = native.blas_creations;
        stats.ray_shadow_tlas_creations = native.tlas_creations;
        stats.ray_shadow_descriptor_sets = native.descriptor_sets;
        stats.ray_shadow_slot_reuses = native.slot_reuses;
    } catch (const std::exception& e) {
        reason = e.what();
        if (view._ray_scene)
            view._ray_scene->clear();
        view._ray_visibility = {};
    }
}
#endif

void GpuRenderer3D::setup_frame(FrameCtx& ctx) {
    _cutout_time = ctx.scene.time;
    // (The time of the view's frame before, for a moving surface's previous position: its first frame has none.)
    if (!ctx.view->_offset_clock_seen) {
        ctx.view->_offset_clock[0] = ctx.view->_offset_clock[1] = ctx.scene.time;
        ctx.view->_offset_clock_seen = true;
    } else if (ctx.scene.time != ctx.view->_offset_clock[0]) {
        ctx.view->_offset_clock[1] = ctx.view->_offset_clock[0];
        ctx.view->_offset_clock[0] = ctx.scene.time;
    }
    _offset_time[0] = ctx.view->_offset_clock[0];
    _offset_time[1] = ctx.view->_offset_clock[1];
    _offset_eye = ctx.scene.camera.position;
    _offset_forward = ctx.scene.camera.forward();
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const Vec2i camera_size = view->upscaled() ? view->size() : view->extent();
    ctx.aspect = static_cast<f32>(camera_size.x) / static_cast<f32>(camera_size.y);
    const Scene3D* overlay = scene.overlay_if_any();
    ctx.scenes = {&scene, !ctx.geometry_only && overlay && !overlay->draws().empty() ? overlay : nullptr};
    for (u32 s = 0; s < 2; ++s) {
        if (ctx.scenes[s]) {
            ctx.view_projections[s] = ctx.scenes[s]->camera.view_projection(ctx.aspect);
            ctx.frustums[s] = ctx.whole_frustums[s] = frustum_of(ctx.view_projections[s]);
            const Camera3D& camera = ctx.scenes[s]->camera;
            if (const f32 n = length(camera.clip_plane.xyz()); camera.clipped() && n > 0 && std::isfinite(n))
                ctx.frustums[s].planes[ctx.frustums[s].count++] = {camera.clip_plane.x / n, camera.clip_plane.y / n,
                                                                   camera.clip_plane.z / n, camera.clip_plane.w / n};
        }
    }
    // Every pass of this render, the overlay's too, reads mipmapped textures with the scene's anisotropy and mip bias.
    _anisotropy = std::clamp(scene.anisotropy, 1u, _capabilities.max_anisotropy);
    _lod_bias = _capabilities.texture_lod_bias && std::isfinite(scene.texture_lod_bias)
                    ? static_cast<i32>(
                          std::lround(std::clamp(scene.texture_lod_bias +
                                                     (view->upscaled() ? std::log2(view->_options.render_scale) : 0.0f),
                                                 -2.0f, 2.0f) *
                                      16.0f))
                    : 0;

    // Baked lighting where it can be drawn: Baked lights are then not drawn (their light is in the bake).
    ctx.baked = ctx.geometry_only ? nullptr : baked_lighting(scene);
    const bool sun_drawn = !(ctx.baked && scene.lights.sun.bake == LightBake3D::Baked);
    if (ctx.geometry_only || ctx.surface_only) {
        ctx.sun_shines =
            sun_drawn && scene.lights.sun.color.r + scene.lights.sun.color.g + scene.lights.sun.color.b > 0;
        _gpu_markers = scene.debug.gpu_pass_markers;
        ctx.drawn = ctx.view_projections;
        ctx.main_projection = scene.camera.projection_matrix(ctx.aspect);
        stats.samples = 1;
        return;
    }

    // A sun with no colour lights nothing and casts nothing: no shadow map, no contact shadows.
    ctx.sun_shines = sun_drawn && scene.lights.sun.color.r + scene.lights.sun.color.g + scene.lights.sun.color.b > 0.0f;
    // Contact shadows are the sun's shadow: they fade with sun_shadow_strength (in the shader, through the lights
    // variant), and at 0 there is nothing to march for.
    const bool contact = scene.contact_shadows.enabled && ctx.sun_shines && scene.lights.sun_shadow_strength > 0.0f;
    ensure_effect_pipelines(*view, scene, contact);
    choose_temporal(ctx);
    ctx.ao_wanted = scene.ambient_occlusion.enabled && _capabilities.ambient_occlusion;
    ctx.contact_wanted = contact && _capabilities.contact_shadows;
    if (scene.ambient_occlusion.enabled && !ctx.ao_wanted)
        warn_once(_ao_warned, "3D: ambient occlusion asked for, but this device cannot do it: off");
    if (contact && !ctx.contact_wanted)
        warn_once(_contact_warned, "3D: contact shadows asked for, but this device cannot do it: off");
    // The velocity comes from the main pass when nothing else needs a pre-pass (prepass() decides, as it knows the
    // frame's draws); the pre-pass's targets are made here only for what does.
    _gpu_markers = scene.debug.gpu_pass_markers;
    // Soft particles read the pre-pass's depth: it is made for them where nothing else needs it (and the velocity then
    // comes from it).
    ctx.soft_particles = _soft_particles_available && _prepass_available && scene_has_soft_particles(scene);
    // Global illumination's probes are read on what the pre-pass drew (gi_resolve).
    const bool gi_wanted =
        scene.global_illumination.enabled && scene.global_illumination.probes.enabled && _gi_available && !_gi_off;
    // The fog's sunlit share (Fog3D::sun_shadows) is walked on what the pre-pass drew.
    const Fog3D& asked_fog = scene.fog;
    // (Added to a float picture: without one, the pre-pass they need is not drawn for them.)
    const bool float_picture = ctx.taa || view->_hdr;
    ensure_fog_and_reflections(scene, float_picture);
    ctx.fog_sun_wanted = float_picture && _fog_sun_pipeline && _fog_available && asked_fog.enabled &&
                         asked_fog.sun_shadows && asked_fog.sun_scatter > 0.0f && asked_fog.max_opacity > 0.0f &&
                         (asked_fog.density > 0.0f || asked_fog.height_density > 0.0f) &&
                         scene.camera.projection == Projection3D::Perspective &&
                         scene.lights.sun_shadow_strength > 0.0f && scene.lights.shadow_area.size().x > 0.0f;
    // The lights' light in the fog (Fog3D::volumetric) is added at the depth the pre-pass drew.
    ctx.fog_volume_wanted =
        float_picture && _fog_volume_pipeline && _fog_available && fog_volume_possible(asked_fog, scene.camera);
    // The clouds' shadow, of a sun over the horizon: on the surfaces the pre-pass draws (which it needs).
    ctx.cloud_shadow_wanted = !ctx.surface_only && _cloud_shadow_pipeline && _clouds_trace_pipeline &&
                              clouds_possible(scene.clouds, scene.camera) && scene.clouds.shadows &&
                              scene.clouds.shadow_strength > 0.0f && scene.lights.sun.direction.y > 0.0f &&
                              scene.lights.sun.color.r + scene.lights.sun.color.g + scene.lights.sun.color.b > 0.0f;
    // A volume that holds the sun's in-scattering, through its shadow, does the walk's work.
    if (ctx.fog_volume_wanted && asked_fog.volumetric.sun_and_moon) {
        ctx.fog_sun_wanted = false;
    }
    if (!ctx.fog_sun_wanted && view->_fog_sun) {
        view->_fog_sun = {};
    }
    if (!ctx.fog_volume_wanted && view->_fog_volume_sum) {
        view->_fog_volume = {};
        view->_fog_volume_sum = {};
        view->_fog_volume_reach = {};
        view->_fog_volume_valid = false;
        view->_fog_volume_cells = {};
    }
    // Screen-space reflections trace through what the pre-pass drew, for the light variants (as the probes').
    ctx.ssr_wanted = scene.ssr.enabled && _ssr_pipeline && _ssr_dummy && _prepass_available && _lights_available &&
                     scene.camera.projection == Projection3D::Perspective;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // Mixed views keep their normal raster lighting and the single-sample depth/normal prepass, even under MSAA.
    if (ctx.ssr_wanted && scene.ssr.native_ray_query) {
        const auto& l = scene.lights;
        ctx.hybrid_reflections =
            view->_samples != 1 || scene.fog.enabled || scene.sky.enabled || l.environment || !l.points.empty() ||
            !l.spots.empty() || l.fill.color.r != 0 || l.fill.color.g != 0 || l.fill.color.b != 0 ||
            std::ranges::any_of(scene.draws(), [](const auto& draw) {
                return draw.count &&
                       (draw.skinned || draw.mesh.skinned() || draw.mesh.morph_target_count() ||
                        draw.material.surface || draw.material.shader || draw.material.blend == Blend3D::Alpha);
            });
    }
#endif
    if (!ctx.ssr_wanted && view->_ssr_buffer) {
        view->_ssr_buffer.reset();
        view->_ssr_seen = false;
    }
    // Subsurface scattering: its materials' profiles (distinct radii, 16 at most), and whether it runs: a float picture
    // (HDR or TAA), the pre-pass's depth in the main pass's format (the subsurface pass draws over it).
    // (Found once for each of a few scenes at their draws' revision: not every draw's material read every render.)
    ctx.sss_profile_count = 0;
    if (_capabilities.subsurface && (ctx.taa || view->_hdr) && _ao_depth_format == _depth_format) {
        auto found = std::ranges::find_if(_sss_scans, [&](const SubsurfaceScan& scan) {
            return scan.identity == scene.draw_identity() && scan.revision == scene.draw_revision();
        });
        if (found == _sss_scans.end()) {
            found = _sss_scans.begin() + (_sss_scan_next++ % _sss_scans.size());
            *found = {scene.draw_identity(), scene.draw_revision()};
            for (const Scene3D::Draw& draw : scene.draws())
                if (subsurface_material(draw.material))
                    (void)subsurface_profile(found->profiles, found->count, draw.material.subsurface_radius);
        }
        ctx.sss_profiles = found->profiles;
        ctx.sss_profile_count = found->count;
    }
    ctx.sss_wanted = ctx.sss_profile_count > 0 && ensure_subsurface_pipeline();
    stats.subsurface_profiles = ctx.sss_profile_count;
    const bool needs_prepass = view->_post.filter || ctx.ao_wanted || ctx.contact_wanted ||
                               scene.lod.occlusion.enabled || ctx.soft_particles || gi_wanted || ctx.fog_sun_wanted ||
                               ctx.fog_volume_wanted || ctx.ssr_wanted || ctx.sss_wanted;
    setup_temporal(ctx, needs_prepass);
    // The sky and the fog, where the device made their shaders.
    ctx.sky = scene.sky.enabled;
    if (ctx.sky && !_sky_available) {
        warn_once(_sky_warned, "3D: the sky asked for, but this device's shaders for it were not made: off");
        ctx.sky = false;
    }
    const Fog3D& fog = scene.fog;
    ctx.fog = fog.enabled && (fog.density > 0.0f || fog.height_density > 0.0f) && fog.max_opacity > 0.0f;
    if (ctx.fog && !_fog_available) {
        warn_once(_fog_warned, "3D: fog asked for, but this device's shaders for it were not made: off");
        ctx.fog = false;
    }
    fog_under_clouds(ctx);
}

void GpuRenderer3D::begin_commands(FrameCtx& ctx) {
    RenderDebugStats3D& stats = ctx.stats;
    ctx.environment = dynamic_cast<GpuEnvironment3D*>(ctx.scene.lights.environment.backend().get());
    if (ctx.environment && (!_filter_pipeline || !ctx.environment->specular)) {
        ctx.environment = nullptr;
    }

    // The 2D draws so far first; the passes record between them and the next.
    _owner->ensure_frame();
    _owner->flush_to_frame();
    ctx.commands = _owner->_frame->command_buffer();
    ctx.storage = _instances ? _instances->handle() : nullptr;
    ctx.joints = _joints ? _joints->handle() : nullptr;
    ctx.joint_offsets = _joint_offsets ? _joint_offsets->handle() : nullptr;
    SDL_GPUCommandBuffer* commands = ctx.commands;

    // Lights3D::sky_lights_scene: the environment is the sky's, made again when the sky has moved.
    if (!ctx.surface_only)
        sky_environment(ctx);
    ctx.sky_pass = ctx.sky && (ctx.scene.sky.mode == SkyMode3D::Procedural || ctx.environment != nullptr);

    // An environment used for the first time: its filtered copies, once.
    if (ctx.environment && !ctx.environment->filtered) {
        filter_environment(commands, *ctx.environment);
        ++stats.environment_prefilters;
    }
    prepare_reflections(ctx);

    // Without shadows the shader still samples a map: one that is all far.
    if ((!ctx.shadows || ctx.lights_variant) && _no_shadow && !_no_shadow_cleared) {
        const SDL_GPUDepthStencilTargetInfo clear = depth_target(_no_shadow.handle(), SDL_GPU_STOREOP_STORE);
        if (SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &clear)) {
            SDL_EndGPURenderPass(pass);
            _no_shadow_cleared = true;
        }
    }
}

detail::FrameConfig3D GpuRenderer3D::frame_config(const GpuView3D& view, const Scene3D& scene,
                                                  detail::FrameConfig3D config) const {
    config.size = view.size();
    config.shading = view._size;
    config.linear = view._hdr || config.velocity;
    config.bloom = bool(view._post._bloom_a);
    config.exposure = view._hdr && view._options.auto_exposure.enabled && view._output_format != hdr_format &&
                      _capabilities.auto_exposure;
    config.custom_bloom = bool(view._post.custom_bloom);
    config.filter = bool(view._post.filter);
    config.before_temporal = view._post.before_temporal;
    config.borrowed_gi = _gi_borrowed != nullptr;
    config.shadow_cache = scene.lights.cache_shadows;
    config.clouds = _clouds_trace_pipeline && _clouds_apply_shader && clouds_possible(scene.clouds, scene.camera);
    config.geometry = _prepass_available && (config.geometry || config.filter || config.gi || config.borrowed_gi ||
                                             config.ssr || config.fog_volume);
    config.depth =
        _ao_depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT ? TextureFormat::Depth32Float : TextureFormat::Depth24Unorm;
    return config;
}

bool GpuRenderer3D::prepare_frame_plan(GpuView3D& view, const detail::FrameConfig3D& config, bool reference) {
    if (!view._frame_plan.prepare(config, reference)) {
        _refusal = "could not compile the 3D frame graph";
        return false;
    }
    if (view._hdr && view._options.auto_exposure.enabled && view._output_format != hdr_format &&
        !_capabilities.auto_exposure)
        warn_once(_post._auto_exposure_warned, "3D: auto exposure asked for, but this device cannot do it: off");
    const auto& frame = view._frame_plan.current();
    auto& scratch = view._post._bloom_b;
    if (frame.bloom_scratch_slot == graph_no_slot) {
        if (scratch)
            scratch = {};
        return true;
    }
    const auto size = frame.graph->slots[frame.bloom_scratch_slot].size;
    if (!scratch || scratch.width() != static_cast<u32>(size.x) || scratch.height() != static_cast<u32>(size.y)) {
        try {
            scratch = _post.linear_target(size);
        } catch (const std::exception&) {
            _refusal = "could not allocate the stock bloom scratch target";
            return false;
        }
    }
    return true;
}

bool GpuRenderer3D::render(IViewBackend3D& base, const Scene3D& scene, RenderDebugStats3D& stats) {
    return render_scene(base, scene, stats, nullptr);
}
bool GpuRenderer3D::render_scene(IViewBackend3D& base, const Scene3D& scene, RenderDebugStats3D& stats,
                                 GpuPreparedScene3D* prepared) {
    KIN_PROFILE_SCOPE("render3d.scene");
    struct CountWaits { // on every way out
        RenderDebugStats3D& stats;
        const GpuDevice& device;
        u64 before = device.idle_waits();
        ~CountWaits() { stats.device_waits = static_cast<u32>(device.idle_waits() - before); }
    } count_waits{stats, *_device};
    collect_mesh_buffers();
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !view->_resolved || !view->_resolved->texture().belongs_to(_device->handle()) || !_vertex_shader ||
        !_fragment_shader) {
        return false;
    }
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    ++view->_gpu_render_serial;
    stats.native_gpu_timing_count = 0;
    stats.ray_reflections_active = stats.ray_reflections_shared = false;
    stats.ray_reflections_hybrid = false;
    stats.ray_reflection_instances = stats.ray_reflection_proxies = 0;
    stats.ray_glossy_active = stats.ray_glossy_history = false;
    if (!scene.ssr.enabled || !scene.ssr.native_ray_query || !scene.ssr.native_glossy || !scene.taa.enabled) {
        view->_glossy_material = {};
        view->_glossy_current.reset();
        view->_glossy_previous.reset();
        view->_glossy_serial = 0;
    }
    stats.ray_reflections_blas_builds = stats.ray_reflections_tlas_builds = stats.ray_reflections_native_bytes = 0;
    stats.ray_reflections_fallback.clear();
    stats.ray_near_active = stats.ray_near_history = false;
    stats.ray_near_fallback.clear();
    const auto& illumination = scene.global_illumination;
    const bool near_light = illumination.enabled && illumination.probes.native_near_reach > 0;
    if (!near_light) {
        auto& gi = view->_gi;
        gi.near_light = {};
        gi.near_rays.reset();
        gi.near_current.reset();
        gi.near_previous.reset();
        gi.near_serial = 0;
        gi.near_lit = false;
    }
    const bool ray_reflections = scene.ssr.enabled && scene.ssr.native_ray_query;
    if (!ray_reflections && !near_light)
        view->_reflection_scene.reset();
    if (ray_reflections)
        stats.ray_reflections_fallback = "reflection prepass unavailable";
    stats.ray_gi_active = false;
    stats.ray_gi_counting_active = false;
    stats.ray_gi_adaptive_active = false;
    stats.ray_gi_wake_epoch = stats.ray_gi_classification_slots = 0;
    stats.ray_gi_query_count = 0;
    stats.ray_gi_query_dropped = 0;
    if (view->_gi_query_log) {
        // Nonblocking. Dispatch owners can also publish after their scene cache has been replaced.
        _device->retire_native();
        if (view->_gi.ray_scene)
            view->_gi.ray_scene->collect_probe_queries();
        stats.ray_gi_query_count = view->_gi_query_log->take(stats.ray_gi_queries);
        stats.ray_gi_query_dropped = view->_gi_query_log->dropped;
    }
    stats.ray_gi_fallback.clear();
    stats.ray_gi_blas_builds = stats.ray_gi_tlas_builds = stats.ray_gi_native_bytes = 0;
    stats.ray_gi_allocations = stats.ray_gi_frees = stats.ray_gi_as_creations = stats.ray_gi_descriptor_sets = 0;
    if ((!scene.global_illumination.enabled || !scene.global_illumination.probes.enabled ||
         !scene.global_illumination.probes.native_ray_query) &&
        view->_gi.ray_scene) {
        view->_gi.probes_valid = false;
        view->_gi.ray_selected = false;
        view->_gi.ray_scene.reset();
    }
    stats.native_gpu_timing_supported = false;
    stats.native_gpu_timing_error.clear();
#endif
    // Only a completed render that resolved GI can supply the next render's lighting history. This also covers
    // failed geometry/main passes and successful renders with GI disabled, before TAA advances its own history.
    struct GiHistoryFrame {
        GpuView3D::Gi& gi;
        bool resolved = false;
        ~GiHistoryFrame() {
            if (!resolved)
                gi.has_last = false;
        }
    } gi_history{view->_gi};
    // The 2D pipeline's colour format changed (set_color_space): the view follows.
    if (view->_output_format != _owner->_target_format && !make_targets(*view)) {
        return false;
    }
    // A part asked for (set_render_size) of a scene whose passes need whole targets: the whole, then.
    if (view->extent() != view->_size &&
        !renders_part(*view, scene, scene.global_illumination.enabled && !_gi_borrowed && !_gi_off)) {
        warn_once(_part_warned, "3D: part of a view asked for (View3D::set_render_size) with a scene that cannot "
                                "render a part (Renderer3D::can_render_part): the whole rendered");
        view->_extent = {};
    }
    // Before anything asks whether there is global illumination, as making its pipelines may find that there is not.
    if (scene.global_illumination.enabled && !_gi_off && !gi_unread(scene)) {
        ensure_gi_pipelines();
    }
    // The GI scene's stand-ins for surface materials it has none of yet, drawn before this render's passes (each a
    // render of its own into the frame's commands).
    bake_gi_proxies(scene);
    const std::size_t pipelines_before = _owner->_pipelines.size();
    u64 input_signature = 0;
    const std::array material_outputs{view->texture()};
    struct Refused { // this render's only: they point into its scene
        std::vector<const Scene3D::Draw*>& draws;
        ~Refused() { draws.clear(); }
    } refused{_refused_draws};
    if (!validate_material_inputs(scene, material_outputs, &input_signature, &_refused_draws))
        return false;
    if (!_refused_draws.empty() && !_refused_warned) {
        _refused_warned = true;
        KIN_LOG_WARN_F("render", "3D: draws left out of a render",
                       (LogFields{{.name = "reason", .value = _refusal ? _refusal : ""},
                                  {.name = "draws", .value = std::to_string(_refused_draws.size())}}));
    }
    _refusal = nullptr;
    // A material whose map is this view's picture (a mirror's or a portal's, drawn into its own view) reads white here.
    struct DrawnPicture {
        SDL_GPUTexture*& slot;
        ~DrawnPicture() { slot = nullptr; }
    } drawn_picture{_drawn_picture};
    if (const auto* own = dynamic_cast<const GpuTextureBackend*>(view->texture().backend().get());
        own && own->texture())
        _drawn_picture = own->texture().handle();
    FrameCtx ctx{view, scene, stats};
    ctx.input_signature = input_signature;
    ctx.prepared = prepared;
    if (prepared && !preparation_live(prepared->frame))
        return false;
    // Where every lit material takes the bake's light in place of the GI's, the GI is made for nothing: off.
    std::optional<GiBorrow> unread;
    if (scene.global_illumination.enabled && !_gi_off && gi_unread(scene)) {
        warn_once(_gi_unread_warned, "3D: global illumination is on in a scene with baked lighting that every material "
                                     "in it reads: not made (exact emitters light nothing but through the bake)");
        unread.emplace(*this, nullptr, true);
    }
    setup_frame(ctx);
    if (view->upscaled() && !ctx.taa) {
        _refusal = "the view shades at a lower resolution (ViewOptions3D::render_scale), which needs temporal "
                   "anti-aliasing (Scene3D::taa)";
        return false;
    } // (a scaled view must reconstruct; never silently publish a low-resolution fallback)
    // The multisampled colour and the depth the main pass draws into: TAA (and motion blur) draws into its own.
    if (!ctx.taa && !ensure_drawn_targets(*view)) {
        _refusal = "the view's colour and depth could not be made";
        return false;
    }
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    select_ray_shadow(ctx);
    select_ray_gi(*view, scene, stats);
#endif
    if (!scene.decals().empty()) {
        ctx.decals = _capabilities.decals && _prepass_available;
        if (!ctx.decals)
            warn_once(_decals_warned, "3D: decals asked for, but this device cannot draw them: not drawn");
    }
    prepare_decals(ctx);
    ctx.portal_sun = portal_sun_plan(scene, scene.lights.shadow_resolution);
    fit_sun_shadow(ctx);
    choose_point_lights(ctx);
    choose_local_lights(ctx);
    ctx.lights_variant = ctx.lights_variant || ctx.baked; // (the bake is read by the light variants only)
    build_light_grid(ctx);
    cull_and_upload(ctx);
    prepare_particles(ctx);
    ctx.shadow_history = ctx.taa && std::ranges::any_of(_particle_batches, [](const auto& batch) {
                             return batch.look.receives_shadow && batch.look.lit > 0;
                         });
    order_draws(ctx);
    build_local_shadows(ctx);
    ctx.sun_shadow_cached = ctx.shadows && shadow_unchanged(ctx);
    upload_particle_casts(ctx);
    // Only stock mesh shaders define the main pass's velocity output. Colour-only particle/custom shaders must
    // stay off that attachment: masking an undefined shader output does not preserve it on every backend.
    ctx.main_velocity =
        ctx.taa && !view->_post.filter && !ctx.ao_wanted && !ctx.contact_wanted && !ctx.occlusion &&
        !ctx.soft_particles && !ctx.sss_wanted && !ctx.fog_sun_wanted && !ctx.fog_volume_wanted && !ctx.decals &&
        !ctx.ssr_wanted && !ctx.cloud_shadow_wanted && _particle_batches.empty() &&
        std::none_of(_refs.begin(), _refs.end(), [](const DrawRef& ref) { return ref.mesh->previous != nullptr; }) &&
        _previous && view->_ao_normals.format() == hdr_format &&
        std::none_of(_refs.begin(), _refs.end(),
                     [](const DrawRef& ref) { return ref.draw->material.shader.backend() != nullptr; });
    const auto config =
        frame_config(*view, scene,
                     {.geometry = (ctx.taa && !ctx.main_velocity) || ctx.ao_wanted || ctx.contact_wanted ||
                                  ctx.ray_shadow || ctx.soft_particles || ctx.fog_sun_wanted || ctx.decals ||
                                  ctx.dof_prepass || ctx.sss_wanted || ctx.cloud_shadow_wanted,
                      .velocity = ctx.taa,
                      .gi = scene.global_illumination.enabled && scene.global_illumination.probes.enabled &&
                            _gi_available && !_gi_off,
                      .ssr = ctx.ssr_wanted,
                      .fog_volume = ctx.fog_volume_wanted});
    if (!prepare_frame_plan(*view, config, scene.debug.graph_reference))
        return false;
    const auto& frame = view->_frame_plan.current();
    stats.graph_reused = view->_frame_plan.reused;
    stats.graph_plan = frame.graph;
    const auto& plan = *frame.graph;
    stats.graph_compile_ms = view->_frame_plan.compile_ms;
    stats.graph_passes = static_cast<u32>(plan.order.size());
    stats.graph_culled_passes = plan.culled_passes;
    begin_commands(ctx);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (scene.debug.native_gpu_timestamps) {
        try {
            if (!view->_gpu_timer)
                view->_gpu_timer = std::make_shared<NativeGpuTimer>(*_device);
            view->_gpu_timer->collect(stats);
            ctx.gpu_timestamps = view->_gpu_timer->begin(*_owner->_frame, view->_gpu_render_serial);
        } catch (const std::exception& e) {
            stats.native_gpu_timing_error = e.what();
        }
    }
#endif
    probe_copies_pass(ctx);
    struct Resume2D { // on every way out: the 2D draws that follow go on in this frame
        GpuRenderer3D& renderer;
        ~Resume2D() { renderer.resume_2d(); }
    } resume{*this};
    GpuPostFrame3D post{view->_post, view->_options, view->_resolved->texture(), scene.debug.graph_reference};
    const GpuTexture* bloom = nullptr;
    bool metered = false;
    const auto picture = [&]() -> const GpuTexture& { return ctx.shown ? *ctx.shown : view->_scene; };
    using detail::FrameStage3D;
    const auto record = [&](FrameStage3D stage) -> bool {
        switch (stage) {
        case FrameStage3D::Clusters: {
            cluster_pass_gpu(ctx, ctx.occlusion ? 1 : 0);
            return true;
        }
        case FrameStage3D::LocalShadows: {
            return local_shadow_pass(ctx) && portal_shadow_pass(ctx);
        }
        case FrameStage3D::GiScene: {
            record_gi_scene(ctx);
            return true;
        }
        case FrameStage3D::GiProbes: {
            record_gi_probes(ctx);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
            if (view->_gi.ray_selected && !stats.ray_gi_fallback.empty())
                return false;
#endif
            return true;
        }
        case FrameStage3D::SunShadow: {
            const bool ok = shadow_pass(ctx);
            stats.lights_variant = ctx.lights_variant;
            return ok;
        }
        case FrameStage3D::Clouds: {
            ctx.clouds_ready = clouds(ctx);
            return true;
        }
        case FrameStage3D::Prepass: {
            prepass(ctx);
            stats.taa_main_velocity = ctx.main_velocity;
            return true;
        }
        case FrameStage3D::ScreenSpace:
            screen_space(ctx);
            if (ctx.ray_shadow && !ctx.contacted) {
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                if (stats.ray_shadow_fallback.empty())
                    stats.ray_shadow_fallback = "ray shadow receiver or native recording failed";
#endif
                return false;
            }
            return true;
        case FrameStage3D::Occluders: {
            if (ctx.occlusion && !ctx.occlusion_second)
                occluder_pass(ctx);
            return true;
        }
        case FrameStage3D::OverlayVelocity: {
            overlay_velocity(ctx);
            return true;
        }
        case FrameStage3D::Subsurface: {
            // Subsurface scattering: its materials' scattered light, spread, before the main pass adds it back.
            ctx.sss_scattered = ctx.sss_wanted && subsurface_pass(ctx);
            return true;
        }
        case FrameStage3D::CloudsTrace: {
            ctx.clouds = clouds_trace(ctx);
            return true;
        }
        case FrameStage3D::Main: {
            ctx.subsurface_mode = ctx.sss_scattered ? 1u : 0u;
            const bool drawn = main_pass(ctx);
            ctx.subsurface_mode = 0;
            return drawn;
        }
        case FrameStage3D::FogSun: {
            if (ctx.fog_sun && !ctx.fog_sun_applied)
                fog_sun_apply(ctx);
            if (ctx.fog_volume && !ctx.fog_volume_applied)
                fog_volume_apply(ctx);
            return true;
        }
        case FrameStage3D::CameraFilter: {
            if (!ctx.geometry_ready)
                return false;
            // resolve_history moves this frame's velocity and normals into the previous-frame slot.
            const auto& normal = ctx.taa && !config.before_temporal ? view->_taa_motion : view->_ao_normals;
            if (!_post.filter(ctx.commands, view->_post, picture(), view->_ao_depth, normal))
                return false;
            ctx.shown = &view->_post.filtered;
            return true;
        }
        case FrameStage3D::TemporalResolve: {
            resolve_history(ctx);
            if (ctx.ssr_wanted)
                ssr_pyramid(ctx, false); // (the next frame's reflections read it)
            return true;
        }
        case FrameStage3D::DepthOfField: {
            // The float picture (the resolve's, or an HDR view's own), through the camera's effects.
            if (config.linear)
                ctx.shown = depth_of_field(ctx, picture());
            else if (scene.camera_effects.depth_of_field.enabled || scene.camera_effects.lens_film_or_grade())
                warn_once(_effects_float_warned, "3D: depth of field, lens, film and grade need an HDR view or "
                                                 "temporal anti-aliasing (a float picture): off");
            return true;
        }
        case FrameStage3D::MotionBlur: {
            if (ctx.taa && ctx.shown)
                ctx.shown = motion_blur(ctx, *ctx.shown);
            return true;
        }
        case FrameStage3D::Picking: {
            pick_pass(ctx);
            return true;
        }
        case FrameStage3D::Bloom:
            bloom = _post.bloom(ctx.commands, post, picture(), stats, scene.camera_effects);
            return bloom != nullptr;
        case FrameStage3D::Exposure:
            metered = _post.meter_exposure(ctx.commands, post, picture(), scene.time, stats);
            return true; // manual exposure remains available
        case FrameStage3D::Output:
            return !config.linear || _post.finish_view(ctx.commands, post, picture(), !view->_hdr, ctx.sky_pass, stats,
                                                       scene.camera_effects, bloom, metered);
        }
        return false;
    };
    const auto record_start = std::chrono::steady_clock::now();
    for (u32 i = 0; i < plan.order.size(); ++i) {
        const u32 pass = scene.debug.graph_reference ? i : plan.order[i];
        const auto& operation = frame.operations[pass];
        const PassMarker marker{ctx.commands, _gpu_markers, operation.marker.c_str()};
        const auto pass_start = std::chrono::steady_clock::now();
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        NativeGpuPhase3D timed_phase = NativeGpuPhase3D::Count;
        if (operation.stage == FrameStage3D::SunShadow && ctx.shadows && !ctx.sun_shadow_cached)
            timed_phase = NativeGpuPhase3D::Sun;
        else if (operation.stage == FrameStage3D::Main)
            timed_phase = NativeGpuPhase3D::Main;
        else if (operation.stage == FrameStage3D::Output && (ctx.taa || view->_hdr))
            timed_phase = NativeGpuPhase3D::Output;
        if (ctx.gpu_timestamps && timed_phase != NativeGpuPhase3D::Count)
            view->_gpu_timer->mark(*_owner->_frame, ctx.gpu_timestamps, timed_phase, false);
#endif
        const bool recorded = record(operation.stage);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        if (ctx.gpu_timestamps && timed_phase != NativeGpuPhase3D::Count)
            view->_gpu_timer->mark(*_owner->_frame, ctx.gpu_timestamps, timed_phase, true);
#endif
        stats.graph_pass_ms[pass] =
            std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - pass_start).count();
        if (!recorded) {
            view->reset_history();
            return false;
        }
    }
    stats.graph_record_ms =
        std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - record_start).count();
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (ctx.gpu_timestamps)
        view->_gpu_timer->mark(*_owner->_frame, ctx.gpu_timestamps, NativeGpuPhase3D::View, true);
#endif
    age_targets(*view, stats,
                {.taa = ctx.taa,
                 .ao = ctx.occluded,
                 .contact = ctx.contacted,
                 .depth = ctx.prepass_ran,
                 .normals = ctx.prepass_ran || ctx.main_velocity,
                 .occlusion = ctx.occlusion,
                 .gi = ctx.gi,
                 .subsurface = ctx.sss_wanted,
                 .depth_of_field = ctx.focused,
                 .motion_blur = ctx.blurred});
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines_before);
    view->_resolved->bump_version();
    if (ctx.occlusion && ctx.occlusion_second) {
        view->_occ_read ^= 1; // what the second pass wrote is what the next render's first pass reads
        stats.occlusion = true;
    }
    if (ctx.gpu_clusters && scene.debug.stats_readback) {
        read_cluster_stats(ctx);
    }
    if (_mesh_buffers) {
        const auto pooled = _mesh_buffers->stats();
        stats.shared_mesh_allocated_bytes = pooled.allocated;
        stats.shared_mesh_live_bytes = pooled.live;
        stats.shared_mesh_retired_bytes = pooled.retired;
        stats.shared_mesh_range_reuses = pooled.reused;
        stats.shared_mesh_pages = pooled.pages;
    }
    gi_history.resolved = ctx.gi_resolved;
    return true;
}

} // namespace kin::gpu
