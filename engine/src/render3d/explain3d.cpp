#include "explain3d.hpp"

#include <algorithm>
#include <array>

namespace kin {

const char* feature_name3d(Feature3D feature) {
    switch (feature) {
    case Feature3D::SunShadows:
        return "sun shadows";
    case Feature3D::LocalShadows:
        return "local shadows";
    case Feature3D::ContactShadows:
        return "contact shadows";
    case Feature3D::SkyLight:
        return "sky light";
    case Feature3D::FogSkyColor:
        return "fog colour from the sky";
    case Feature3D::FogSunShadows:
        return "fog sun shadows";
    case Feature3D::VolumetricFog:
        return "volumetric fog";
    case Feature3D::Clouds:
        return "clouds";
    case Feature3D::AmbientOcclusion:
        return "ambient occlusion";
    case Feature3D::Reflections:
        return "screen-space reflections";
    case Feature3D::GlobalIllumination:
        return "global illumination";
    case Feature3D::AreaLightInterleave:
        return "area light interleave";
    case Feature3D::Subsurface:
        return "subsurface scattering";
    case Feature3D::Decals:
        return "decals";
    case Feature3D::TemporalAntiAliasing:
        return "temporal anti-aliasing";
    case Feature3D::TemporalUpscaling:
        return "temporal upscaling";
    case Feature3D::MotionBlur:
        return "motion blur";
    case Feature3D::DepthOfField:
        return "depth of field";
    case Feature3D::LensFilmGrade:
        return "lens, film and grade";
    case Feature3D::Glow:
        return "glow";
    case Feature3D::AutoExposure:
        return "auto exposure";
    case Feature3D::LevelsOfDetail:
        return "levels of detail";
    case Feature3D::OcclusionCulling:
        return "occlusion culling";
    case Feature3D::Count:
        break;
    }
    return "";
}

void explain3d(const Scene3D& scene, const ViewOptions3D& view, const RendererCapabilities3D& can, bool hdr_output,
               FeatureNotes3D& out) {
    out.count = 0;
    const auto note = [&](Feature3D feature, const char* why) {
        for (const FeatureNote3D& n : out.all())
            if (n.feature == feature)
                return; // (the first reason stands)
        if (out.count < out.notes.size())
            out.notes[out.count++] = {feature, why};
    };
    constexpr const char* no_device = "this device cannot";
    const Lights3D& lights = scene.lights;
    const CameraEffects3D& effects = scene.camera_effects;
    const auto shines = [](const DirectionalLight3D& l) {
        return l.color.r + l.color.g + l.color.b > 0.0f && length_squared(l.direction) > 0.0f;
    };
    const bool sun = shines(lights.sun) && !(scene.baked_lighting && lights.sun.bake == LightBake3D::Baked);
    const Vec3f area = lights.shadow_area.size();
    const bool no_area = !(area.x > 0.0f && area.y >= 0.0f && area.z > 0.0f);
    const bool taa = scene.taa.enabled && can.temporal_aa;
    const bool tonemapped = view.hdr || view.bloom > 0.0f;
    const bool float_picture = tonemapped || taa || (effects.motion_blur.enabled && can.motion_blur);
    const bool perspective = scene.camera.projection == Projection3D::Perspective;
    constexpr const char* needs_float = "needs an HDR view (ViewOptions3D::hdr) or temporal anti-aliasing";
    constexpr const char* needs_perspective = "not with an orthographic camera";

    if (scene.taa.enabled && !can.temporal_aa)
        note(Feature3D::TemporalAntiAliasing, no_device);
    if (view.render_scale < 1.0f && !scene.taa.enabled)
        note(Feature3D::TemporalUpscaling,
             "the view shades at a lower resolution (ViewOptions3D::render_scale), which needs Scene3D::taa");
    // Shadows.
    if (sun && lights.sun_shadow_strength > 0.0f && no_area)
        note(Feature3D::SunShadows, "Lights3D::shadow_area is empty: set the box the sun's shadows fall in");
    if (lights.fill_shadow.enabled && shines(lights.fill) && no_area)
        note(Feature3D::SunShadows, "the fill light's: Lights3D::shadow_area is empty");
    const auto asked = [](const auto& list) {
        return static_cast<std::size_t>(
            std::count_if(list.begin(), list.end(), [](const auto& l) { return l.shadow_enabled; }));
    };
    const std::size_t points = asked(lights.points), spots = asked(lights.spots);
    if (points + spots > 0 && !can.local_shadows)
        note(Feature3D::LocalShadows, no_device);
    else if (points > lights.max_shadowed_points)
        note(Feature3D::LocalShadows, "more point lights ask for a shadow than Lights3D::max_shadowed_points");
    else if (spots > lights.max_shadowed_spots)
        note(Feature3D::LocalShadows, "more spot lights ask for a shadow than Lights3D::max_shadowed_spots");
    if (scene.contact_shadows.enabled) {
        if (!can.contact_shadows)
            note(Feature3D::ContactShadows, no_device);
        else if (!sun || lights.sun_shadow_strength <= 0.0f)
            note(Feature3D::ContactShadows, "they are the sun's, which does not shine or casts no shadow");
    }
    // The sky and the air.
    if (lights.sky_lights_scene && !(scene.sky.enabled && scene.sky.mode == SkyMode3D::Procedural))
        note(Feature3D::SkyLight, "Lights3D::sky_lights_scene needs the procedural sky (Scene3D::sky)");
    if (scene.fog.enabled && scene.fog.colour_from_sky && scene.sky.mode == SkyMode3D::Image)
        note(Feature3D::FogSkyColor, "the sky is a picture: Fog3D::colour is used");
    if (scene.fog.sun_shadows) {
        if (!scene.fog.enabled)
            note(Feature3D::FogSunShadows, "the fog is off");
        else if (scene.fog.sun_scatter <= 0.0f)
            note(Feature3D::FogSunShadows, "the fog scatters no sunlight (Fog3D::sun_scatter)");
        else if (!float_picture)
            note(Feature3D::FogSunShadows, needs_float);
        else if (!perspective)
            note(Feature3D::FogSunShadows, needs_perspective);
        else if (no_area)
            note(Feature3D::FogSunShadows, "the sun has no shadows (Lights3D::shadow_area is empty)");
    }
    if (scene.fog.volumetric.enabled) {
        if (!scene.fog.enabled)
            note(Feature3D::VolumetricFog, "the fog is off");
        else if (!float_picture)
            note(Feature3D::VolumetricFog, needs_float);
        else if (!perspective)
            note(Feature3D::VolumetricFog, needs_perspective);
    }
    if (scene.clouds.enabled && (scene.clouds.bottom == scene.clouds.top || scene.clouds.density <= 0.0f))
        note(Feature3D::Clouds, "the layer has no height or no density");
    // Screen space and indirect light.
    if (scene.ambient_occlusion.enabled && !can.ambient_occlusion)
        note(Feature3D::AmbientOcclusion, no_device);
    if (scene.ssr.enabled && !perspective)
        note(Feature3D::Reflections, needs_perspective);
    const GlobalIllumination3D& gi = scene.global_illumination;
    if (gi.enabled) {
        const Vec3f size = gi.area.size();
        if (!can.global_illumination)
            note(Feature3D::GlobalIllumination, no_device);
        else if (scene.baked_lighting)
            note(Feature3D::GlobalIllumination, "the bake's light takes its place in what reads the bake");
        else if (!(size.x > 0.0f && size.y > 0.0f && size.z > 0.0f))
            note(Feature3D::GlobalIllumination, "GlobalIllumination3D::area is empty");
        if (gi.emitters == GiEmitters3D::Exact && gi.area_lights.interleave > 1 && !taa)
            note(Feature3D::AreaLightInterleave, "needs temporal anti-aliasing: every texel is made each frame");
    }
    if (!scene.decals().empty() && !can.decals)
        note(Feature3D::Decals, no_device);
    // The camera's effects and the view's output.
    if (effects.motion_blur.enabled) {
        if (!can.motion_blur)
            note(Feature3D::MotionBlur, no_device);
        else if (view.render_scale < 1.0f && !scene.taa.enabled)
            note(Feature3D::MotionBlur, "a view with a render_scale below 1 needs Scene3D::taa");
    }
    if (effects.depth_of_field.enabled) {
        if (!can.depth_of_field)
            note(Feature3D::DepthOfField, no_device);
        else if (!float_picture)
            note(Feature3D::DepthOfField, needs_float);
        else if (!perspective)
            note(Feature3D::DepthOfField, needs_perspective);
    }
    if (effects.lens_film_or_grade() && !float_picture)
        note(Feature3D::LensFilmGrade, needs_float);
    if (effects.glow.shapes_glow()) {
        if (!can.glow)
            note(Feature3D::Glow, no_device);
        else if (view.bloom <= 0.0f)
            note(Feature3D::Glow, "the view was made without bloom (ViewOptions3D::bloom)");
    }
    if (view.auto_exposure.enabled) {
        if (!can.auto_exposure)
            note(Feature3D::AutoExposure, no_device);
        else if (!tonemapped)
            note(Feature3D::AutoExposure, "the view keeps no light past white to expose (ViewOptions3D::hdr or bloom)");
        else if (hdr_output)
            note(Feature3D::AutoExposure, "the HDR 2D pipeline tonemaps, not the view");
    }
    if (scene.lod.occlusion.enabled) {
        if (!can.occlusion_culling)
            note(Feature3D::OcclusionCulling, no_device);
        else if (!scene.lod.enabled)
            note(Feature3D::OcclusionCulling, "needs Lod3D::enabled");
        else if (!scene.debug.gpu_culling)
            note(Feature3D::OcclusionCulling, "needs the GPU's cut (Scene3D::debug.gpu_culling)");
    }
    // What the draws ask for, looked through only where something could be missing, and once for each of a few scenes
    // at their draws' revision (not every draw's material every render).
    struct DrawScan {
        u64 identity = 0, revision = 0;
        bool levels = false, subsurface = false;
    };
    thread_local std::array<DrawScan, 4> draw_scans{};
    thread_local u32 draw_scan_next = 0;
    auto known = std::ranges::find_if(draw_scans, [&](const DrawScan& a) {
        return a.identity == scene.draw_identity() && a.revision == scene.draw_revision();
    });
    if (known == draw_scans.end()) {
        known = draw_scans.begin() + (draw_scan_next++ % draw_scans.size());
        *known = {
            scene.draw_identity(), scene.draw_revision(),
            std::ranges::any_of(
                scene.draws(),
                [](const Scene3D::Draw& d) { return d.mesh.level_count() > 1 || d.mesh.has_clusters(); }),
            std::ranges::any_of(scene.draws(), [](const Scene3D::Draw& d) { return d.material.subsurface > 0.0f; })};
    }
    if (scene.lod.enabled && !scene.draws().empty() && !known->levels)
        note(Feature3D::LevelsOfDetail, "no mesh drawn has levels or clusters (MeshOptions3D::levels, clusters)");
    if ((!float_picture || !can.subsurface) && known->subsurface)
        note(Feature3D::Subsurface, can.subsurface ? needs_float : no_device);
}

} // namespace kin
