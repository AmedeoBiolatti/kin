#pragma once

#include <kin/render3d/graphics3d.hpp>
#include <kin/save/save_store.hpp>
#include <kin/scene/scene_session3d.hpp>
#include <stdexcept>

namespace camp_walk {
using namespace kin;

inline GraphicsPreset3D saved_graphics(const SaveStore& store) {
    const auto settings = store.read_settings();
    if (settings.result.ok)
        return parse_graphics_preset3d(settings.payload.string_at("graphics")).value_or(GraphicsPreset3D::Auto);
    return GraphicsPreset3D::Auto;
}

inline SaveResult save_graphics(SaveStore& store, GraphicsPreset3D preset) {
    return store.write_settings(
        [&](JsonWriter& json) { json.begin_object().field("graphics", graphics_preset_name3d(preset)).end_object(); });
}

// Keep the original in the candidate world. A failed reload leaves the active level's settings intact.
struct Graphics {
    u32 sun_resolution, local_resolution;
    bool ao, half_resolution, contact_shadows, gi;
    GraphicsSelection3D selection;

    // Restore only the settings reduced by a lower tier. Leave live edits to lighting and exposure alone.
    void restore(SceneEnvironment3D& scene) const {
        scene.lights.shadow_resolution = sun_resolution;
        scene.lights.local_shadow_resolution = local_resolution;
        scene.ambient_occlusion.enabled = ao;
        scene.ambient_occlusion.half_resolution = half_resolution;
        scene.contact_shadows.enabled = contact_shadows;
        scene.global_illumination.enabled = gi;
    }
};

inline void install_graphics(SceneSession3DContext& context, GraphicsPreset3D preset,
                             const RendererCapabilities3D& can) {
    auto entity = context.instance.by_authored_id.at("environment");
    auto* environment = entity.get_mut<SceneEnvironment3D>();
    if (!environment)
        throw std::runtime_error("Camp walk needs a SceneEnvironment3D");
    Graphics graphics{.sun_resolution = environment->lights.shadow_resolution,
                      .local_resolution = environment->lights.local_shadow_resolution,
                      .ao = environment->ambient_occlusion.enabled,
                      .half_resolution = environment->ambient_occlusion.half_resolution,
                      .contact_shadows = environment->contact_shadows.enabled,
                      .gi = environment->global_illumination.enabled};
    graphics.selection = apply_graphics_preset3d(preset, can, *environment);
    context.world.raw().set(std::move(graphics));
}

inline Status3D change_graphics(SceneSession3D& session, GraphicsPreset3D preset, const RendererCapabilities3D& can) {
    auto& graphics = *session.world()->raw().get_mut<Graphics>();
    GraphicsSelection3D selection;
    const auto result = session.reconfigure<SceneEnvironment3D>(
        session.handle(session.entity("environment")), [&](SceneEnvironment3D& environment) {
            graphics.restore(environment);
            selection = apply_graphics_preset3d(preset, can, environment);
        });
    if (result)
        graphics.selection = selection;
    return result;
}
} // namespace camp_walk
