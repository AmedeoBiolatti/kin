#include <algorithm>
#include <cmath>
#include <cstdio>
#include <kin/ecs/scene3d.hpp>
#include <kin/render3d/local_lights3d.hpp>
#include <limits>

namespace kin {

namespace {

// What a SceneEnvironment3D's numbers may be, by their authored names: the validator's checks and the registry's ranges
// (what an inspector offers). The rest (colours, choices, what depends on two fields) is checked in field_errors.
struct SettingRange {
    const char* name;
    f64 low, high;
    f64 (*value)(const SceneEnvironment3D&);
};
constexpr f64 least = 1e-12, most = std::numeric_limits<f64>::infinity(); // above 0; no limit
constexpr u32 max_local_shadow_resolution = 4096;
constexpr SettingRange setting_ranges[] = {
    {"sky_turbidity", 1, 20, [](const SceneEnvironment3D& s) { return f64(s.sky.turbidity); }},
    {"sky_sun_intensity", 0, most, [](const SceneEnvironment3D& s) { return f64(s.sky.sun_intensity); }},
    {"sky_intensity", 0, most, [](const SceneEnvironment3D& s) { return f64(s.sky.intensity); }},
    {"sky_sun_size", 0, 180, [](const SceneEnvironment3D& s) { return f64(s.sky.sun_size); }},
    {"sky_sun_disc", 0, most, [](const SceneEnvironment3D& s) { return f64(s.sky.sun_disc); }},
    {"sky_star_brightness", 0, most, [](const SceneEnvironment3D& s) { return f64(s.sky.star_brightness); }},
    {"sky_moon_size", 0, 180, [](const SceneEnvironment3D& s) { return f64(s.sky.moon_size); }},
    {"sky_moon_light", 0, most, [](const SceneEnvironment3D& s) { return f64(s.sky.moon_light); }},
    {"sky_light_threshold", 0, most, [](const SceneEnvironment3D& s) { return f64(s.sky.light_threshold); }},
    {"fog_density", 0, most, [](const SceneEnvironment3D& s) { return f64(s.fog.density); }},
    {"fog_height_density", 0, most, [](const SceneEnvironment3D& s) { return f64(s.fog.height_density); }},
    {"fog_height_falloff", 0, most, [](const SceneEnvironment3D& s) { return f64(s.fog.height_falloff); }},
    {"fog_start", 0, most, [](const SceneEnvironment3D& s) { return f64(s.fog.start); }},
    {"fog_max_opacity", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.fog.max_opacity); }},
    {"fog_sun_anisotropy", -0.999999, 0.999999, [](const SceneEnvironment3D& s) { return f64(s.fog.sun_anisotropy); }},
    {"environment_intensity", 0, most, [](const SceneEnvironment3D& s) { return f64(s.lights.environment_intensity); }},
    {"shadow_cascades", 1, max_shadow_cascades,
     [](const SceneEnvironment3D& s) { return f64(s.lights.shadow_cascades); }},
    {"max_shadowed_spots", 0, max_spot_shadow_maps,
     [](const SceneEnvironment3D& s) { return f64(s.lights.max_shadowed_spots); }},
    {"max_shadowed_points", 0, max_point_shadow_maps,
     [](const SceneEnvironment3D& s) { return f64(s.lights.max_shadowed_points); }},
    {"shadow_resolution", 64, 8192, [](const SceneEnvironment3D& s) { return f64(s.lights.shadow_resolution); }},
    {"local_shadow_resolution", 64, max_local_shadow_resolution,
     [](const SceneEnvironment3D& s) { return f64(s.lights.local_shadow_resolution); }},
    {"sun_shadow_strength", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.lights.sun_shadow_strength); }},
    {"sun_shadow_angle", 0, 5, [](const SceneEnvironment3D& s) { return f64(s.lights.sun_shadow_angle); }},
    {"shadow_bias", 0, most, [](const SceneEnvironment3D& s) { return f64(s.lights.shadow_bias); }},
    {"shadow_normal_offset", 0, most, [](const SceneEnvironment3D& s) { return f64(s.lights.shadow_normal_offset); }},
    {"fill_shadow_strength", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.lights.fill_shadow.strength); }},
    {"fill_shadow_cascades", 1, max_shadow_cascades,
     [](const SceneEnvironment3D& s) { return f64(s.lights.fill_shadow.cascades); }},
    {"fill_shadow_distance", 0, most, [](const SceneEnvironment3D& s) { return f64(s.lights.fill_shadow.distance); }},
    {"lod_error_pixels", least, most, [](const SceneEnvironment3D& s) { return f64(s.lod.error_pixels); }},
    {"lod_bias", least, most, [](const SceneEnvironment3D& s) { return f64(s.lod.bias); }},
    {"lod_max_cluster_triangles", 1, most,
     [](const SceneEnvironment3D& s) { return f64(s.lod.max_cluster_triangles); }},
    {"occlusion_depth_margin", 0, most, [](const SceneEnvironment3D& s) { return f64(s.lod.occlusion.depth_margin); }},
    {"exposure", 0, most, [](const SceneEnvironment3D& s) { return f64(s.view.exposure); }},
    {"bloom", 0, most, [](const SceneEnvironment3D& s) { return f64(s.view.bloom); }},
    {"bloom_threshold", 0, most, [](const SceneEnvironment3D& s) { return f64(s.view.bloom_threshold); }},
    {"auto_exposure_key", least, most, [](const SceneEnvironment3D& s) { return f64(s.view.auto_exposure.key); }},
    {"auto_exposure_speed_up", 0, most, [](const SceneEnvironment3D& s) { return f64(s.view.auto_exposure.speed_up); }},
    {"auto_exposure_speed_down", 0, most,
     [](const SceneEnvironment3D& s) { return f64(s.view.auto_exposure.speed_down); }},
    {"auto_exposure_low", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.view.auto_exposure.low); }},
    {"auto_exposure_high", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.view.auto_exposure.high); }},
    {"auto_exposure_centre_weight", 0, 1,
     [](const SceneEnvironment3D& s) { return f64(s.view.auto_exposure.centre_weight); }},
    {"ao_radius", least, most, [](const SceneEnvironment3D& s) { return f64(s.ambient_occlusion.radius); }},
    {"ao_intensity", 0, most, [](const SceneEnvironment3D& s) { return f64(s.ambient_occlusion.intensity); }},
    {"contact_distance", 0, most, [](const SceneEnvironment3D& s) { return f64(s.contact_shadows.distance); }},
    {"contact_thickness", least, most, [](const SceneEnvironment3D& s) { return f64(s.contact_shadows.thickness); }},
    {"contact_intensity", 0, most, [](const SceneEnvironment3D& s) { return f64(s.contact_shadows.intensity); }},
    {"taa_blend", 0, 0.98, [](const SceneEnvironment3D& s) { return f64(s.taa.blend); }},
    {"taa_still_blend", 0, 0.98, [](const SceneEnvironment3D& s) { return f64(s.taa.still_blend); }},
    {"taa_sharpness", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.taa.sharpness); }},
    {"ssr_max_roughness", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.ssr.max_roughness); }},
    {"ssr_thickness", least, most, [](const SceneEnvironment3D& s) { return f64(s.ssr.thickness); }},
    {"ssr_max_distance", least, most, [](const SceneEnvironment3D& s) { return f64(s.ssr.max_distance); }},
    {"ssr_steps", 8, 128, [](const SceneEnvironment3D& s) { return f64(s.ssr.steps); }},
    {"ssr_intensity", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.ssr.intensity); }},
    {"anisotropy", 1, 16, [](const SceneEnvironment3D& s) { return f64(s.anisotropy); }},
    {"texture_lod_bias", -2, 2, [](const SceneEnvironment3D& s) { return f64(s.texture_lod_bias); }},
    {"specular_aa", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.specular_aa); }},
    {"gi_cell", least, most, [](const SceneEnvironment3D& s) { return f64(s.global_illumination.cell); }},
    {"gi_levels", 1, max_gi_levels, [](const SceneEnvironment3D& s) { return f64(s.global_illumination.levels); }},
    {"gi_side", 32, max_gi_side, [](const SceneEnvironment3D& s) { return f64(s.global_illumination.side); }},
    {"gi_height", 32, max_gi_side, [](const SceneEnvironment3D& s) { return f64(s.global_illumination.height); }},
    {"gi_probe_spacing", 2, most,
     [](const SceneEnvironment3D& s) { return f64(s.global_illumination.probes.spacing); }},
    {"gi_probe_rays", 16, 256, [](const SceneEnvironment3D& s) { return f64(s.global_illumination.probes.rays); }},
    {"gi_hysteresis", 0, 0.99,
     [](const SceneEnvironment3D& s) { return f64(s.global_illumination.probes.hysteresis); }},
    {"gi_intensity", 0, most, [](const SceneEnvironment3D& s) { return f64(s.global_illumination.probes.intensity); }},
    {"gi_filter_radius", 0, 2,
     [](const SceneEnvironment3D& s) { return f64(s.global_illumination.probes.filter_radius); }},
    {"gi_area_max_emitters", 1, most,
     [](const SceneEnvironment3D& s) { return f64(s.global_illumination.area_lights.max_emitters); }},
    {"gi_area_max_triangles", 1, most,
     [](const SceneEnvironment3D& s) { return f64(s.global_illumination.area_lights.max_triangles); }},
    {"gi_area_interleave", 1, 4,
     [](const SceneEnvironment3D& s) { return f64(s.global_illumination.area_lights.interleave); }},
    {"samples", 1, 8, [](const SceneEnvironment3D& s) { return f64(s.view.samples); }},
    {"motion_blur_shutter_angle", 0, 360,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.motion_blur.shutter_angle); }},
    {"motion_blur_max_length", 0, 0.25,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.motion_blur.max_length); }},
    {"motion_blur_samples", 4, 32,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.motion_blur.samples); }},
    {"motion_blur_camera_scale", 0, 1,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.motion_blur.camera_scale); }},
    {"motion_blur_target_fps", 0, most,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.motion_blur.target_fps); }},
    {"lens_vignette", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.lens.vignette); }},
    {"lens_vignette_smoothness", 0.01, 1,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.lens.vignette_smoothness); }},
    {"lens_vignette_roundness", 0, 1,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.lens.vignette_roundness); }},
    {"lens_chromatic_aberration", 0, 0.02,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.lens.chromatic_aberration); }},
    {"film_grain", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.film.grain); }},
    {"film_grain_size", 1, 4, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.film.grain_size); }},
    {"grade_temperature", -1, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.grade.temperature); }},
    {"grade_tint", -1, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.grade.tint); }},
    {"grade_contrast", 0, 2, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.grade.contrast); }},
    {"grade_saturation", 0, 2, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.grade.saturation); }},
    {"grade_lut_mix", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.grade.lut_mix); }},
    {"grade_lut_strength", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.grade.lut_strength); }},
    {"glow_radius", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.radius); }},
    {"glow_dirt_intensity", 0, 10,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.dirt_intensity); }},
    {"glow_ghosts", 0, 10, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.ghosts); }},
    {"glow_ghost_count", 1, 8, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.ghost_count); }},
    {"glow_ghost_spacing", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.ghost_spacing); }},
    {"glow_halo", 0, 10, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.halo); }},
    {"glow_halo_width", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.halo_width); }},
    {"glow_streaks", 0, 20, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.streaks); }},
    {"glow_streak_length", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.glow.streak_length); }},
    {"dof_focus_distance", least, most,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.focus_distance); }},
    {"dof_aperture", 0.7, 64,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.aperture); }},
    {"dof_sensor_height", 1, 100,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.sensor_height); }},
    {"dof_max_blur", 0, 0.05,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.max_blur); }},
    {"dof_quality", 0, 2, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.quality); }},
    {"dof_focus_time", 0, most,
     [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.focus_time); }},
    {"dof_blades", 0, 12, [](const SceneEnvironment3D& s) { return f64(s.camera_effects.depth_of_field.blades); }},
    {"clouds_coverage", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.clouds.coverage); }},
    {"clouds_kind", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.clouds.kind); }},
    {"clouds_density", 0, 10, [](const SceneEnvironment3D& s) { return f64(s.clouds.density); }},
    {"clouds_shape_scale", 1, 1e7, [](const SceneEnvironment3D& s) { return f64(s.clouds.shape_scale); }},
    {"clouds_detail_scale", 1, 1e7, [](const SceneEnvironment3D& s) { return f64(s.clouds.detail_scale); }},
    {"clouds_erosion", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.clouds.erosion); }},
    {"clouds_weather_scale", 1, 1e8, [](const SceneEnvironment3D& s) { return f64(s.clouds.weather_scale); }},
    {"clouds_forward", -0.95, 0.95, [](const SceneEnvironment3D& s) { return f64(s.clouds.forward); }},
    {"clouds_backward", -0.95, 0.95, [](const SceneEnvironment3D& s) { return f64(s.clouds.backward); }},
    {"clouds_backward_share", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.clouds.backward_share); }},
    {"clouds_multiple_scattering", 0, 0.95,
     [](const SceneEnvironment3D& s) { return f64(s.clouds.multiple_scattering); }},
    {"clouds_ambient", 0, 10, [](const SceneEnvironment3D& s) { return f64(s.clouds.ambient); }},
    {"clouds_planet_radius", 1000, 1e9, [](const SceneEnvironment3D& s) { return f64(s.clouds.planet_radius); }},
    {"clouds_distance", 0, 1e7, [](const SceneEnvironment3D& s) { return f64(s.clouds.distance); }},
    {"clouds_steps", 16, 256, [](const SceneEnvironment3D& s) { return f64(s.clouds.steps); }},
    {"clouds_light_steps", 2, 16, [](const SceneEnvironment3D& s) { return f64(s.clouds.light_steps); }},
    {"clouds_resolution", 0.25, 1, [](const SceneEnvironment3D& s) { return f64(s.clouds.resolution); }},
    {"clouds_history", 0, 0.98, [](const SceneEnvironment3D& s) { return f64(s.clouds.history); }},
    {"clouds_shadow_strength", 0, 1, [](const SceneEnvironment3D& s) { return f64(s.clouds.shadow_strength); }},
    {"clouds_shadow_extent", 100, 1e7, [](const SceneEnvironment3D& s) { return f64(s.clouds.shadow_extent); }},
    {"clouds_shadow_resolution", 64, 2048, [](const SceneEnvironment3D& s) { return f64(s.clouds.shadow_resolution); }},
};

std::string number(f64 v) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g", v);
    return text;
}

// Every setting of an environment that cannot be applied, by name: "fog_density is -1 (0 or more)".
std::vector<std::string> setting_errors(const SceneEnvironment3D& settings) {
    std::vector<std::string> out;
    for (const SettingRange& r : setting_ranges) {
        const f64 v = r.value(settings);
        if (v >= r.low && v <= r.high && std::isfinite(v)) // (false for NaN)
            continue;
        const std::string range = r.low == least && r.high == most ? "above 0"
                                  : r.high == most                 ? number(r.low) + " or more"
                                                                   : number(r.low) + " to " + number(r.high);
        out.push_back(std::string(r.name) + " is " + number(v) + " (" + range + ")");
    }
    const auto need = [&](bool ok, const char* name, const char* what) {
        if (!ok)
            out.push_back(std::string(name) + ": " + what);
    };
    const auto rgb = [&](LinearRgb c, const char* name) {
        need(std::isfinite(c.r) && std::isfinite(c.g) && std::isfinite(c.b) && c.r >= 0 && c.g >= 0 && c.b >= 0, name,
             "a colour of finite parts, 0 or more");
    };
    rgb(settings.lights.sun.color, "sun_color");
    rgb(settings.lights.fill.color, "fill_color");
    rgb(settings.lights.ambient, "ambient");
    rgb(settings.lights.ground_ambient.color, "ground_ambient");
    rgb(settings.sky.ground_color, "sky_ground_color");
    rgb(settings.sky.moon_color, "sky_moon_color");
    rgb(settings.sky.night_color, "sky_night_color");
    rgb(settings.fog.colour, "fog_color");
    need(settings.sky.mode <= SkyMode3D::Image, "sky_mode", "\"procedural\" or \"image\"");
    need(!settings.sky.moon || length_squared(settings.sky.moon_direction) > 1e-12f, "sky_moon_direction",
         "a direction, not zero");
    const u32 fill = settings.lights.fill_shadow.resolution;
    need(fill == 0 || (fill >= 64 && fill <= 8192), "fill_shadow_resolution", "0 (the sun's), or 64 to 8192");
    const AutoExposure3D& exposure = settings.view.auto_exposure;
    need(exposure.min_ev <= exposure.max_ev, "auto_exposure_min_ev", "at most auto_exposure_max_ev");
    need(exposure.low <= exposure.high, "auto_exposure_low", "at most auto_exposure_high");
    const GlobalIllumination3D& gi = settings.global_illumination;
    need(static_cast<u64>(gi.side) * gi.side * gi.height <= max_gi_voxels, "gi_side",
         "gi_side x gi_side x gi_height is more voxels than a window may have");
    const u32 interleave = gi.area_lights.interleave, samples = settings.view.samples;
    need(interleave == 1 || interleave == 2 || interleave == 4, "gi_area_interleave", "1, 2 or 4");
    need(samples == 1 || samples == 2 || samples == 4 || samples == 8, "samples", "1, 2, 4 or 8");
    const DepthOfField3D& dof = settings.camera_effects.depth_of_field;
    need(dof.focus_point.x >= 0 && dof.focus_point.x <= 1 && dof.focus_point.y >= 0 && dof.focus_point.y <= 1,
         "dof_focus_point", "within the view (0 to 1)");
    need(dof.blades == 0 || dof.blades >= 3, "dof_blades", "0 (round), or 3 to 12");
    need(std::isfinite(dof.blade_rotation), "dof_blade_rotation", "a finite number");
    const Clouds3D& clouds = settings.clouds;
    need(std::isfinite(clouds.bottom) && std::isfinite(clouds.top) && clouds.bottom < clouds.top, "clouds_bottom",
         "below clouds_top");
    need(std::isfinite(clouds.wind.x) && std::isfinite(clouds.wind.y) && std::isfinite(clouds.wind.z), "clouds_wind",
         "finite numbers");
    return out;
}

} // namespace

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
            for (const SettingRange& r : setting_ranges)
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

static std::vector<std::string> apply_scene3d_settings_impl(EcsWorld& world, Scene3D& scene, ViewOptions3D* view,
                                                            EcsEntity only,
                                                            const WorldRenderState3D::Presentation3D& presentation) {
    std::vector<std::string> errors;
    const auto choose = [&]<class T>() {
        if (only)
            return only.has<T>() ? only : EcsEntity{};
        EcsEntity selected;
        i32 priority = std::numeric_limits<i32>::min();
        world.each([&](flecs::entity entity, const T& settings) {
            if (settings.enabled && (!selected || settings.priority > priority ||
                                     (settings.priority == priority && entity.id() < selected.id()))) {
                selected = EcsEntity{entity};
                priority = settings.priority;
            }
        });
        return selected;
    };
    if (auto entity = choose.operator()<SceneCamera3D>()) {
        auto camera = entity.get<SceneCamera3D>()->camera;
        const auto* transform = entity.get<WorldTransform3D>();
        WorldTransform3D drawn;
        if (transform) {
            const auto* explicit_pose = entity.get<RenderTransform3D>();
            drawn.matrix = explicit_pose && explicit_pose->enabled ? explicit_pose->matrix
                           : presentation ? presentation(entity.raw()).value_or(transform->matrix)
                                          : transform->matrix;
            transform = &drawn;
        }
        const bool finite_transform =
            transform && std::ranges::all_of(transform->matrix.m, [](f32 value) { return std::isfinite(value); });
        if (!finite_transform || !std::isfinite(camera.fov) || camera.fov <= 0 || camera.fov >= 180 ||
            !std::isfinite(camera.height) || camera.height <= 0 || !std::isfinite(camera.z_near) ||
            camera.z_near <= 0 || std::isnan(camera.z_far) || camera.z_far <= camera.z_near) {
            errors.push_back("SceneCamera3D entity '" + entity.name() +
                             "': requires a world transform and valid projection/near/far range");
        } else {
            camera.position = transform->position();
            const auto forward = transform->matrix.apply_vector({0, 0, -1});
            const auto up = transform->matrix.apply_vector({0, 1, 0});
            if (length_squared(forward) < 1e-12f || length_squared(cross(forward, up)) < 1e-12f)
                errors.push_back("SceneCamera3D entity '" + entity.name() + "': degenerate transform");
            else {
                camera.rotation = Quatf::look_rotation(forward, up);
                scene.camera = camera;
            }
        }
    }
    if (auto entity = choose.operator()<SceneEnvironment3D>()) {
        const auto& settings = *entity.get<SceneEnvironment3D>();
        // Validate cross-field ranges and direct C++ edits before applying.
        const auto snapshot = world.components().snapshot(entity, "SceneEnvironment3D");
        auto wrong = setting_errors(settings);
        if (snapshot)
            for (const auto& field : snapshot->fields) {
                const auto* scalar = std::get_if<f32>(&field.value);
                const auto* vector = std::get_if<Vec3f>(&field.value);
                if ((scalar && !std::isfinite(*scalar)) ||
                    (vector && !detail::field_value_matches_kind(*vector, ComponentFieldKind::Vec3f)))
                    if (std::ranges::none_of(wrong,
                                             [&](const std::string& w) { return w.starts_with(field.name + " "); }))
                        wrong.push_back(field.name + ": not a finite number");
            }
        if (!wrong.empty()) {
            std::string all;
            for (const std::string& w : wrong)
                all += (all.empty() ? "" : "; ") + w;
            errors.push_back("SceneEnvironment3D entity '" + entity.name() +
                             "': invalid environment/view settings: " + all);
        } else {
            // Preserve local lights when updating scene settings between views.
            auto points = std::move(scene.lights.points);
            auto spots = std::move(scene.lights.spots);
            scene.lights = settings.lights;
            scene.lights.points = std::move(points);
            scene.lights.spots = std::move(spots);
            scene.sky = settings.sky;
            scene.fog = settings.fog;
            scene.clouds = settings.clouds;
            scene.ambient_occlusion = settings.ambient_occlusion;
            scene.contact_shadows = settings.contact_shadows;
            scene.taa = settings.taa;
            scene.ssr = settings.ssr;
            scene.camera_effects = settings.camera_effects;
            scene.anisotropy = settings.anisotropy;
            scene.texture_lod_bias = settings.texture_lod_bias;
            scene.specular_aa = settings.specular_aa;
            scene.lod = settings.lod;
            scene.global_illumination = settings.global_illumination;
            if (view)
                *view = scene3d_view_options(settings.view, *view);
        }
    }
    return errors;
}
Status3D apply_scene3d_settings(EcsWorld& world, Scene3D& scene, ViewOptions3D* view, EcsEntity only,
                                const WorldRenderState3D::Presentation3D& presentation) {
    auto diagnostics = apply_scene3d_settings_impl(world, scene, view, only, presentation);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}

} // namespace kin
