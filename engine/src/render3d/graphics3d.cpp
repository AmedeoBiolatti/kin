#include <algorithm>
#include <bit>
#include <kin/ecs/scene3d.hpp>
#include <kin/render3d/graphics3d.hpp>

namespace kin {

std::string_view graphics_preset_name3d(GraphicsPreset3D preset) {
    switch (preset) {
    case GraphicsPreset3D::Auto:
        return "auto";
    case GraphicsPreset3D::Low:
        return "low";
    case GraphicsPreset3D::Medium:
        return "medium";
    case GraphicsPreset3D::High:
        return "high";
    }
    return {};
}

std::optional<GraphicsPreset3D> parse_graphics_preset3d(std::string_view name) {
    for (auto preset :
         {GraphicsPreset3D::Auto, GraphicsPreset3D::Low, GraphicsPreset3D::Medium, GraphicsPreset3D::High})
        if (name == graphics_preset_name3d(preset))
            return preset;
    return std::nullopt;
}

namespace {

// SceneEnvironment3D and Scene3D expose the same picture settings. Keep the
// choice identical for an authored scene and a game that builds its own view.
GraphicsSelection3D apply(GraphicsPreset3D requested, const RendererCapabilities3D& can, auto& scene,
                          ViewOptions3D& view) {
    using Preset = GraphicsPreset3D;
    const u32 limit = view.hdr || view.bloom > 0 ? can.max_samples_hdr : can.max_samples;
    // Feature support is not a speed estimate. Start conservatively on hardware,
    // keeping the high preset an explicit choice.
    GraphicsSelection3D result{.requested = requested, .selected = requested, .selection_reason = "manual"};
    if (requested == Preset::Auto) {
        const bool limited = limit <= 1 && can.max_anisotropy <= 1;
        result.selected = can.software || limited ? Preset::Low : Preset::Medium;
        result.selection_reason = can.software ? "software renderer"
                                  : limited    ? "limited sampling and filtering"
                                               : "hardware default";
    }
    const bool low = result.selected == Preset::Low, high = result.selected == Preset::High;
    struct Limits {
        u32 samples, anisotropy, sun, local;
    };
    const auto limits = low ? Limits{1, 1, 512, 256} : high ? Limits{4, 8, 2048, 1024} : Limits{2, 4, 1024, 512};
    auto note = [&](Feature3D feature, const char* why) {
        result.reductions.notes[result.reductions.count++] = {feature, why};
    };
    if (scene.taa.enabled && !can.temporal_aa) {
        scene.taa.enabled = false;
        note(Feature3D::TemporalAntiAliasing, "unavailable on this renderer");
    }
    if (view.render_scale < 1 && (!scene.taa.enabled || !can.temporal_upscaling)) {
        view.render_scale = view.temporal_history_scale = 1;
        note(Feature3D::TemporalUpscaling, "requires temporal AA and upscaling support");
    }
    // Temporal rendering is single-sampled. Bloom also uses the HDR colour format.
    result.target_samples = scene.taa.enabled ? 1u : limits.samples;
    result.target_anisotropy = limits.anisotropy;
    view.samples = std::bit_floor(std::clamp(limit, 1u, result.target_samples));
    scene.anisotropy = std::clamp(can.max_anisotropy, 1u, limits.anisotropy);
    auto& lights = scene.lights;
    lights.shadow_resolution = std::min(lights.shadow_resolution, limits.sun);
    lights.local_shadow_resolution = std::min(lights.local_shadow_resolution, limits.local);
    auto& ao = scene.ambient_occlusion;
    if (ao.enabled && (low || !can.ambient_occlusion)) {
        ao.enabled = false;
        note(Feature3D::AmbientOcclusion, low ? "low preset" : "unavailable on this renderer");
    } else if (ao.enabled && !high) {
        ao.half_resolution = true;
    }
    if (scene.contact_shadows.enabled && (!high || !can.contact_shadows)) {
        scene.contact_shadows.enabled = false;
        note(Feature3D::ContactShadows, !high ? "requires high preset" : "unavailable on this renderer");
    }
    if (scene.global_illumination.enabled && (low || !can.global_illumination)) {
        scene.global_illumination.enabled = false;
        note(Feature3D::GlobalIllumination, low ? "low preset" : "unavailable on this renderer");
    }
    result.samples = view.samples;
    result.anisotropy = scene.anisotropy;
    result.shadow_resolution = lights.shadow_resolution;
    result.local_shadow_resolution = lights.local_shadow_resolution;
    return result;
}

} // namespace

GraphicsSelection3D apply_graphics_preset3d(GraphicsPreset3D preset, const RendererCapabilities3D& capabilities,
                                            Scene3D& scene, ViewOptions3D& view) {
    return apply(preset, capabilities, scene, view);
}

GraphicsSelection3D apply_graphics_preset3d(GraphicsPreset3D preset, const RendererCapabilities3D& capabilities,
                                            SceneEnvironment3D& environment) {
    return apply(preset, capabilities, environment, environment.view);
}

} // namespace kin
