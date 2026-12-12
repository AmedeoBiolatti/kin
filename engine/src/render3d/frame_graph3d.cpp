#include "frame_recipe3d.hpp"

#include <algorithm>
#include <utility>

namespace kin {
namespace {
using detail::FrameStage3D;
struct Recipe {
    ResourceGraphDesc graph;
    GraphResource bloom_scratch = graph_no_slot;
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

Recipe build_frame(detail::FrameConfig3D config = {}) {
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
    const auto camera_effects = config.linear ? f.resource({.name = "camera_effects",
                                                            .kind = GraphResourceKind::RenderAttachment,
                                                            .format = TextureFormat::Rgba16Float,
                                                            .size = config.size,
                                                            .persistent = true})
                                              : f.resource({.name = "camera_effects"});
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
    GraphResource depth = graph_no_slot, normals = graph_no_slot;
    if (config.geometry) {
        // Both belong to the view. Velocity occupies BA of the normal target when TAA needs it.
        depth = f.resource({.name = "geometry_depth",
                            .kind = GraphResourceKind::RenderAttachment,
                            .format = config.depth,
                            .size = config.shading,
                            .persistent = true});
        normals = f.resource({.name = config.velocity ? "geometry_normal_motion" : "geometry_normals",
                              .kind = GraphResourceKind::RenderAttachment,
                              .format = config.velocity ? TextureFormat::Rgba16Float : TextureFormat::Rg16Float,
                              .size = config.shading,
                              .persistent = true});
        f.add(FrameStage3D::Prepass,
              {.name = "prepass", .reads = {clusters, gi_probes, sun_shadow, clouds}, .writes = {depth, normals}});
        f.add(FrameStage3D::ScreenSpace,
              {.name = "screen_space", .reads = {depth, normals, gi_probes, sun_shadow, clouds}, .writes = {prepass}});
    } else {
        f.add(FrameStage3D::Prepass,
              {.name = "prepass", .reads = {clusters, gi_probes, sun_shadow, clouds}, .writes = {prepass}});
    }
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
    const auto filter = [&](GraphResource input, Vec2i extent) {
        const auto filtered = f.resource({.name = "filtered_colour",
                                          .kind = GraphResourceKind::RenderAttachment,
                                          .format = TextureFormat::Rgba16Float,
                                          .size = extent});
        f.add(FrameStage3D::CameraFilter, {.name = "camera_filter",
                                           .reads = {input, depth, normals},
                                           .writes = {filtered},
                                           .required_features = graph_feature::attachments});
        return filtered;
    };
    const auto temporal_input =
        config.filter && config.before_temporal ? filter(fog_colour, config.shading) : fog_colour;
    f.add(FrameStage3D::TemporalResolve,
          {.name = "temporal_resolve", .reads = {temporal_input, overlay_velocity}, .writes = {resolved}});
    f.add(FrameStage3D::DepthOfField, {.name = "depth_of_field", .reads = {resolved}, .writes = {focused}});
    f.add(FrameStage3D::MotionBlur, {.name = "motion_blur", .reads = {focused}, .writes = {camera_effects}});
    f.add(FrameStage3D::Picking,
          {.name = "picking", .reads = {geometry, clusters}, .writes = {pick}, .after = {"motion_blur"}});
    const auto picture =
        config.filter && !config.before_temporal ? filter(camera_effects, config.size) : camera_effects;
    GraphPassDesc finish{.name = "output", .reads = {picture, pick}, .writes = {output}};
    if (config.bloom) {
        const Vec2i half{std::max(1, config.size.x / 2), std::max(1, config.size.y / 2)};
        const auto result = f.resource({.name = "bloom",
                                        .kind = GraphResourceKind::RenderAttachment,
                                        .format = TextureFormat::Rgba16Float,
                                        .size = half});
        GraphPassDesc bloom{.name = config.custom_bloom ? "custom_bloom" : "bloom",
                            .reads = {picture},
                            .writes = {result},
                            .required_features = graph_feature::attachments};
        if (!config.custom_bloom) {
            f.bloom_scratch = f.resource({.name = "bloom_scratch",
                                          .kind = GraphResourceKind::RenderAttachment,
                                          .format = TextureFormat::Rgba16Float,
                                          .size = half});
            bloom.writes.push_back(f.bloom_scratch);
        }
        f.add(FrameStage3D::Bloom, std::move(bloom));
        finish.reads.push_back(result);
    }
    if (config.exposure) {
        // One backend-owned adaptation buffer. Its old and new contents are ordered tokens.
        const auto history = f.resource({.name = "previous_exposure", .imported = true});
        const auto adapted = f.resource({.name = "adapted_exposure", .persistent = true});
        f.add(FrameStage3D::Exposure, {.name = "exposure",
                                       .reads = {picture, history},
                                       .writes = {adapted},
                                       .required_features = graph_feature::compute});
        finish.reads.push_back(adapted);
    }
    f.add(FrameStage3D::Output, std::move(finish));
    return f;
}
} // namespace

const ResourceGraphDesc& stock_frame_graph3d() {
    static const auto recipe = build_frame().graph;
    return recipe;
}

bool detail::FramePlan3D::prepare(FrameConfig3D requested) {
    if (graph && config == requested)
        return true;
    auto recipe = build_frame(requested);
    ResourceGraphCompiler compiler;
    const auto& plan = compiler.compile(recipe.graph, graph_feature::rendering3d | graph_feature::attachments |
                                                          graph_feature::compute);
    // Reference recording uses declaration order. Every declared operation must be reachable.
    if (!plan || plan.order.size() != recipe.operations.size() || plan.order.size() > max_frame_graph_passes3d)
        return false;
    graph = std::make_shared<const CompiledResourceGraph>(plan);
    bloom_scratch_slot =
        recipe.bloom_scratch == graph_no_slot ? graph_no_slot : plan.lifetimes[recipe.bloom_scratch].slot;
    config = requested;
    operations = std::move(recipe.operations);
    compile_ms = compiler.stats().last_compile_ms;
    return true;
}
} // namespace kin
