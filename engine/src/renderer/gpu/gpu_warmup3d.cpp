#include "gpu_atmosphere3d.hpp"
#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_light_maps3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_temporal3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <utility>
#include <vector>

namespace kin::gpu {

bool GpuRenderer3D::warm_up(IViewBackend3D& base, const Scene3D& scene) {
    if (!validate_material_inputs(scene))
        return false;
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !_vertex_shader || !_fragment_shader) {
        return false;
    }
    // What setup_frame, prepass and the passes would ask for on a first render of `scene`, asked for now (pipeline()
    // and the ensure_ functions make what is missing and keep it).
    _gpu_markers = scene.debug.gpu_pass_markers;
    if (view->_output_format != _owner->_target_format && !make_targets(*view)) {
        return false;
    }
    const Lights3D& lights = scene.lights;
    const bool sun_shines = lights.sun.color.r + lights.sun.color.g + lights.sun.color.b > 0.0f;
    const Bounds3D& area = lights.shadow_area;
    const Vec3f area_size = area.size();
    const bool shadows = sun_shines && lights.sun_shadow_strength > 0.0f && area_size.x > 0 && area_size.y >= 0 &&
                         area_size.z > 0 && length_squared(lights.sun.direction) > 0;
    const bool request_contact = scene.contact_shadows.enabled && sun_shines && lights.sun_shadow_strength > 0.0f;
    ensure_effect_pipelines(*view, scene, request_contact);
    const bool ao = scene.ambient_occlusion.enabled && _capabilities.ambient_occlusion;
    const bool contact = request_contact && _capabilities.contact_shadows;
    bool clustered = false;
    const std::array<const Scene3D*, 2> scenes{&scene, scene.overlay_if_any()};
    const auto custom_of = [](const Material3D& m) {
        return dynamic_cast<const GpuMaterialShader3D*>(m.shader.backend().get());
    };
    bool custom_shader = false;
    for (const Scene3D* s : scenes) {
        if (!s) {
            continue;
        }
        for (const Scene3D::Draw& draw : s->draws()) {
            custom_shader = custom_shader || custom_of(draw.material);
            if (!clustered && s->lod.enabled && scene.debug.gpu_culling && _gpu_clusters &&
                (draw.material.blend == Blend3D::Opaque || draw.material.blend == Blend3D::Mask)) {
                const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
                clustered = mesh && mesh->clusters;
            }
        }
    }
    if (clustered)
        ensure_cluster_pipelines(scene.lod.occlusion.enabled);
    const bool occlusion = clustered && scene.lod.occlusion.enabled && _occlusion_available;
    bool taa =
        (scene.taa.enabled || (_capabilities.motion_blur && blur_without_taa(scene, view->_options.render_scale))) &&
        _capabilities.temporal_aa;
    // Depth of field without temporal anti-aliasing reads the pre-pass's depth (in an HDR view).
    const bool dof_prepass = !taa && scene.camera_effects.depth_of_field.enabled && _capabilities.depth_of_field &&
                             view->_hdr && _prepass_available && scene.camera.projection == Projection3D::Perspective;
    const bool soft = _soft_particles_available && _prepass_available && scene_has_soft_particles(scene);
    const bool particles = _particles_available && (!scene.particle_draws().empty() ||
                                                    !scene.gpu_particle_draws().empty() || scene.weather.active());
    // (Off where nothing would read it: render_scene's.)
    const bool gi_wanted = scene.global_illumination.enabled && scene.global_illumination.probes.enabled &&
                           !gi_unread(scene) && ensure_gi_pipelines();
    const bool decals = !scene.decals().empty() && _capabilities.decals && _prepass_available;
    const bool cloud_shadow = _cloud_shadow_pipeline && _clouds_trace_pipeline &&
                              clouds_possible(scene.clouds, scene.camera) && scene.clouds.shadows && _prepass_available;
    const bool morphs = std::ranges::any_of(scene.draws(), [](const Scene3D::Draw& d) {
        const auto* mesh = dynamic_cast<const GpuMesh3D*>(d.mesh.backend().get());
        return mesh && mesh->dynamic; // (its velocity is the pre-pass's, once it has moved)
    });
    const GpuBakedLighting3D* baked = baked_lighting(scene);
    if (baked && baked->probe_depth > 0 && scene.baked_probes_per_copy > 0.0f)
        ensure_probe_copy_pipeline();
    if (scene.lights.sky_lights_scene && scene.sky.mode == SkyMode3D::Procedural && _sky_env_shader)
        ensure_environment_filter();
    const bool float_picture = taa || view->_hdr;
    ensure_fog_and_reflections(scene, float_picture);
    const bool fog_sun_wanted = float_picture && _fog_sun_pipeline && scene.fog.enabled && scene.fog.sun_shadows &&
                                scene.fog.sun_scatter > 0.0f && scene.camera.projection == Projection3D::Perspective;
    const bool fog_volume_wanted =
        float_picture && _fog_volume_pipeline && fog_volume_possible(scene.fog, scene.camera);
    const bool ssr_wanted = scene.ssr.enabled && _ssr_pipeline && _ssr_dummy && _prepass_available &&
                            _lights_available && scene.camera.projection == Projection3D::Perspective;
    const bool sss =
        _capabilities.subsurface && (taa || view->_hdr) && _ao_depth_format == _depth_format &&
        std::ranges::any_of(scene.draws(), [](const Scene3D::Draw& d) { return subsurface_material(d.material); }) &&
        ensure_subsurface_pipeline();
    const bool needs_prepass = view->_post.filter || ao || contact || scene.lod.occlusion.enabled || soft ||
                               gi_wanted || fog_sun_wanted || fog_volume_wanted || ssr_wanted || sss || decals ||
                               cloud_shadow;
    if (taa) {
        taa = ensure_taa_targets(*view, scene.taa.sharpness > 0.0f) &&
              (needs_prepass || custom_shader || particles
                   ? ensure_ao_targets(*view, scene.ambient_occlusion.half_resolution, ao, contact, /*velocity=*/true)
                   : ensure_velocity_target(*view));
        if (taa && scene.camera_effects.depth_of_field.enabled && _capabilities.depth_of_field)
            (void)ensure_dof_targets(*view, scene.camera_effects.depth_of_field.autofocus);
        if (taa && scene.camera_effects.motion_blur.enabled && _capabilities.motion_blur)
            (void)ensure_blur_targets(*view,
                                      blur_shape(scene.camera_effects.motion_blur, f32(view->size().y), 0.0f).tile);
    } else if (view->_post.filter || ao || contact || soft || gi_wanted || fog_sun_wanted || fog_volume_wanted ||
               dof_prepass || sss || decals || cloud_shadow || ssr_wanted) {
        ensure_ao_targets(*view, scene.ambient_occlusion.half_resolution, ao, contact, /*velocity=*/false);
    }
    const auto config =
        frame_config(*view, scene,
                     {.geometry = needs_prepass || dof_prepass || (taa && (custom_shader || particles || morphs)),
                      .velocity = taa,
                      .gi = gi_wanted,
                      .ssr = ssr_wanted,
                      .fog_volume = fog_volume_wanted});
    if (!prepare_frame_plan(*view, config, scene.debug.graph_reference))
        return false;
    if (config.linear)
        _post.warm_up({view->_post, view->_options, view->_resolved->texture()}, view->_hdr, scene.camera_effects,
                      scene.sky.enabled);
    if (!taa)
        (void)ensure_drawn_targets(*view);
    if (sss)
        (void)ensure_sss_targets(*view);
    if (!taa && dof_prepass)
        (void)ensure_dof_targets(*view, scene.camera_effects.depth_of_field.autofocus);
    if (shadows) {
        ensure_shadow_map(lights.shadow_resolution, lights.shadow_cascades);
    }
    // Spot lights and local shadows (P3b): the light variants, and the maps the configured lights will want.
    const bool spot_shadows = std::any_of(lights.spots.begin(), lights.spots.end(),
                                          [](const SpotLightSource3D& l) { return l.shadow_enabled; });
    const bool point_shadows = std::any_of(lights.points.begin(), lights.points.end(),
                                           [](const PointLightSource3D& l) { return l.shadow_enabled; });
    const bool moon_shadow =
        lights.fill_shadow.enabled && lights.fill_shadow.strength > 0.0f && area_size.x > 0 && area_size.z > 0;
    // SSR starts consuming the lit variant on the second picture. A probe or a projected
    // lamp can also become visible well after warm-up.
    const bool lights_on =
        _lights_available &&
        (baked || !lights.spots.empty() || point_shadows || moon_shadow || lights.sun_shadow_strength < 1.0f ||
         (shadows && lights.sun_shadow_angle > 0.0f) || gi_wanted || ssr_wanted || !lights.reflection_probes.empty() ||
         lights.points.size() > max_lights || (!scene.portals.empty() && !lights.points.empty()));
    if (lights_on && (spot_shadows || point_shadows) && _shadow_shader && _shadow_vertex_shader) {
        u32 side = 0;
        for (const SpotLightSource3D& l : lights.spots) {
            side = l.shadow_enabled ? std::max(side, local_resolution(l, lights)) : side;
        }
        for (const PointLightSource3D& l : lights.points) {
            side = l.shadow_enabled ? std::max(side, local_resolution(l, lights)) : side;
        }
        // The array as the most demanding lights that ask would fill it (the largest maps of each kind, up to its cap).
        side = std::bit_ceil(std::clamp(side, 64u, 4096u));
        const auto largest = [&](const auto& list, u32 cap) {
            std::vector<u32> sizes;
            for (const auto& l : list) {
                if (l.shadow_enabled) {
                    sizes.push_back(local_map_size(local_resolution(l, lights), side));
                }
            }
            std::sort(sizes.begin(), sizes.end(), std::greater<>());
            sizes.resize(std::min<std::size_t>(sizes.size(), cap));
            return sizes;
        };
        std::vector<std::pair<u32, u32>> maps;
        for (const u32 size : largest(lights.spots, std::min(lights.max_shadowed_spots, max_spot_shadow_maps))) {
            maps.push_back({static_cast<u32>(maps.size()), size});
        }
        u32 slot = 0;
        for (const u32 size : largest(lights.points, std::min(lights.max_shadowed_points, max_point_shadow_maps))) {
            for (u32 f = 0; f < cube_faces; ++f) {
                maps.push_back({max_spot_shadow_maps + cube_faces * slot + f, size});
            }
            ++slot;
        }
        std::array<LocalPlace, max_local_shadow_layers> places{};
        ensure_local_map(side, pack_local_maps(side, maps, places));
    }
    if (lights_on && moon_shadow && _shadow_shader && _shadow_vertex_shader) {
        const u32 res = lights.fill_shadow.resolution != 0 ? lights.fill_shadow.resolution : lights.shadow_resolution;
        ensure_moon_map(res, lights.fill_shadow.cascades);
    }
    const bool main_velocity = taa && !needs_prepass && !custom_shader && !particles;
    // Submitted particles may all be culled. Prepare the stock-mesh MRT path too,
    // so visibility cannot introduce a pipeline compile after warm_up().
    const bool culled_particle_velocity = taa && !needs_prepass && !custom_shader && particles;
    if (occlusion) {
        std::array<std::pair<u32, u32>, GpuView3D::max_hiz_levels> size{};
        u32 levels = 0;
        ensure_pyramid(*view, static_cast<u32>(view->_size.x), static_cast<u32>(view->_size.y), size, levels);
        if (!ao && !contact && !taa) {
            ensure_occluder_depth(*view); // no pre-pass makes the depth: a pass of its own
        }
        for (const bool cull : {true, false}) {
            for (const bool mask : {false, true}) {
                pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, cull, Pass::Occluder, mask);
            }
        }
        for (const Scene3D* s : scenes) {
            if (s &&
                std::any_of(s->draws().begin(), s->draws().end(), [](const Scene3D::Draw& d) { return d.skinned; })) {
                for (const bool cull : {true, false}) {
                    for (const bool mask : {false, true}) {
                        pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, cull, Pass::Occluder, mask, nullptr, false, true);
                    }
                }
                break;
            }
        }
    }
    // The draws' own pipelines, for each kind of draw the scene has.
    const SDL_GPUTextureFormat format = taa ? hdr_format : view->_format;
    const u32 samples = taa ? 1u : view->_samples;
    const Fog3D& fog = scene.fog;
    const bool fog_on =
        fog.enabled && (fog.density > 0.0f || fog.height_density > 0.0f) && fog.max_opacity > 0.0f && _fog_available;
    if (scene.sky.enabled && _sky_available) {
        if ((view->_hdr || taa) && _post._output_dither_shader) {
            fullscreen(_post._output_dither_shader.handle(), view->_output_format);
        }
        sky_pipeline(format, samples, main_velocity);
        if (culled_particle_velocity)
            sky_pipeline(format, samples, true);
        if (taa && !main_velocity) {
            sky_velocity_pipeline(_ao_depth_format);
        }
    }
    if (scene.lights.sky_lights_scene && _sky_env_shader) {
        fullscreen(_sky_env_shader.handle(), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    }
    if (scene.clouds.enabled) {
        clouds_pipeline(_depth_format, format, samples, main_velocity);
        if (scene.lights.sky_lights_scene && _clouds_env_shader) {
            _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                  .fragment = _clouds_env_shader.handle(),
                                                  .blend = GpuBlendMode::Premultiplied,
                                                  .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                                  .layout = GpuVertexLayout::None});
        }
    }
    if (decals && _decal_shader && _decal_vertex_shader) {
        const bool lit_by_bake = baked && _decal_baked_shader;
        for (const bool inside : {false, true})
            for (const Decal3D& d : scene.decals())
                decal_pipeline(format, sample_count(samples), inside, d.transform.determinant() < 0.0f, lit_by_bake);
    }
    if (taa && morphs && !main_velocity) {
        for (const bool cull : {true, false})
            velocity_pipeline(_ao_depth_format, cull, false, false);
    }
#ifndef KIN_OMIT_GPU_PARTICLES
    // Particles and weather: the blend modes and soft variants the scene's batches use.
    if (_particles_available) {
        const auto warm = [&](const ParticleLook3D& look, bool gpu = false) {
            if (look.casts_shadow && _capabilities.particle_shadows &&
                (shadows || spot_shadows || point_shadows || moon_shadow))
                particle_cast_pipeline();
            const bool can_light = look.lit > 0 && (!lights.points.empty() || !lights.spots.empty());
            for (const bool local : {false, true}) {
                if (local && !can_light)
                    continue;
                const bool soft_batch = soft && look.soft;
                particle_pipeline(format, samples, look.blend, soft_batch, main_velocity, false, local, false, gpu);
                if (taa)
                    particle_pipeline(hdr_format, 1, look.blend, soft_batch, false, true, local, false, gpu);
            }
            if (look.receives_shadow && look.lit > 0 && _capabilities.particle_shadows &&
                (shadows || spot_shadows || point_shadows || moon_shadow)) {
                particle_pipeline(format, samples, look.blend, soft && look.soft, main_velocity, false, false, true,
                                  gpu);
                if (taa)
                    particle_pipeline(hdr_format, 1, look.blend, soft && look.soft, false, true, false, true, gpu);
            }
        };
        for (const Scene3D::ParticleDraw& d : scene.particle_draws()) {
            warm(d.look);
        }
        for (const auto& system : scene.gpu_particle_draws())
            warm(system.backend()->description().look, true);
        if (std::any_of(scene.gpu_particle_draws().begin(), scene.gpu_particle_draws().end(),
                        [](const auto& p) { return p.backend()->description().look.sort; })) {
            particle_composition_pipeline(format, samples, false);
            if (taa)
                particle_composition_pipeline(hdr_format, 1, true);
            fullscreen(_composition_atlas_shader.handle(), hdr_format);
        }
        for (const WeatherLayer3D* layer :
             {&scene.weather.rain, &scene.weather.snow, &scene.weather.dust, &scene.weather.mist}) {
            if (layer->intensity > 0.0f) {
                warm(layer->look);
                if (layer->splash > 0.0f && scene.weather.has_ground) {
                    warm(ParticleLook3D{}); // splashes are unlit, non-soft alpha rings
                }
            }
        }
    }
#endif
    SDL_GPUShader* guide = nullptr;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (taa && ssr_wanted && scene.ssr.native_ray_query && scene.ssr.native_glossy &&
        SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(_device->handle()), "kin.vulkan.rt.enabled", false)) {
        try {
            ensure_glossy_pipeline();
            guide = _glossy_shader.handle();
            if (guide && scene.sky.enabled && _sky_available)
                sky_velocity_pipeline(_ao_depth_format, true);
        } catch (const std::exception&) {
            // Optional. The draw can still use the ordinary velocity pass.
        }
    }
#endif
    std::vector<GpuPipelineKey> keys;
    const auto collect = [&](const MeshPipelineRequest& request) {
        GpuPipelineKey key{};
        pipeline(request, &key);
        if (key.vertex && key.fragment) {
            keys.push_back(key);
            // Bound temporary memory even for large scenes with many repeated draws.
            if (keys.size() == 1024) {
                _owner->_pipelines.warm(keys, _owner->_jobs);
                keys.clear();
            }
        }
    };
    for (u32 index = 0; index < 2; ++index) {
        if (!scenes[index]) {
            continue;
        }
        for (const Scene3D::Draw& draw : scenes[index]->draws()) {
            const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
            if (draw.count == 0 || !mesh) {
                continue;
            }
            const Material3D& m = draw.material;
            const auto selection = material_pipeline(m, draw.skinned, taa, main_velocity, fog_on, mesh);
            const auto* custom = selection.custom;
            const MeshPipelineRequest request{format, samples, selection, main_velocity, draw.skinned};
            const auto warm_mesh = [&](const MeshPipelineRequest& candidate) {
                collect(candidate);
                if (fog_on && !custom) {
                    auto fog = candidate;
                    fog.material.mask = false;
                    fog.material.unlit = Unlit::Off;
                    fog.fog = true;
                    collect(fog);
                }
                if (lights_on && !custom) {
                    auto lit = candidate;
                    lit.material.mask = false;
                    lit.material.unlit = Unlit::Off;
                    lit.lights = true;
                    if (baked) {
                        DrawRef ref;
                        ref.draw = &draw;
                        ref.mesh = mesh;
                        ref.scene = index;
                        ref.skinned = draw.skinned;
                        ref.retained = candidate.indexed ? 0u : ~0u;
                        lit.baked = baked_variant(ref, candidate.velocity);
                    }
                    collect(lit);
                    if (fog_on) {
                        lit.fog = true;
                        collect(lit);
                    }
                }
            };
            warm_mesh(request);
            if (culled_particle_velocity) {
                auto alternate = request;
                alternate.velocity = true;
                warm_mesh(alternate);
            }

            const bool opaque = pass_of(m) == Pass::Opaque;
            const bool cutout = m.blend == Blend3D::Mask;
            if (guide && !index && opaque && !custom)
                velocity_pipeline(_ao_depth_format, !m.double_sided, cutout, draw.skinned, nullptr, false, false,
                                  guide);
            if (taa && (!opaque || custom)) {
                pipeline(hdr_format, 1, !m.double_sided, m.wireframe ? Pass::ReactiveWire : Pass::Reactive, false,
                         nullptr, false, draw.skinned);
            }

            // Warm the retained variants too. Capacity conflicts can still select the ordinary
            // variants at render time; preparing both avoids a first-visible-frame compile.
            const auto* source = scenes[index];
            const bool direct = !draw.batch && !source->instances_exposed() && !source->lod.enabled &&
                                source->debug.retain_scene_instances && source->draws().size() >= 32 &&
                                source->instances().size() >= 256;
            // (Under TAA too, for the draws whose passes have indexed velocity variants: taa_retainable.)
            const GpuSurfaceShader3D* moving = m.surface.backend() ? pass_surface(m) : nullptr;
            const bool taa_retains =
                _taa_retained_available && !(mesh && mesh->dynamic) && !(moving && moving->offsets());
            if (_retained_enabled && (draw.batch || direct) && (!taa || taa_retains) && !draw.skinned && !custom &&
                !scenes[0]->lod.occlusion.enabled && (m.blend == Blend3D::Opaque || m.blend == Blend3D::Mask)) {
                auto retained = request;
                retained.indexed = true;
                warm_mesh(retained);
                if (direct && scene.debug.cache_draw_commands && _draw_materials_available && !m.unlit &&
                    !m.wireframe) {
                    auto materials = retained;
                    materials.materials = true;
                    warm_mesh(materials);
                }
                if (index == 0 && view->_pick)
                    pipeline(pick_format, 1, !m.double_sided, Pass::Pick, cutout, nullptr, false, false, false, false,
                             Unlit::Off, true);
                if (guide && !index)
                    velocity_pipeline(_ao_depth_format, !m.double_sided, cutout, false, nullptr, false, true, guide);
                if (index == 0 && _prepass_available && !taa && (needs_prepass || dof_prepass))
                    pipeline(ao_normal_format, 1, !m.double_sided, Pass::Prepass, cutout, nullptr, false, false, false,
                             false, Unlit::Off, true);
            }
            if (index == 0 && (shadows || (lights_on && (spot_shadows || point_shadows || moon_shadow))) && opaque &&
                m.casts_shadow) {
                const bool local = lights_on && (spot_shadows || point_shadows || moon_shadow);
                const auto* surface = m.surface.backend() ? pass_surface(m) : nullptr;
                if (shadows)
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !m.double_sided,
                             surface ? Pass::Shadow : stock_sun_pass(draw.skinned, draw.clip), cutout, nullptr, false,
                             draw.skinned, false, false, Unlit::Off, false, surface);
                if (local)
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !m.double_sided, Pass::Shadow, cutout, nullptr, false,
                             draw.skinned);
                if (local && !draw.skinned && !cutout && mesh->has_shadow_mesh() && !surface)
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !m.double_sided, Pass::Shadow, false, nullptr, false,
                             false, false, false, Unlit::Off, false, nullptr, true);
            }
            if (index == 0 && view->_pick && (opaque || m.blend == Blend3D::Alpha)) {
                pipeline(pick_format, 1, !m.double_sided, Pass::Pick, cutout, nullptr, false, draw.skinned);
            }
            if (draw.skinned && opaque && !custom && (needs_prepass || dof_prepass || taa) && _prepass_available) {
                // The pre-pass's skinned variants: with the velocity when temporal anti-aliasing has a pre-pass, plain
                // else.
                if (taa) {
                    if (!main_velocity) {
                        velocity_pipeline(_ao_depth_format, !m.double_sided, cutout, true);
                        if (index == 1) {
                            velocity_pipeline(_depth_format, !m.double_sided, cutout, true);
                        }
                    }
                } else if (index == 0) {
                    pipeline(ao_normal_format, 1, !m.double_sided, Pass::Prepass, cutout, nullptr, false, true);
                }
            }
        }
    }
    _owner->_pipelines.warm(keys, _owner->_jobs);
    return true;
}

} // namespace kin::gpu
