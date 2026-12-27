#include "scene3d_setting_ranges.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <kin/ecs/scene3d.hpp>
#include <limits>

namespace kin {

namespace {

using scene_settings::least;
using scene_settings::most;
using scene_settings::setting_ranges;
using scene_settings::SettingRange;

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
