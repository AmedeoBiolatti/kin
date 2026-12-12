#include "frame_recipe3d.hpp"

namespace kin {
namespace {
using detail::FrameStage3D;
struct Recipe {
    ResourceGraphDesc graph;
    std::vector<detail::FrameOperation3D> operations;

    GraphResource resource(GraphResourceDesc value) {
        graph.resources.push_back(std::move(value));
        return static_cast<u32>(graph.resources.size() - 1);
    }
    void add(FrameStage3D stage, GraphPassDesc pass) {
        operations.push_back({stage, "kin3d." + pass.name});
        graph.passes.push_back(std::move(pass));
    }
};

Recipe build_frame() {
    Recipe f;
    // Tokens keep the existing ownership of backend resources and their histories.
    const auto geometry = f.resource({.name = "geometry", .imported = true});
    const auto clusters = f.resource({.name = "clusters"});
    const auto local_shadows = f.resource({.name = "local_shadows"});
    const auto gi_attributes = f.resource({.name = "gi_attributes"});
    const auto gi_probes = f.resource({.name = "gi_probes"});
    const auto sun_shadow = f.resource({.name = "sun_shadow"});
    const auto prepass = f.resource({.name = "prepass"});
    const auto occlusion = f.resource({.name = "occlusion"});
    const auto overlay_velocity = f.resource({.name = "overlay_velocity"});
    const auto colour = f.resource({.name = "colour"});
    const auto fog_colour = f.resource({.name = "fog_colour"});
    const auto resolved = f.resource({.name = "resolved"});
    const auto pick = f.resource({.name = "pick"});
    const auto output = f.resource({.name = "output", .exported = true});
    const auto portal_sun_shadow = f.resource({.name = "portal_sun_shadow"});
    const auto camera_effects = f.resource({.name = "camera_effects"});
    const auto focused = f.resource({.name = "focused"});
    const auto scattered = f.resource({.name = "scattered"});
    const auto clouds = f.resource({.name = "clouds"});
    const auto cloud_light = f.resource({.name = "cloud_light"});
    f.add(FrameStage3D::Clusters, {.name = "clusters", .reads = {geometry}, .writes = {clusters}});
    f.add(FrameStage3D::LocalShadows,
          {.name = "local_shadows", .reads = {geometry, clusters}, .writes = {local_shadows, portal_sun_shadow}});
    f.add(FrameStage3D::GiScene, {.name = "gi_scene", .reads = {geometry, local_shadows}, .writes = {gi_attributes}});
    f.add(FrameStage3D::GiProbes,
          {.name = "gi_probes", .reads = {gi_attributes, portal_sun_shadow}, .writes = {gi_probes}});
    f.add(FrameStage3D::SunShadow, {.name = "sun_shadow", .reads = {geometry, clusters}, .writes = {sun_shadow}});
    f.add(FrameStage3D::Clouds, {.name = "clouds", .reads = {}, .writes = {clouds}});
    f.add(FrameStage3D::Prepass,
          {.name = "prepass", .reads = {clusters, gi_probes, sun_shadow, clouds}, .writes = {prepass}});
    f.add(FrameStage3D::Occluders, {.name = "occluders", .reads = {prepass}, .writes = {occlusion}});
    f.add(FrameStage3D::OverlayVelocity,
          {.name = "overlay_velocity", .reads = {prepass, occlusion}, .writes = {overlay_velocity}});
    f.add(FrameStage3D::Subsurface, {.name = "subsurface",
                                     .reads = {clusters, local_shadows, gi_probes, sun_shadow, prepass, occlusion,
                                               overlay_velocity, portal_sun_shadow},
                                     .writes = {scattered}});
    f.add(FrameStage3D::CloudsTrace, {.name = "clouds_trace", .reads = {prepass, clouds}, .writes = {cloud_light}});
    f.add(FrameStage3D::Main, {.name = "main",
                               .reads = {clusters, local_shadows, gi_probes, sun_shadow, prepass, occlusion,
                                         overlay_velocity, portal_sun_shadow, scattered, clouds, cloud_light},
                               .writes = {colour}});
    f.add(FrameStage3D::FogSun, {.name = "fog_sun", .reads = {colour, sun_shadow}, .writes = {fog_colour}});
    f.add(FrameStage3D::TemporalResolve,
          {.name = "temporal_resolve", .reads = {fog_colour, overlay_velocity}, .writes = {resolved}});
    f.add(FrameStage3D::DepthOfField, {.name = "depth_of_field", .reads = {resolved}, .writes = {focused}});
    f.add(FrameStage3D::MotionBlur, {.name = "motion_blur", .reads = {focused}, .writes = {camera_effects}});
    f.add(FrameStage3D::Picking,
          {.name = "picking", .reads = {geometry, clusters}, .writes = {pick}, .after = {"motion_blur"}});
    f.add(FrameStage3D::Output, {.name = "output", .reads = {camera_effects, pick}, .writes = {output}});
    return f;
}
} // namespace

const ResourceGraphDesc& stock_frame_graph3d() {
    static const auto recipe = build_frame().graph;
    return recipe;
}

bool detail::FramePlan3D::prepare() {
    if (graph)
        return true;
    auto recipe = build_frame();
    ResourceGraphCompiler compiler;
    const auto& plan = compiler.compile(recipe.graph, graph_feature::rendering3d);
    // Reference recording uses declaration order. Every declared operation must be reachable.
    if (!plan || plan.order.size() != recipe.operations.size() || plan.order.size() > frame_graph_passes3d)
        return false;
    graph = std::make_shared<const CompiledResourceGraph>(plan);
    operations = std::move(recipe.operations);
    compile_ms = compiler.stats().last_compile_ms;
    return true;
}
} // namespace kin
