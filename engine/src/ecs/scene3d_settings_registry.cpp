#include "scene3d_setting_ranges.hpp"

#include <cmath>
#include <kin/ecs/scene3d.hpp>

namespace kin {

void register_scene3d_settings(EcsWorld& world) {
    auto& registry = world.components();
    if (!registry.find("SceneCamera3D"))
        registry.native<SceneCamera3D>("SceneCamera3D")
            .field("enabled", &SceneCamera3D::enabled)
            .field("priority", &SceneCamera3D::priority)
            .property<std::string>(
                "projection",
                [](const auto& value) {
                    return std::string(value.camera.projection == Projection3D::Perspective ? "perspective"
                                                                                            : "orthographic");
                },
                [](auto& value, const std::string& name) {
                    if (name == "perspective")
                        value.camera.projection = Projection3D::Perspective;
                    else if (name == "orthographic")
                        value.camera.projection = Projection3D::Orthographic;
                    else
                        return false;
                    return true;
                })
            .choices({"perspective", "orthographic"})
            .property<f32>(
                "fov", [](const auto& value) { return value.camera.fov; },
                [](auto& value, const f32& fov) {
                    if (!std::isfinite(fov) || fov <= 0 || fov >= 180)
                        return false;
                    value.camera.fov = fov;
                    return true;
                })
            .units("degrees")
            .description("A perspective camera's view, top to bottom.")
            .property<f32>(
                "height", [](const auto& value) { return value.camera.height; },
                [](auto& value, const f32& height) {
                    if (!std::isfinite(height) || height <= 0)
                        return false;
                    value.camera.height = height;
                    return true;
                })
            .units("m")
            .description("An orthographic camera's view, top to bottom.")
            .property<f32>(
                "near", [](const auto& value) { return value.camera.z_near; },
                [](auto& value, const f32& near) {
                    if (!std::isfinite(near) || near <= 0)
                        return false;
                    value.camera.z_near = near;
                    return true;
                })
            .units("m")
            .property<f32>(
                "far", [](const auto& value) { return std::isinf(value.camera.z_far) ? 0.0f : value.camera.z_far; },
                [](auto& value, const f32& far) {
                    if (!std::isfinite(far) || far < 0)
                        return false;
                    value.camera.z_far = far == 0 ? std::numeric_limits<f32>::infinity() : far;
                    return true;
                })
            .units("m")
            .description("Nothing further is drawn; 0: no limit.");

    if (!registry.find("SceneEnvironment3D")) {
        auto builder = registry.native<SceneEnvironment3D>("SceneEnvironment3D");
        builder.field("enabled", &SceneEnvironment3D::enabled).field("priority", &SceneEnvironment3D::priority);
        builder.field("grade_lut", &SceneEnvironment3D::grade_lut)
            .description("A look for the grade (a .cube or a LUT image), by content path.");
        builder.field("grade_lut_to", &SceneEnvironment3D::grade_lut_to)
            .description("A second look the grade cross-fades to by grade_lut_mix.");
        builder.field("glow_dirt", &SceneEnvironment3D::glow_dirt)
            .description("A picture of lens dirt the glow lights, by content path.");
        builder.field("clouds_weather", &SceneEnvironment3D::clouds_weather)
            .description("The clouds' coverage map (r coverage, g kind; a data image), by content path.");
        const auto offer_range = [&](std::string_view name) {
            for (const auto& r : scene_settings::setting_ranges)
                if (name == r.name && std::isfinite(r.high))
                    builder.range(r.low, r.high);
        };
        // These properties use exactly the same field codec/overrides as direct
        // members. Keep the authored names flat for ordinary inspector rows.
#define SETTING(name, member)                                                                                          \
    builder.property<decltype(SceneEnvironment3D{}.member)>(                                                           \
        name, [](const auto& value) { return value.member; },                                                          \
        [](auto& value, const auto& field) {                                                                           \
            value.member = field;                                                                                      \
            return true;                                                                                               \
        });                                                                                                            \
    offer_range(name)
#define RGB_SETTING(name, member)                                                                                      \
    builder.property<Vec3f>(                                                                                           \
        name,                                                                                                          \
        [](const auto& value) {                                                                                        \
            const auto c = value.member;                                                                               \
            return Vec3f{c.r, c.g, c.b};                                                                               \
        },                                                                                                             \
        [](auto& value, const Vec3f& c) {                                                                              \
            if (c.x < 0 || c.y < 0 || c.z < 0)                                                                         \
                return false;                                                                                          \
            value.member = {c.x, c.y, c.z};                                                                            \
            return true;                                                                                               \
        })
        SETTING("sun_direction", lights.sun.direction);
        RGB_SETTING("sun_color", lights.sun.color);
        SETTING("fill_direction", lights.fill.direction);
        RGB_SETTING("fill_color", lights.fill.color);
        RGB_SETTING("ambient", lights.ambient);
        RGB_SETTING("ground_ambient", lights.ground_ambient.color);
        SETTING("ground_ambient_enabled", lights.ground_ambient.enabled);
        SETTING("environment_intensity", lights.environment_intensity);
        SETTING("environment_rotation", lights.environment_rotation);
        SETTING("sky_lights_scene", lights.sky_lights_scene);
        SETTING("shadow_min", lights.shadow_area.min);
        SETTING("shadow_max", lights.shadow_area.max);
        SETTING("shadow_resolution", lights.shadow_resolution);
        SETTING("shadow_cascades", lights.shadow_cascades);
        SETTING("shadow_distance", lights.shadow_distance);
        SETTING("sun_shadow_strength", lights.sun_shadow_strength);
        SETTING("shadow_bias", lights.shadow_bias);
        SETTING("shadow_normal_offset", lights.shadow_normal_offset);
        SETTING("shadow_receiver_plane_bias", lights.shadow_receiver_plane_bias);
        SETTING("sun_shadow_angle", lights.sun_shadow_angle);
        SETTING("fill_shadow", lights.fill_shadow.enabled);
        SETTING("fill_shadow_strength", lights.fill_shadow.strength);
        SETTING("fill_shadow_cascades", lights.fill_shadow.cascades);
        SETTING("fill_shadow_resolution", lights.fill_shadow.resolution);
        SETTING("fill_shadow_distance", lights.fill_shadow.distance);
        SETTING("cache_shadows", lights.cache_shadows);
        SETTING("max_shadowed_spots", lights.max_shadowed_spots);
        SETTING("max_shadowed_points", lights.max_shadowed_points);
        SETTING("local_shadow_resolution", lights.local_shadow_resolution);
        SETTING("sky_enabled", sky.enabled);
        builder.property<std::string>(
            "sky_mode",
            [](const auto& v) { return std::string(v.sky.mode == SkyMode3D::Image ? "image" : "procedural"); },
            [](auto& v, const std::string& mode) {
                if (mode == "image")
                    v.sky.mode = SkyMode3D::Image;
                else if (mode == "procedural")
                    v.sky.mode = SkyMode3D::Procedural;
                else
                    return false;
                return true;
            });
        SETTING("sky_turbidity", sky.turbidity);
        SETTING("sky_intensity", sky.intensity);
        SETTING("sky_sun_intensity", sky.sun_intensity);
        RGB_SETTING("sky_ground_color", sky.ground_color);
        SETTING("sky_sun_size", sky.sun_size);
        SETTING("sky_sun_disc", sky.sun_disc);
        RGB_SETTING("sky_night_color", sky.night_color);
        SETTING("sky_moon", sky.moon);
        SETTING("sky_moon_direction", sky.moon_direction);
        SETTING("sky_moon_size", sky.moon_size);
        SETTING("sky_moon_light", sky.moon_light);
        RGB_SETTING("sky_moon_color", sky.moon_color);
        SETTING("sky_light_threshold", sky.light_threshold);
        SETTING("sky_light_interval", sky.light_interval);
        SETTING("sky_stars", sky.stars);
        SETTING("sky_star_brightness", sky.star_brightness);
        SETTING("fog_enabled", fog.enabled);
        SETTING("fog_density", fog.density);
        SETTING("fog_height_density", fog.height_density);
        SETTING("fog_height_falloff", fog.height_falloff);
        SETTING("fog_base_height", fog.base_height);
        SETTING("fog_start", fog.start);
        SETTING("fog_max_opacity", fog.max_opacity);
        RGB_SETTING("fog_color", fog.colour);
        SETTING("fog_color_from_sky", fog.colour_from_sky);
        SETTING("fog_sun_scatter", fog.sun_scatter);
        SETTING("fog_sun_anisotropy", fog.sun_anisotropy);
        SETTING("fog_sun_shadows", fog.sun_shadows);
        SETTING("fog_volumetric", fog.volumetric.enabled);
        SETTING("fog_volumetric_intensity", fog.volumetric.intensity);
        SETTING("fog_volumetric_anisotropy", fog.volumetric.anisotropy);
        SETTING("fog_volumetric_distance", fog.volumetric.distance);
        SETTING("fog_volumetric_tile", fog.volumetric.tile);
        SETTING("fog_volumetric_slices", fog.volumetric.slices);
        SETTING("fog_volumetric_history", fog.volumetric.history);
        SETTING("fog_volumetric_sun_and_moon", fog.volumetric.sun_and_moon);
        SETTING("clouds_enabled", clouds.enabled);
        SETTING("clouds_coverage", clouds.coverage);
        SETTING("clouds_kind", clouds.kind);
        SETTING("clouds_bottom", clouds.bottom);
        SETTING("clouds_top", clouds.top);
        SETTING("clouds_density", clouds.density);
        SETTING("clouds_shape_scale", clouds.shape_scale);
        SETTING("clouds_detail_scale", clouds.detail_scale);
        SETTING("clouds_erosion", clouds.erosion);
        SETTING("clouds_weather_scale", clouds.weather_scale);
        SETTING("clouds_wind", clouds.wind);
        SETTING("clouds_forward", clouds.forward);
        SETTING("clouds_backward", clouds.backward);
        SETTING("clouds_backward_share", clouds.backward_share);
        SETTING("clouds_multiple_scattering", clouds.multiple_scattering);
        SETTING("clouds_ambient", clouds.ambient);
        SETTING("clouds_planet_radius", clouds.planet_radius);
        SETTING("clouds_distance", clouds.distance);
        SETTING("clouds_steps", clouds.steps);
        SETTING("clouds_light_steps", clouds.light_steps);
        SETTING("clouds_resolution", clouds.resolution);
        SETTING("clouds_history", clouds.history);
        SETTING("clouds_shadows", clouds.shadows);
        SETTING("clouds_shadow_strength", clouds.shadow_strength);
        SETTING("clouds_shadow_extent", clouds.shadow_extent);
        SETTING("clouds_shadow_resolution", clouds.shadow_resolution);
        SETTING("ao_enabled", ambient_occlusion.enabled);
        SETTING("ao_radius", ambient_occlusion.radius);
        SETTING("ao_intensity", ambient_occlusion.intensity);
        SETTING("ao_half_resolution", ambient_occlusion.half_resolution);
        SETTING("contact_shadows", contact_shadows.enabled);
        SETTING("contact_distance", contact_shadows.distance);
        SETTING("contact_thickness", contact_shadows.thickness);
        SETTING("contact_intensity", contact_shadows.intensity);
        SETTING("contact_steps", contact_shadows.steps);
        SETTING("lod_enabled", lod.enabled);
        SETTING("lod_error_pixels", lod.error_pixels);
        SETTING("lod_bias", lod.bias);
        SETTING("lod_max_cluster_triangles", lod.max_cluster_triangles);
        SETTING("lod_levels", lod_levels);
        builder.description("With lod_enabled: the levels of detail the scene's static models are loaded with.");
        SETTING("lod_clusters", lod_clusters);
        builder.description("With lod_enabled: they are loaded as clusters instead (occlusion_culling needs them, and "
                            "has them made).");
        SETTING("occlusion_culling", lod.occlusion.enabled);
        SETTING("occlusion_depth_margin", lod.occlusion.depth_margin);
        SETTING("occlusion_pixel_margin", lod.occlusion.pixel_margin);
        SETTING("taa_enabled", taa.enabled);
        SETTING("taa_blend", taa.blend);
        SETTING("taa_still_blend", taa.still_blend);
        SETTING("taa_sharpness", taa.sharpness);
        SETTING("ssr_enabled", ssr.enabled);
        SETTING("ssr_max_roughness", ssr.max_roughness);
        SETTING("ssr_thickness", ssr.thickness);
        SETTING("ssr_max_distance", ssr.max_distance);
        SETTING("ssr_steps", ssr.steps);
        SETTING("ssr_intensity", ssr.intensity);
        SETTING("depth_of_field", camera_effects.depth_of_field.enabled);
        SETTING("dof_focus_distance", camera_effects.depth_of_field.focus_distance);
        SETTING("dof_aperture", camera_effects.depth_of_field.aperture);
        SETTING("dof_sensor_height", camera_effects.depth_of_field.sensor_height);
        SETTING("dof_max_blur", camera_effects.depth_of_field.max_blur);
        SETTING("dof_quality", camera_effects.depth_of_field.quality);
        SETTING("dof_autofocus", camera_effects.depth_of_field.autofocus);
        SETTING("dof_focus_point", camera_effects.depth_of_field.focus_point);
        SETTING("dof_focus_time", camera_effects.depth_of_field.focus_time);
        SETTING("dof_blades", camera_effects.depth_of_field.blades);
        SETTING("dof_blade_rotation", camera_effects.depth_of_field.blade_rotation);
        SETTING("motion_blur", camera_effects.motion_blur.enabled);
        SETTING("lens_vignette", camera_effects.lens.vignette);
        SETTING("lens_vignette_smoothness", camera_effects.lens.vignette_smoothness);
        SETTING("lens_vignette_roundness", camera_effects.lens.vignette_roundness);
        SETTING("lens_chromatic_aberration", camera_effects.lens.chromatic_aberration);
        SETTING("film_grain", camera_effects.film.grain);
        SETTING("film_grain_size", camera_effects.film.grain_size);
        builder
            .property<std::string>(
                "grade_tone_curve",
                [](const auto& v) {
                    const ToneCurve3D curve = v.camera_effects.grade.tone_curve;
                    return std::string(curve == ToneCurve3D::Agx       ? "agx"
                                       : curve == ToneCurve3D::Neutral ? "neutral"
                                                                       : "aces");
                },
                [](auto& v, const std::string& name) {
                    if (name == "aces")
                        v.camera_effects.grade.tone_curve = ToneCurve3D::Aces;
                    else if (name == "agx")
                        v.camera_effects.grade.tone_curve = ToneCurve3D::Agx;
                    else if (name == "neutral")
                        v.camera_effects.grade.tone_curve = ToneCurve3D::Neutral;
                    else
                        return false;
                    return true;
                })
            .choices({"aces", "agx", "neutral"});
        SETTING("glow_wide", camera_effects.glow.wide);
        SETTING("glow_radius", camera_effects.glow.radius);
        SETTING("glow_dirt_intensity", camera_effects.glow.dirt_intensity);
        SETTING("glow_ghosts", camera_effects.glow.ghosts);
        SETTING("glow_ghost_count", camera_effects.glow.ghost_count);
        SETTING("glow_ghost_spacing", camera_effects.glow.ghost_spacing);
        SETTING("glow_halo", camera_effects.glow.halo);
        SETTING("glow_halo_width", camera_effects.glow.halo_width);
        SETTING("glow_streaks", camera_effects.glow.streaks);
        SETTING("glow_streak_length", camera_effects.glow.streak_length);
        RGB_SETTING("glow_streak_tint", camera_effects.glow.streak_tint);
        SETTING("grade_temperature", camera_effects.grade.temperature);
        SETTING("grade_tint", camera_effects.grade.tint);
        SETTING("grade_contrast", camera_effects.grade.contrast);
        SETTING("grade_saturation", camera_effects.grade.saturation);
        SETTING("grade_lut_mix", camera_effects.grade.lut_mix);
        SETTING("grade_lut_strength", camera_effects.grade.lut_strength);
        SETTING("motion_blur_shutter_angle", camera_effects.motion_blur.shutter_angle);
        SETTING("motion_blur_max_length", camera_effects.motion_blur.max_length);
        SETTING("motion_blur_samples", camera_effects.motion_blur.samples);
        SETTING("motion_blur_camera_scale", camera_effects.motion_blur.camera_scale);
        SETTING("motion_blur_target_fps", camera_effects.motion_blur.target_fps);
        SETTING("anisotropy", anisotropy);
        SETTING("texture_lod_bias", texture_lod_bias);
        SETTING("specular_aa", specular_aa);
        SETTING("gi_enabled", global_illumination.enabled);
        SETTING("gi_min", global_illumination.area.min);
        SETTING("gi_max", global_illumination.area.max);
        SETTING("gi_cell", global_illumination.cell);
        SETTING("gi_levels", global_illumination.levels);
        SETTING("gi_side", global_illumination.side);
        SETTING("gi_height", global_illumination.height);
        SETTING("gi_skinned", global_illumination.skinned);
        SETTING("gi_probes", global_illumination.probes.enabled);
        SETTING("gi_probe_spacing", global_illumination.probes.spacing);
        SETTING("gi_probe_rays", global_illumination.probes.rays);
        SETTING("gi_probes_per_render", global_illumination.probes.per_render);
        SETTING("gi_hysteresis", global_illumination.probes.hysteresis);
        SETTING("gi_intensity", global_illumination.probes.intensity);
        SETTING("gi_filter_radius", global_illumination.probes.filter_radius);
        builder.property<std::string>(
            "gi_emitters",
            [](const auto& v) {
                return std::string(v.global_illumination.emitters == GiEmitters3D::Probes ? "probes" : "exact");
            },
            [](auto& v, const std::string& mode) {
                if (mode == "exact")
                    v.global_illumination.emitters = GiEmitters3D::Exact;
                else if (mode == "probes")
                    v.global_illumination.emitters = GiEmitters3D::Probes;
                else
                    return false;
                return true;
            });
        SETTING("gi_area_max_emitters", global_illumination.area_lights.max_emitters);
        SETTING("gi_area_max_triangles", global_illumination.area_lights.max_triangles);
        SETTING("gi_area_interleave", global_illumination.area_lights.interleave);
        SETTING("samples", view.samples);
        SETTING("background", view.background);
        SETTING("hdr", view.hdr);
        SETTING("exposure", view.exposure);
        SETTING("bloom", view.bloom);
        SETTING("bloom_threshold", view.bloom_threshold);
        SETTING("auto_exposure", view.auto_exposure.enabled);
        SETTING("auto_exposure_key", view.auto_exposure.key);
        SETTING("auto_exposure_min_ev", view.auto_exposure.min_ev);
        SETTING("auto_exposure_max_ev", view.auto_exposure.max_ev);
        SETTING("auto_exposure_compensation", view.auto_exposure.compensation_ev);
        SETTING("auto_exposure_speed_up", view.auto_exposure.speed_up);
        SETTING("auto_exposure_speed_down", view.auto_exposure.speed_down);
        SETTING("auto_exposure_low", view.auto_exposure.low);
        SETTING("auto_exposure_high", view.auto_exposure.high);
        SETTING("auto_exposure_centre_weight", view.auto_exposure.centre_weight);
        // Baked lighting: the sun's and the fill's part in it, the bake's folder, and how it is made.
        const auto bake_mode = [&](const char* name, DirectionalLight3D Lights3D::*light) {
            builder.property<std::string>(
                name, [light](const auto& v) { return std::string(light_bake_name((v.lights.*light).bake)); },
                [light](auto& v, const std::string& word) {
                    const auto mode = light_bake_from_name(word);
                    if (mode)
                        (v.lights.*light).bake = *mode;
                    return mode.has_value();
                });
        };
        bake_mode("sun_bake", &Lights3D::sun);
        bake_mode("fill_bake", &Lights3D::fill);
        builder.field("baked_lighting", &SceneEnvironment3D::baked_lighting);
        SETTING("bake_texels_per_unit", bake.texels_per_unit);
        SETTING("bake_samples", bake.samples);
        SETTING("bake_bounces", bake.bounces);
        SETTING("bake_page_size", bake.page_size);
        SETTING("bake_denoise", bake.denoise);
        SETTING("bake_probes", bake.probes);
        SETTING("bake_probe_spacing", bake.probe_spacing);
        SETTING("bake_probe_samples", bake.probe_samples);
#undef SETTING
#undef RGB_SETTING
    }
    if (!registry.find("TimeOfDay3D"))
        registry.native<TimeOfDay3D>("TimeOfDay3D")
            .field("hours", &TimeOfDay3D::hours)
            .field("day_of_year", &TimeOfDay3D::day_of_year)
            .field("latitude", &TimeOfDay3D::latitude)
            .field("axial_tilt", &TimeOfDay3D::axial_tilt)
            .field("moon_phase", &TimeOfDay3D::moon_phase)
            .field("speed", &TimeOfDay3D::speed)
            .field("shadows", &TimeOfDay3D::shadows);
}

} // namespace kin
