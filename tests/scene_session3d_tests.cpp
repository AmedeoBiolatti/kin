#include "result3d_helpers.hpp"
#include "skin_fixtures.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <kin/assets/content.hpp>
#include <kin/audio/audio.hpp>
#include <kin/ecs/animator.hpp>
#include <kin/ecs/audio.hpp>
#include <kin/ecs/system.hpp>
#include <kin/physics3d/world3d.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/terrain3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/color_grading.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/scene/baked_lighting_scene3d.hpp>
#include <kin/scene/planar_views3d.hpp>
#include <kin/scene/reflection_probes3d.hpp>
#include <kin/scene/scene_frame3d.hpp>
#include <kin/scene/scene_loader3d.hpp>
#include <kin/scene/scene_session3d.hpp>
#include <limits>
#include <stdexcept>

namespace {
using namespace kin;
void check(const auto& value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
}
struct Scratch {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("kin-session3d-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() { std::filesystem::create_directories(path); }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};
void write(const std::filesystem::path& path, std::string_view text) {
    std::ofstream(path, std::ios::binary) << text;
    // File systems can have coarse timestamp resolution. Deliberately advance
    // it for deterministic polling tests without sleeping.
    static int revision = 0;
    std::filesystem::last_write_time(path,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::seconds(++revision));
}
std::string read(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}
constexpr auto prefab = R"({"schema":"kin.prefab/1","id":"prop","root":"root","entities":[
  {"id":"root","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"parts.glb"},
  "Collider3D":{"kind":"box","half_extents":[0.5,0.5,0.5]},"RigidBody3D":{"motion":"dynamic"}}}]})";
constexpr auto scene = R"({"schema":"kin.scene/1","entities":[
  {"id":"camera","components":{"Transform3D":{"position":[0,0,8]},"SceneCamera3D":{"fov":60}}},
  {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"ambient":[1,1,1]}}}],
  "prefabs":[{"id":"prop","asset":"prop.kinprefab"}]})";
constexpr auto textured = R"({"schema":"kin.scene/1","entities":[
  {"id":"quad","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"shared-a.gltf"}}}]})";

void cpu() {
    Scratch scratch;
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    write(scratch.path / "prop.kinprefab", prefab);
    write(scratch.path / "test.kinscene", scene);
    SceneAssetRuntime runtime;
    check(runtime.load(scratch.path / "test.kinscene", scratch.path, world.components(), {4096, 3}),
          "bounded shared scene load failed");
    check(runtime.entity_count() == 3, "expanded entity budget is incorrect");
    check(!runtime.load(scratch.path / "test.kinscene", scratch.path, world.components(), {4096, 2}),
          "expanded entity limit ignored");
    check(!runtime.load(scratch.path / "test.kinscene", scratch.path, world.components(), {8, 3}),
          "source byte limit ignored");
    check(!runtime.load(scratch.path / "missing.kinscene", scratch.path / "elsewhere", world.components()),
          "missing load accepted");
    check(runtime.scene_path() == scratch.path / "test.kinscene" && runtime.asset_root() == scratch.path &&
              runtime.entity_count() == 3,
          "failed load replaced previous source metadata");
    check(runtime.instantiate(world), "shared runtime instantiate failed");
    auto root = runtime.instance().by_authored_id.at("prop");
    check(!runtime.instantiate(world) && root.alive(), "repeated instantiate orphaned existing entities");
    std::filesystem::remove(scratch.path / "prop.kinprefab");
    check(runtime.poll_changes() == SceneAssetRuntimeChange::PrefabAsset, "deleted prefab not detected");
    runtime.clear(world);
    check(!root.alive(), "shared runtime clear failed");
    std::filesystem::remove(scratch.path / "test.kinscene");
    check(runtime.poll_changes() == SceneAssetRuntimeChange::SceneAsset, "deleted scene not detected");
}

// Environment options can change through the ordinary world API as well as editor field edits. A cached
// session view must follow both shading scale and history density, even when every other option is unchanged.
void gpu_temporal_view_options(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    if (!r3d.capabilities().temporal_upscaling)
        return;
    Scratch scratch;
    write(scratch.path / "temporal.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}}]})");
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    SceneSession3D session{r3d, assets, options};
    check(session.load("temporal.kinscene"), "temporal view fixture failed");
    const auto environment = session.entity("environment");
    auto settings = *environment.get<SceneEnvironment3D>();
    settings.taa.enabled = true;
    for (const Vec2f scales : {Vec2f{2.f / 3.f, 1.f}, Vec2f{2.f / 3.f, 1.5f}, Vec2f{2.f / 3.f, 2.f}, Vec2f{1.f, 1.f}}) {
        const auto previous = session.view()->backend();
        settings.view.render_scale = scales.x;
        settings.view.temporal_history_scale = scales.y;
        environment.raw().set<SceneEnvironment3D>(settings);
        check(session.collect(), "temporal environment update failed");
        check(session.view()->backend() != previous, "temporal environment update reused stale view");
        const Vec2i shading{int(std::ceil(160 * scales.x)), int(std::ceil(120 * scales.x))};
        check(session.view()->render_resolution() == shading, "temporal environment shading resolution is stale");
        check(session.view_options()->render_scale == scales.x &&
                  session.view_options()->temporal_history_scale == scales.y,
              "temporal environment view options are stale");
        check(session.render(), "temporal environment render failed");
        check(r3d.debug_stats().taa_dispatches == (scales.y > 1.f ? 2u : 1u),
              "temporal environment history density is stale");
        renderer.present();
    }
}

// Motion blur and depth of field authored in a scene (SceneEnvironment3D's motion_blur* and depth_of_field, dof_*):
// applied to the scene; the blur runs from the second frame (the first has no history), also over a view shading at a
// lower resolution, the depth of field from the first; out-of-range values are rejected.
void gpu_camera_effect_settings(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    if (!r3d.capabilities().motion_blur)
        return;
    Scratch scratch;
    // A two-point look that swaps red and blue, and a lens-dirt picture.
    write(scratch.path / "swap.cube", "LUT_3D_SIZE 2\n0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n");
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "shared pixel.png", scratch.path / "dirt.png");
    write(scratch.path / "blur.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"taa_enabled":true,"motion_blur":true,
        "motion_blur_shutter_angle":90,"motion_blur_samples":8,"motion_blur_camera_scale":0.5,
        "depth_of_field":true,"dof_focus_distance":3,"dof_aperture":1.4,"dof_autofocus":true,
        "dof_focus_point":[0.25,0.75],"lens_vignette":0.4,"lens_chromatic_aberration":0.005,"film_grain":0.2,
        "grade_tone_curve":"agx","grade_temperature":0.3,"grade_contrast":1.2,"grade_saturation":0.8,
        "glow_wide":true,"grade_lut":"swap.cube","glow_dirt":"dirt.png","glow_ghosts":0.5,"glow_ghost_count":3,"glow_streaks":2,"glow_streak_tint":[1,0.5,0.25]}}}]})");
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    SceneSession3D session{r3d, assets, options};
    check(session.load("blur.kinscene"), "motion blur scene failed");
    const MotionBlur3D& blur = session.scene()->camera_effects.motion_blur;
    check(blur.enabled && blur.shutter_angle == 90 && blur.samples == 8 && blur.camera_scale == 0.5f,
          "motion blur settings were not applied");
    const DepthOfField3D& dof = session.scene()->camera_effects.depth_of_field;
    check(dof.enabled && dof.focus_distance == 3 && dof.aperture == 1.4f && dof.autofocus &&
              dof.focus_point == Vec2f{0.25f, 0.75f},
          "depth of field settings were not applied");
    const CameraEffects3D& effects = session.scene()->camera_effects;
    check(effects.lens.vignette == 0.4f && effects.lens.chromatic_aberration == 0.005f && effects.film.grain == 0.2f &&
              effects.grade.tone_curve == ToneCurve3D::Agx && effects.grade.temperature == 0.3f &&
              effects.grade.contrast == 1.2f && effects.grade.saturation == 0.8f,
          "lens, film and grade settings were not applied");
    check(effects.glow.wide && effects.glow.ghosts == 0.5f && effects.glow.ghost_count == 3 &&
              effects.glow.streaks == 2.0f && effects.glow.streak_tint.g == 0.5f,
          "glow settings were not applied");
    check(effects.grade.lut && effects.grade.lut->size() == 2 && effects.glow.dirt,
          "the look and the lens dirt named in the scene were not loaded");
    const auto dispatches = [&] {
        check(session.render(), "motion blur render failed");
        renderer.present();
        return r3d.debug_stats().motion_blur_dispatches;
    };
    check(dispatches() == 0 && r3d.debug_stats().dof_dispatches == (r3d.capabilities().depth_of_field ? 6u : 0u) &&
              r3d.debug_stats().camera_effect_draws == 1 && dispatches() == 4,
          "motion blur did not run from the second frame, or the depth of field from the first");
    if (r3d.capabilities().temporal_upscaling) {
        const auto environment = session.entity("environment");
        auto settings = *environment.get<SceneEnvironment3D>();
        settings.view.render_scale = 2.f / 3.f;
        settings.view.temporal_history_scale = 1.5f;
        environment.raw().set<SceneEnvironment3D>(settings);
        check(session.collect(), "scaled environment update failed");
        check(dispatches() == 0 && dispatches() == 4, "motion blur did not run over a scaled view");
    }
    write(scratch.path / "bad.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"motion_blur_samples":64}}}]})");
    check(!session.load("bad.kinscene"), "out-of-range motion blur samples accepted");
    write(scratch.path / "bad.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"dof_aperture":0.1}}}]})");
    check(!session.load("bad.kinscene"), "out-of-range depth of field aperture accepted");
    write(scratch.path / "bad.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"grade_tone_curve":"filmic"}}}]})");
    check(!session.load("bad.kinscene"), "an unknown tone curve accepted");
    write(scratch.path / "bad.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"glow_ghost_count":0}}}]})");
    check(!session.load("bad.kinscene"), "no ghosts' count accepted");
    write(scratch.path / "bad.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"grade_lut":"missing.cube"}}}]})");
    check(!session.load("bad.kinscene"), "a missing look accepted");
}

// Volumetric clouds authored in a scene (SceneEnvironment3D's clouds_* and clouds_weather): applied to the scene with
// the coverage map loaded as a data image, drawn; out-of-range values and a missing map are rejected.
void gpu_cloud_settings(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "shared pixel.png", scratch.path / "cover.png");
    write(scratch.path / "clouds.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"sky_enabled":true,"clouds_enabled":true,
        "clouds_coverage":0.8,"clouds_kind":0.3,"clouds_bottom":1200,"clouds_top":3500,"clouds_density":0.08,
        "clouds_wind":[4,0,-2],"clouds_shadows":false,"clouds_steps":48,"clouds_resolution":0.75,
        "clouds_weather":"cover.png","clouds_weather_scale":20000}}},
      {"id":"camera","components":{"Transform3D":{"position":[0,2,0]},"SceneCamera3D":{}}}]})");
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    SceneSession3D session{r3d, assets, options};
    check(session.load("clouds.kinscene"), "clouds scene failed");
    const Clouds3D& clouds = session.scene()->clouds;
    check(clouds.enabled && clouds.coverage == 0.8f && clouds.kind == 0.3f && clouds.bottom == 1200 &&
              clouds.top == 3500 && clouds.density == 0.08f && clouds.wind == Vec3f{4, 0, -2} && !clouds.shadows &&
              clouds.steps == 48 && clouds.resolution == 0.75f && clouds.weather_scale == 20000,
          "cloud settings were not applied");
    check(static_cast<bool>(clouds.weather_map), "the clouds' coverage map named in the scene was not loaded");
    check(session.render(), "clouds render failed");
    check(r3d.debug_stats().clouds, "the clouds were not drawn");
    renderer.present();
    for (const char* bad : {R"("clouds_coverage":1.5)", R"("clouds_bottom":4000,"clouds_top":3000)",
                            R"("clouds_steps":8)", R"("clouds_resolution":0.1)", R"("clouds_forward":1)"}) {
        write(scratch.path / "bad.kinscene", std::string(R"({"entities":[
          {"id":"environment","components":{"SceneEnvironment3D":{)") +
                                                 bad + "}}}]}");
        const std::string what = std::string("out-of-range cloud setting accepted: ") + bad;
        check(!session.load("bad.kinscene"), what.c_str());
    }
    write(scratch.path / "bad.kinscene", R"({"entities":[
      {"id":"environment","components":{"SceneEnvironment3D":{"clouds_weather":"missing.png"}}}]})");
    check(!session.load("bad.kinscene"), "a missing coverage map accepted");
}

void gpu_live_edits(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    write(scratch.path / "prop.kinprefab", prefab);
    write(
        scratch.path / "paint.kinmaterials",
        R"({"schema":"kin.materials3d/1","variants":{"red":{"material":{"color":[255,0,0,255]}},"blue":{"material":{"color":[0,0,255,255]}}}})");
    write(scratch.path / "edits.kinscene", R"({"entities":[
      {"id":"group","components":{"Transform3D":{}}},
      {"id":"child","parent":"group","components":{"Transform3D":{"position":[0,0,-4]},"Collider3D":{"half_extents":[0.5,0.5,0.5]}}},
      {"id":"smoke","components":{"Transform3D":{},"ParticleEmitter3D":{"rate":10,"max_particles":32}}},
      {"id":"smoke2","components":{"Transform3D":{},"ParticleEmitter3D":{"max_particles":32}}},
      {"id":"controller","components":{"Transform3D":{"position":[10,0,0]},"CharacterController3D":{}}},
      {"id":"camera","components":{"Transform3D":{"position":[0,0,8]},"SceneCamera3D":{}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}}],
      "prefabs":[{"id":"left","asset":"prop.kinprefab","overrides":{"root":{"Transform3D":{"position":[-3,3,0]},"ModelMaterials3D":{"asset":"paint.kinmaterials","variant":"red"}}}},
                 {"id":"right","asset":"prop.kinprefab","overrides":{"root":{"Transform3D":{"position":[3,3,0]},"ModelMaterials3D":{"asset":"paint.kinmaterials","variant":"red"}}}}]})");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    options.physics = World3DConfig{.max_bodies = 16,
                                    .max_body_pairs = 64,
                                    .max_contact_constraints = 64,
                                    .temp_memory_bytes = 1024 * 1024,
                                    .single_threaded = true};
    options.particle_limits = {4, 64, 80};
    options.max_edit_entities = 16;
    options.max_edit_fields = 8;
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* why) {
        if (!result)
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        check(result, why);
    };
    ok(session.load("edits.kinscene"), "live edit fixture failed");
    const auto left = session.entity("left"), right = session.entity("right"), smoke = session.entity("smoke"),
               group = session.entity("group"), child = session.entity("child");
    auto* world = session.world();
    const auto generation = session.generation();
    auto* view = session.view()->backend();
    auto& registry = world->components();
    const auto change = [&](kin::EcsEntity e, const char* c, const char* f, ComponentFieldValue v) {
        return registry.patch_field(e, c, f, v);
    };
    const auto right_body = session.bodies()->body_of(right.raw());
    auto left_body = session.bodies()->body_of(left.raw());
    session.physics()->set_linear_velocity(left_body, {2, 1, 0});
    session.physics()->set_angular_velocity(left_body, {0, .4f, 0});
    const auto model = left.get<ModelRenderer3D>()->model;
    ok(change(left, "Transform3D", "scale", Vec3f{2, 1, 1}), "registry scale edit failed");
    check(session.world() == world && session.generation() == generation && session.view()->backend() == view,
          "field edit replaced scene/view");
    check(left.get<Transform3D>()->scale == Vec3f{2, 1, 1} && right.get<Transform3D>()->scale == Vec3f{1, 1, 1},
          "scale edit changed prefab sibling");
    const auto resized = session.bodies()->body_of(left.raw());
    check(resized != left_body && !session.physics()->contains(left_body) && session.physics()->contains(resized),
          "collider was not replaced immediately");
    check(session.bodies()->body_of(right.raw()) == right_body, "unrelated body was rebuilt");
    check(session.physics()->user_id(resized) == left.id(), "replacement body lost active entity identity");
    check(session.physics()->linear_velocity(resized) == Vec3f{2, 1, 0} &&
              session.physics()->angular_velocity(resized) == Vec3f{0, .4f, 0},
          "body edit lost velocity");
    check(session.physics()->raycast({-3.8f, 5, 0}, {-3.8f, 1, 0}).has_value(),
          "resized collision geometry stayed narrow");
    const auto red = left.get<ModelMaterials3D>()->binding;
    ok(change(left, "ModelMaterials3D", "variant", std::string("blue")), "material edit failed");
    check(left.get<ModelMaterials3D>()->binding != red && right.get<ModelMaterials3D>()->binding == red &&
              left.get<ModelRenderer3D>()->model == model,
          "material edit lost sharing/isolation");
    const auto blue = left.get<ModelMaterials3D>()->binding;
    world->events().record(true);
    auto before = world->events().dirty_state().last_event_sequence;
    check(!change(left, "ModelMaterials3D", "variant", std::string("missing")), "unknown material variant accepted");
    check(!change(left, "ModelMaterials3D", "variant", std::string(65537, 'x')), "oversized edit text accepted");
    check(left.get<ModelMaterials3D>()->variant == "blue" && left.get<ModelMaterials3D>()->binding == blue &&
              world->events().since(before).empty(),
          "failed material edit changed data/events");
    check(!change(left, "ModelRenderer3D", "asset", ComponentAssetRef{"absent.glb"}) &&
              left.get<ModelRenderer3D>()->model == model && left.get<ModelRenderer3D>()->asset.id == "parts.glb",
          "bad model edit changed binding/reference");
    const SceneFieldEdit3D invalid_batch[] = {{left, "Transform3D", "scale", Vec3f{3, 3, 3}},
                                              {smoke, "ParticleEmitter3D", "max_particles", u32{65}}};
    check(!session.edit(invalid_batch) && left.get<Transform3D>()->scale == Vec3f{2, 1, 1} &&
              session.bodies()->body_of(left.raw()) == resized,
          "failed batch partially committed");
    check(!change(smoke, "ParticleEmitter3D", "max_particles", u32{64 + 1}), "per-emitter particle cap ignored");
    check(!change(smoke, "ParticleEmitter3D", "max_particles", u32{64}),
          "global particle budget omitted untouched emitters");
    // Individual caps pass, but scene-wide capacity must include untouched smoke2.
    const SceneFieldEdit3D capacity[] = {{smoke, "ParticleEmitter3D", "max_particles", u32{64}},
                                         {session.entity("smoke2"), "ParticleEmitter3D", "max_particles", u32{64}}};
    check(!session.edit(capacity) && smoke.get<ParticleEmitter3D>()->system.desc.max_particles == 32,
          "global particle cap ignored");
    ok(session.step(.1f), "live fixture step failed");
    const auto count = smoke.get<ParticleEmitter3D>()->system.count();
    check(count > 0, "particle fixture did not emit");
    ok(change(smoke, "ParticleEmitter3D", "rate", f32{3}), "particle rate edit failed");
    check(smoke.get<ParticleEmitter3D>()->system.count() == count, "particle edit reset living particles");
    const auto saved = build_scene_asset(*world);
    check(saved.ok() && saved.scene->prefabs.size() == 2, "live edits broke linked scene saving");
    ok(change(smoke, "ParticleEmitter3D", "emitting", false), "stop emitting failed");
    std::filesystem::copy_file(scratch.path / "paint.kinmaterials", scratch.path / "paint2.kinmaterials");
    ok(change(left, "ModelMaterials3D", "asset", ComponentAssetRef{"paint2.kinmaterials"}),
       "live material reference edit failed");
    write(scratch.path / "paint2.kinmaterials", read(scratch.path / "paint2.kinmaterials") + "\n");
    ok(change(smoke, "ParticleEmitter3D", "rate", f32{2}), "unrelated particle edit failed");
    check(session.changed_sources() == std::vector<std::filesystem::path>{scratch.path / "paint2.kinmaterials"},
          "live watch missing or unrelated source change acknowledged");
    check(!change(smoke, "ParticleEmitter3D", "texture", ComponentAssetRef{"missing.png"}) &&
              smoke.get<ParticleEmitter3D>()->texture_asset.id.empty(),
          "bad particle texture changed reference");
    const auto child_body = session.bodies()->body_of(child.raw());
    ok(change(group, "Transform3D", "scale", Vec3f{2, 2, 2}), "parent transform edit failed");
    check(session.bodies()->body_of(child.raw()) != child_body &&
              session.physics()->raycast({.8f, 3, -8}, {.8f, -3, -8}).has_value(),
          "descendant collider did not follow parent edit");
    check(!change(group, "Transform3D", "scale", Vec3f{-1, 1, 1}), "negative transform scale accepted");
    const auto controller = session.entity("controller");
    const auto character = session.bodies()->character_of(controller.raw());
    check(!change(controller, "CharacterController3D", "radius", f32{.4f}) &&
              session.bodies()->character_of(controller.raw()) == character,
          "unsupported live controller edit was applied");
    auto camera = session.entity("camera");
    check(!change(camera, "SceneCamera3D", "near", f32{2000}) && camera.get<SceneCamera3D>()->camera.z_near < 1,
          "invalid camera range committed");
    const SceneFieldEdit3D camera_range[] = {{camera, "SceneCamera3D", "near", f32{2000}},
                                             {camera, "SceneCamera3D", "far", f32{3000}}};
    ok(session.edit(camera_range), "valid cross-field camera batch rejected");
    const auto environment = session.entity("environment");
    check(!change(environment, "SceneEnvironment3D", "samples", u32{3}) && session.view()->backend() == view,
          "bad view edit committed");
    ok(change(environment, "SceneEnvironment3D", "samples", u32{2}), "view edit failed");
    check(session.view()->backend() != view, "view edit did not prepare replacement");
    // A later failed body in the same batch must discard earlier candidates.
    const auto body_before = session.bodies()->body_of(left.raw());
    const auto live_count = session.physics()->body_count();
    const SceneFieldEdit3D bad_bodies[] = {{left, "Collider3D", "half_extents", Vec3f{1, 1, 1}},
                                           {right, "Collider3D", "radius", f32{-1}},
                                           {right, "Collider3D", "kind", std::string("sphere")}};
    check(!session.edit(bad_bodies) && session.bodies()->body_of(left.raw()) == body_before &&
              session.physics()->body_count() == live_count,
          "body failure leaked/replaced candidates");
    const auto constraint = session.physics()->create_constraint({.a = body_before, .b = right_body});
    check(constraint.valid(), "constraint fixture failed");
    check(!change(left, "Collider3D", "half_extents", Vec3f{1, 1, 1}) && session.physics()->contains(body_before),
          "constrained body was replaced");
    session.physics()->destroy_constraint(constraint);
    kin::EcsWorld foreign;
    register_builtin_editor_components(foreign);
    auto other = foreign.entity().set(Transform3D{});
    const SceneFieldEdit3D foreign_edit{other, "Transform3D", "scale", Vec3f{2, 2, 2}};
    check(!session.edit(std::span(&foreign_edit, 1)), "foreign-world edit accepted");
    auto spawned_asset = parse_prefab_asset(
        R"({"id":"spawned","root":"root","entities":[{"id":"root","components":{"Transform3D":{"position":[8,0,0]},"Collider3D":{"half_extents":[0.3,0.3,0.3]}}}]})",
        registry);
    check(spawned_asset.ok(), "spawn fixture parse failed");
    auto spawned = instantiate_prefab(*world, *spawned_asset.prefab, {}, registry);
    check(spawned.ok() && spawned.root.get<Collider3D>()->half_extents == Vec3f{.3f, .3f, .3f},
          "live edit policy intercepted prefab construction");
    session.bodies()->sync_bodies();
    const SceneFieldEdit3D runtime_edit{spawned.root, "Collider3D", "half_extents", Vec3f{.6f, .3f, .3f}};
    ok(session.edit(std::span(&runtime_edit, 1)), "explicit runtime entity editing failed");
    auto parent = group;
    for (int i = 0; i < 17; ++i)
        parent = world->entity().set(Transform3D{}).child_of(parent);
    check(!change(group, "Transform3D", "scale", Vec3f{3, 3, 3}) && group.get<Transform3D>()->scale == Vec3f{2, 2, 2},
          "affected entity/ancestor budget ignored");
    world->raw().defer_begin();
    check(!change(left, "Transform3D", "scale", Vec3f{2, 2, 2}), "deferred edit accepted");
    world->raw().defer_end();
    renderer.clear();
    ok(session.render(), "edited scene could not render");
    renderer.present();
    ok(session.prepare("edits.kinscene"), "pending edit fixture failed");
    check(!change(left, "ModelMaterials3D", "variant", std::string("red")), "edit accepted with prepared replacement");
    assert(session.cancel());
    // Capacity failure: one body fills this world; old one must stay queryable.
    write(scratch.path / "full.kinscene",
          R"({"entities":[{"id":"box","components":{"Transform3D":{},"Collider3D":{}}}]})");
    options.physics->max_bodies = 1;
    SceneSession3D full{r3d, assets, options};
    check(full.load("full.kinscene"), "full capacity fixture failed");
    const auto box = full.entity("box");
    const auto body = full.bodies()->body_of(box.raw());
    check(!full.world()->components().patch_field(box, "Collider3D", "radius", f32{2}) &&
              full.bodies()->body_of(box.raw()) == body && full.physics()->body_count() == 1,
          "no-spare-capacity edit damaged active body");
}

void gpu_session(Renderer2D& renderer) {
    Scratch scratch;
    for (auto file : {"parts.glb", "shared-a.gltf", "shared pixel.png"})
        std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / file, scratch.path / file);
    write(scratch.path / "prop.kinprefab", prefab);
    write(scratch.path / "test.kinscene", scene);
    write(scratch.path / "textured.kinscene", textured);
    write(scratch.path / "custom.txt", "ready");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    bool fail = false, bad_body = false;
    int initialized = 0, composed = 0, stepped = 0;
    std::weak_ptr<IMeshBackend3D> prepared_mesh;
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.physics = World3DConfig{.max_bodies = 128,
                                    .max_body_pairs = 256,
                                    .max_contact_constraints = 256,
                                    .temp_memory_bytes = 1024 * 1024,
                                    .single_threaded = true,
                                    .max_events = 128};
    options.register_components = [&](kin::EcsWorld& world) {
        world.components().data("GameMarker").field_bool("ready", true);
        world.systems().register_native<SceneCamera3D>(
            {.id = "game.camera.tick",
             .writes = {"SceneCamera3D"},
             .run = [&](kin::EcsEntity, SceneCamera3D&, SystemContext&) { ++stepped; }});
    };
    options.initialize = [&](SceneSession3DContext& context) {
        ++initialized;
        check(context.world.components().find("GameMarker") != nullptr, "game component registration omitted");
        context.dependencies.push_back("custom.txt");
        if (bad_body)
            context.world.entity("bad")
                .set(Transform3D{})
                .set(Collider3D{.kind = Collider3D::Kind::Sphere, .radius = -1});
        if (fail)
            throw std::runtime_error("game setup rejected");
    };
    options.compose = [&](SceneSession3DContext& context, Scene3D&) {
        ++composed;
        if (auto entity = context.world.entities().find_by_authored_id("candidate"))
            prepared_mesh = entity.get<ModelRenderer3D>()->model->parts[0].mesh.backend();
    };
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* message) {
        if (!result)
            for (const auto& error : session.diagnostics())
                std::cerr << error << '\n';
        check(result, message);
    };
    check(!session.active() && !session.step(.01f) && !session.activate(),
          "empty session accepted simulation/activation");
    ok(session.prepare("test.kinscene"), "first prepare failed");
    check(session.prepared() && !session.active() && session.generation() == 0, "prepare activated early");
    ok(session.activate(), "first activate failed");
    check(session.physics() && session.physics()->body_count() == 1 && session.bodies(),
          "optional physics not initialized");
    auto* initial_world = session.world();
    const auto first = session.entity("prop");
    check(first && session.entity("camera") && session.instance()->by_authored_id.size() == 3,
          "authored entity lookup failed");
    auto model = first.get<ModelRenderer3D>()->model;
    check(model && model->parts.size() == 3, "incomplete model binding");
    const auto original_y = first.get<Transform3D>()->position.y;
    ok(session.step(1.f / 60), "scene step failed");
    check(stepped == 1, "registered game systems were not stepped");
    check(first.get<Transform3D>()->position.y < original_y, "scene step did not simulate physics");
    check(first.raw().owns<Transform3D>() &&
              first.raw().target(flecs::IsA).get<Transform3D>()->position.y == original_y,
          "physics writeback changed shared prefab transform");
    check(!session.step(std::numeric_limits<float>::quiet_NaN()), "NaN dt accepted");
    renderer.clear();
    ok(session.render(), "scene render failed");
    renderer.present();
    check(r3d.stats().instances == 3 && composed >= 2, "scene collection incomplete");
    auto* target = session.view()->backend();
    auto generation = session.generation();
    ok(session.prepare("test.kinscene"), "second prepare failed");
    check(session.world() == initial_world && first.alive() && session.generation() == generation,
          "prepare touched active world");
    check(!session.resize({200, 120}), "resize accepted while candidate retained");
    assert(session.cancel());
    check(!session.prepared() && session.world() == initial_world, "cancel touched active world");
    std::filesystem::copy_file(scratch.path / "parts.glb", scratch.path / "candidate.glb");
    write(
        scratch.path / "candidate.kinscene",
        R"({"entities":[{"id":"candidate","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"candidate.glb"}}}]})");
    ok(session.prepare("candidate.kinscene"), "unique candidate preparation failed");
    check(!prepared_mesh.expired(), "candidate was not bound");
    assert(session.cancel());
    check(prepared_mesh.expired() && session.world() == initial_world, "cancel retained candidate GPU resources");
    ok(session.reload(), "unchanged reload failed");
    check(session.generation() == generation + 1 && session.view()->backend() == target &&
              session.entity("prop").get<ModelRenderer3D>()->model == model,
          "unchanged reload duplicated art/view or failed to advance generation");
    check(session.changed_sources().empty() && session.reload_if_changed().value == SceneSession3DReload::Unchanged,
          "unchanged sources reloaded");

    const auto preserved = [&] {
        check(session.world() == initial_world && session.view()->backend() == target &&
                  session.generation() == generation && session.entity("prop").get<ModelRenderer3D>()->model == model &&
                  !session.prepared() && !session.diagnostics().empty(),
              "failed replacement modified active scene or omitted diagnostics");
    };
    initial_world = session.world();
    generation = session.generation();
    write(scratch.path / "test.kinscene", "broken");
    check(!session.reload_if_changed(), "broken scene reloaded");
    preserved();
    write(scratch.path / "test.kinscene", scene);
    std::filesystem::remove(scratch.path / "prop.kinprefab");
    check(!session.reload(), "deleted prefab reloaded");
    preserved();
    write(scratch.path / "prop.kinprefab", prefab);
    write(
        scratch.path / "bad.kinscene",
        R"({"schema":"kin.scene/1","entities":[{"id":"x","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"absent.glb"}}}]})");
    check(!session.load("bad.kinscene"), "missing art accepted");
    preserved();
    write(scratch.path / "bad.kinscene",
          R"({"schema":"kin.scene/1","entities":[{"id":"x","components":{"SceneEnvironment3D":{"samples":64}}}]})");
    check(!session.load("bad.kinscene"), "bad view settings accepted");
    preserved();
    write(scratch.path / "bad.kinscene", R"({"schema":"kin.scene/1","script":"logic.lua","entities":[]})");
    check(!session.load("bad.kinscene"), "missing Lua script accepted");
    preserved();
    fail = true;
    check(!session.reload(), "failed game initialization accepted");
    preserved();
    fail = false;
    bad_body = true;
    check(!session.reload(), "invalid physics accepted");
    preserved();
    bad_body = false;
    ok(session.reload(), "valid scene could not recover from failures");
    write(scratch.path / "custom.txt", "updated");
    check(session.changed_sources() == std::vector<std::filesystem::path>{scratch.path / "custom.txt"},
          "custom dependency missing");
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "custom dependency reload failed");
    write(scratch.path / "prop.kinprefab", prefab);
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "prefab edit reload failed");
    check(initialized >= 8, "initialization not rerun on replacement");
    ok(session.resize({192, 128}), "valid viewport resize failed");
    check(session.view()->size() == Vec2i{192, 128}, "view resize ignored");

    // A corrupt texture must reject replacement even though the low-level model
    // loader permits materials without textures. The old scene stays usable.
    ok(session.load("textured.kinscene"), "textured scene failed");
    auto textured_model = session.entity("quad").get<ModelRenderer3D>()->model;
    check(std::ranges::find(textured_model->source_files, scratch.path / "shared pixel.png") !=
              textured_model->source_files.end(),
          "decoded external image dependency absent");
    const auto png = read(scratch.path / "shared pixel.png");
    write(scratch.path / "shared pixel.png", "bad png");
    check(!session.reload_if_changed() && session.entity("quad").get<ModelRenderer3D>()->model == textured_model,
          "corrupt external texture replaced active model");
    renderer.clear();
    ok(session.render(), "last good textured scene stopped rendering");
    renderer.present();
    write(scratch.path / "shared pixel.png", png);
    check(session.reload_if_changed().value == SceneSession3DReload::Activated &&
              session.entity("quad").get<ModelRenderer3D>()->model != textured_model,
          "external image reload reused stale model");
    write(scratch.path / "shared-a.gltf", read(scratch.path / "shared-a.gltf") + "\n");
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "model source edit not reloaded");

    // Turn the tiny quad's embedded buffer into an external buffer without
    // another checked-in fixture. The layout is 12 position floats, 8 UV floats,
    // followed by six 32-bit indices (the fixture's existing buffer views).
    auto external = read(scratch.path / "shared-a.gltf");
    const auto uri = external.find("data:application/octet-stream;base64,");
    check(uri != std::string::npos, "fixture buffer URI missing");
    external.replace(uri, external.find('"', uri) - uri, "quad.bin");
    const float vertices[] = {-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0};
    const u32 indices[] = {0, 1, 2, 0, 2, 3};
    {
        std::ofstream bin(scratch.path / "quad.bin", std::ios::binary);
        bin.write(reinterpret_cast<const char*>(vertices), sizeof(vertices));
        bin.write(reinterpret_cast<const char*>(indices), sizeof(indices));
    }
    write(scratch.path / "shared-a.gltf", external);
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "external buffer scene failed");
    write(scratch.path / "quad.bin", read(scratch.path / "quad.bin") + std::string(1, '\0'));
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "external buffer edit not reloaded");
    std::filesystem::remove(scratch.path / "quad.bin");
    check(!session.reload_if_changed(), "missing external buffer accepted");
    // Restore the original embedded buffer before archive checks.
    write(scratch.path / "shared-a.gltf", read(std::filesystem::path(KIN_TEST_MODELS) / "shared-a.gltf"));
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "buffer failure did not recover");

    std::weak_ptr<IMeshBackend3D> weak = session.entity("quad").get<ModelRenderer3D>()->model->parts[0].mesh.backend();
    assert(session.unload());
    check(!session.active() && !session.world() && !session.view() && weak.expired(),
          "unload pinned world/mesh resources");
    model.reset();
    textured_model.reset();
    assets.trim();
    check(assets.stats().model_entries == 0 && assets.stats().texture_entries == 0,
          "weak asset cache retained scene resources");
    for (int i = 0; i < 4; ++i) {
        ok(session.load("test.kinscene"), "repeated load failed");
        assert(session.unload());
    }
    check(assets.stats().model_entries == 0, "repeated load/unload retained models");

    SceneSession3DOptions bounded;
    bounded.viewport = {64, 64};
    bounded.view.samples = 1;
    bounded.warm_up = false;
    bounded.limits = {4096, 2};
    SceneSession3D limited{r3d, assets, bounded};
    check(limited.load("textured.kinscene") && !limited.physics(), "default session unexpectedly allocated physics");
    auto* limited_world = limited.world();
    check(!limited.load("test.kinscene") && limited.world() == limited_world, "entity limit destroyed active scene");
    bounded.max_dependencies = 1;
    SceneSession3D dependencies{r3d, assets, bounded};
    check(!dependencies.load("textured.kinscene") && !dependencies.active(), "dependency limit ignored");

    // Pack remounts use the existing content utilities. Ownership identity must
    // detect a new mapping even when archive size and timestamps are identical.
    Scratch archives;
    const auto archive = archives.path / "scene.kinpak";
    check(write_content_pack(scratch.path, archive).ok, "scene archive write failed");
    const auto mount = archives.path / "virtual";
    mount_content_pack(mount, ContentPack::open(archive));
    {
        Assets3D packed_assets{r3d, mount};
        // Use a normal dependency budget for the packed model's external image.
        SceneSession3DOptions pack_options;
        pack_options.viewport = {64, 64};
        pack_options.view.samples = 1;
        SceneSession3D packed_session{r3d, packed_assets, pack_options};
        check(packed_session.load("textured.kinscene"), "packed scene load failed");
        mount_content_pack(mount, ContentPack::open(archive));
        check(!packed_session.changed_sources().empty() &&
                  packed_session.reload_if_changed().value == SceneSession3DReload::Activated,
              "content pack remount not reloaded");
    }
    unmount_content_pack(mount);

    // A nested prefab participates in the same transactional source watches.
    const auto leaf =
        R"({"id":"leaf","root":"root","entities":[{"id":"root","components":{"Transform3D":{},"Collider3D":{}}}]})";
    write(scratch.path / "leaf.kinprefab", leaf);
    write(
        scratch.path / "nested.kinprefab",
        R"({"id":"container","root":"root","entities":[{"id":"root","components":{"Transform3D":{}}}],"prefabs":[{"id":"child","asset":"leaf.kinprefab"}]})");
    write(scratch.path / "nested.kinscene", R"({"prefabs":[{"id":"nested","asset":"nested.kinprefab"}]})");
    {
        SceneSession3D nested{r3d, assets, options};
        check(nested.load("nested.kinscene") && nested.entity("nested.child") && nested.physics()->body_count() == 1,
              "composed physics scene failed");
        auto* active = nested.world();
        const auto generation = nested.generation();
        write(scratch.path / "leaf.kinprefab", "broken");
        check(!nested.reload_if_changed() && nested.world() == active && nested.generation() == generation &&
                  nested.step(1.f / 60),
              "bad nested edit discarded active simulation");
        write(scratch.path / "leaf.kinprefab", std::string(leaf) + "\n");
        check(nested.reload_if_changed().value == SceneSession3DReload::Activated && nested.entity("nested.child") &&
                  nested.physics()->body_count() == 1,
              "nested edit did not recover");
    }

    // CPU collision assets participate in the same transactional dependency
    // pipeline even when their source model has no visible renderer component.
    write(scratch.path / "solid.kincollider",
          R"({"schema":"kin.collider3d/1","shape":{"kind":"convex_hull","mesh":"parts.glb"}})");
    write(
        scratch.path / "collision.kinscene",
        R"({"entities":[{"id":"solid","components":{"Transform3D":{},"Collider3D":{"asset":"solid.kincollider"}}}]})");
    {
        SceneSession3D collision{r3d, assets, options};
        check(collision.load("collision.kinscene"), "collision asset scene failed");
        auto* active = collision.world();
        auto shape = collision.entity("solid").get<Collider3D>()->asset_binding;
        const auto source_model = read(scratch.path / "parts.glb");
        write(scratch.path / "parts.glb", source_model + " ");
        check(!collision.changed_sources().empty(), "invisible collision model dependency not watched");
        write(scratch.path / "parts.glb", source_model);
        write(scratch.path / "solid.kincollider",
              R"({"schema":"kin.collider3d/1","shape":{"kind":"box","scale":[0,1,1]}})");
        check(!collision.reload_if_changed() && collision.world() == active &&
                  collision.entity("solid").get<Collider3D>()->asset_binding == shape && collision.step(1.f / 60),
              "bad collision edit replaced running world");
        write(scratch.path / "solid.kincollider", R"({"schema":"kin.collider3d/1","shape":{"kind":"box"}})");
        check(collision.reload_if_changed().value == SceneSession3DReload::Activated && collision.world() != active,
              "collision reload did not recover");
    }

    if (r3d.capabilities().skinning) {
        const auto content = std::filesystem::path(KIN_TEST_SUMMIT);
        {
            Assets3D camp_assets{r3d, content};
            SceneSession3D camp{r3d, camp_assets, options};
            check(camp.load("scenes/camp.kinscene") && camp.entity("survivor") && camp.step(1.f / 60),
                  "real camp scene failed");
            auto hero = camp.entity("survivor");
            const auto time = hero.get<Animator3D>()->player.time();
            const auto model = hero.get<SkinnedMeshRenderer3D>()->model;
            check(
                camp.world()->components().patch_field(hero, "SkinnedMeshRenderer", "tint", Color::rgb(220, 230, 255)),
                "live skinned tint edit failed");
            check(hero.get<Animator3D>()->player.time() == time && hero.get<SkinnedMeshRenderer3D>()->model == model,
                  "compatible skinned edit reset animation/geometry");
            renderer.clear();
            check(camp.render(), "real camp render failed");
            renderer.draw_texture(camp.view()->texture(), {0, 0, 160, 120});
            std::vector<u8> pixels;
            Vec2i size;
            check(renderer.read_rgba({0, 0, 160, 120}, pixels, size) && size == Vec2i{160, 120},
                  "camp readback failed");
            // A textured camp must contain visible detail, not just a cleared view.
            const auto [minimum, maximum] = std::minmax_element(pixels.begin(), pixels.end());
            check(maximum != pixels.end() && int(*maximum) - int(*minimum) > 40 && r3d.stats().instances >= 5,
                  "camp render is incomplete");
            if (const auto* capture = std::getenv("KIN_TEST_SESSION_CAPTURE"))
                check(renderer.save_png(capture), "camp capture failed");
            renderer.present();
        }

        for (auto dir : {"kenney-character", "animations"})
            std::filesystem::create_directories(scratch.path / dir);
        for (auto file :
             {"kenney-character/survivor.glb", "animations/survivor.kinanim", "animations/survivor.kinanimator"})
            std::filesystem::copy_file(content / file, scratch.path / file);
        write(scratch.path / "hero.kinprefab", read(content / "prefabs/survivor.kinprefab"));
        write(scratch.path / "hero.kinscene", R"({"prefabs":[{"id":"hero","asset":"hero.kinprefab"}]})");
        ok(session.load("hero.kinscene"), "animated scene failed");
        check(session.entity("hero").get<AnimatorAsset3D>()->configuration->machine_asset ==
                  scratch.path / "animations/survivor.kinanim",
              "machine dependency path absent");
        write(scratch.path / "animations/survivor.kinanim", read(scratch.path / "animations/survivor.kinanim") + "\n");
        check(session.reload_if_changed().value == SceneSession3DReload::Activated, "machine edit not reloaded");
        const auto config = read(scratch.path / "animations/survivor.kinanimator");
        write(scratch.path / "animations/survivor.kinanimator", config + "\n");
        check(session.reload_if_changed().value == SceneSession3DReload::Activated,
              "animator config edit not reloaded");
        auto* running = session.world();
        write(scratch.path / "animations/survivor.kinanimator", "broken");
        check(!session.reload_if_changed() && session.world() == running, "broken animator replaced scene");
        write(scratch.path / "animations/survivor.kinanimator", config);
        check(session.reload_if_changed().value == SceneSession3DReload::Activated, "animator failure did not recover");

        // The clips of another file, for another skeleton: watched, and fitted again when that file changes.
        auto lent = config;
        lent.replace(
            lent.find(R"("layers": [])"), 12,
            R"("clips": ["animations/Wave.gltf"], "layers": [{"clip": "Wave", "mask_joint": "left_upper_arm"}])");
        const auto wave = [&](f32 degrees) {
            const auto person = skin_fixtures::make_biped();
            AnimClip3D clip;
            clip.name = "mixamo.com";
            clip.duration = 1;
            clip.channels.resize(person.joint_count());
            clip.channels[skin_fixtures::biped::elbow_l].rotation.times = {0, 1};
            clip.channels[skin_fixtures::biped::elbow_l].rotation.values = {Quatf{},
                                                                            Quatf::axis_angle({0, 0, 1}, degrees)};
            write(scratch.path / "animations/Wave.gltf", skin_fixtures::make_animation_gltf(person, {clip}));
        };
        wave(30);
        write(scratch.path / "animations/survivor.kinanimator", lent);
        ok(session.reload_if_changed().value == SceneSession3DReload::Activated, "clips of another file refused");
        const auto last_turn = [&] {
            const auto hero = session.entity("hero");
            const auto* clip = find_clip3d(hero, "Wave");
            check(clip && !clip->channels.empty(), "clip of another file lost");
            const auto& skeleton = hero.get<SkinnedMeshRenderer3D>()->model->skeletons[0];
            const auto& turns = clip->channels[std::size_t(find_joint(skeleton, "left_lower_arm"))].rotation.values;
            check(turns.size() == 2, "clip of another file not fitted");
            return turns[1];
        };
        const auto before = last_turn();
        wave(70);
        check(session.reload_if_changed().value == SceneSession3DReload::Activated && !(last_turn() == before),
              "edited clips not reloaded");
        running = session.world();
        write(scratch.path / "animations/Wave.gltf", "broken");
        check(!session.reload_if_changed() && session.world() == running, "broken clips replaced scene");
        wave(30);
        check(session.reload_if_changed().value == SceneSession3DReload::Activated && last_turn() == before,
              "clips failure did not recover");
    }
}

// Lifecycle requests and a prepared replacement: cancelled with a reason, never held for another scene.
void gpu_prepared_requests(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    write(scratch.path / "prop.kinprefab", prefab);
    write(scratch.path / "test.kinscene", scene);
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    options.physics = World3DConfig{.max_bodies = 16,
                                    .max_body_pairs = 64,
                                    .max_contact_constraints = 64,
                                    .temp_memory_bytes = 1024 * 1024,
                                    .single_threaded = true};
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* message) {
        if (!result)
            for (const auto& error : session.diagnostics())
                std::cerr << error << '\n';
        check(result, message);
    };
    using Status = SceneRequestStatus3D;
    ok(session.load("test.kinscene"), "request fixture load failed");
    auto commands = session.commands();
    EcsCommandBuffer buffer;
    std::string error;
    const auto submit = [&] {
        auto ticket = commands.spawn(buffer, "prop.kinprefab");
        check(buffer.flush(*session.world(), error), "request flush failed");
        return ticket;
    };
    const auto says_cancelled_not_held = [](const SceneRequest3D& ticket) {
        return ticket.status() == Status::Cancelled && ticket.error().find("cancelled, not held") != std::string::npos;
    };

    // Queued before the candidate and after it: both are cancelled by the next step, with the reason, and nothing is
    // run.
    auto before = submit();
    ok(session.prepare("test.kinscene"), "request candidate failed");
    auto during = submit();
    check(before.status() == Status::Pending && during.status() == Status::Pending, "request executed before a step");
    ok(session.step(1.f / 60), "step with a prepared replacement failed");
    check(says_cancelled_not_held(before) && says_cancelled_not_held(during) && session.runtime_prefabs() == 0,
          "requests were held or run while a replacement was prepared");
    // Cancelling the candidate does not bring them back; a request made now runs.
    assert(session.cancel());
    ok(session.step(1.f / 60), "step after cancel failed");
    check(before.status() == Status::Cancelled && during.status() == Status::Cancelled &&
              session.runtime_prefabs() == 0,
          "a cancelled request ran after the replacement was cancelled");
    auto after = submit();
    ok(session.step(1.f / 60), "step with a fresh request failed");
    check(after.status() == Status::Succeeded && session.runtime_prefabs() == 1, "request after cancel did not run");

    // Still queued when the candidate is activated: it belongs to the old scene, which is gone; the new one starts
    // clean.
    auto queued = submit();
    ok(session.prepare("test.kinscene") && session.activate(), "request activation failed");
    check(queued.status() == Status::Cancelled && queued.error().find("replaced") != std::string::npos &&
              session.runtime_prefabs() == 0,
          "request survived the scene it was made for");
    commands = session.commands();
    auto fresh = submit();
    ok(session.step(1.f / 60), "step in the new scene failed");
    check(fresh.status() == Status::Succeeded && session.runtime_prefabs() == 1,
          "new scene's endpoint did not run its request");
}
// Without a GPU (an SDL_Renderer over the dummy video driver: what a server or a CI job without a GPU has, no 3D): the
// whole session but drawing, on CPU-only models, over the real camp and its prefabs.
// Animators in a 3D scene: a .kinanim's tracks place, turn and size entities (Transform3D's fields, by vec3 and quat
// keys), a child's too, as the session steps; their world placings follow. An edit to what plays plays that from its
// start; one naming a file that can't be read is refused.
void animators() {
    Scratch scratch;
    write(scratch.path / "door.kinanim", R"(
animation swing
  clip 1
    track Transform3D.position
      key 0 vec3 0 0 0 linear
      key 1 vec3 2 0 0 linear
    track Transform3D.rotation target=panel
      key 0 quat 0 0 0 1 linear
      key 1 quat 0 0.7071068 0 0.7071068 linear

animation lift
  clip 1
    track Transform3D.scale
      key 0 vec3 1 1 1 linear
      key 1 vec3 1 3 1 linear
)");
    write(scratch.path / "door.kinscene", R"({"entities":[
      {"id":"door","name":"door","components":{"Transform3D":{},"Animator":{"asset":"door.kinanim","animation":"swing"}}},
      {"id":"panel","name":"panel","parent":"door","components":{"Transform3D":{"position":[1,0,0]}}}]})");
    App app{{.mode = AppMode::Headless}};
    auto& window = app.create_window({.title = "scene-session-animators", .width = 64, .height = 64, .hidden = true});
    Renderer2D renderer{window};
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {64, 64};
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* message) {
        if (!result)
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        check(result, message);
    };
    ok(session.load("door.kinscene"), "animated scene load failed");
    const auto door = session.entity("door"), panel = session.entity("panel");
    check(door && panel && door.get<Animator>()->library, "the door's Animator is not bound");
    const auto near = [](f32 a, f32 b) { return std::abs(a - b) < 1e-3f; };
    for (int i = 0; i < 5; ++i)
        ok(session.step(0.1f), "animated step failed");
    const auto half = std::sqrt(0.5f);
    const Vec3f at = door.get<Transform3D>()->position;
    const Quatf turned = panel.get<Transform3D>()->rotation;
    // Halfway: a metre along, a quarter turn's half (a turn eased the short way at a steady speed).
    check(near(at.x, 1.0f) && near(at.y, 0.0f) && near(at.z, 0.0f), "a vec3 track did not place the door");
    const f32 eighth = std::sin(3.14159265f / 8.0f);
    check(near(turned.y, eighth) && near(turned.w, std::cos(3.14159265f / 8.0f)) && near(turned.x, 0.0f),
          "a quat track did not turn the panel");
    // The panel's world place: the door's, then its own a metre along, turned.
    const Mat4f world = panel.get<WorldTransform3D>()->matrix;
    check(near(world.at(0, 3), 2.0f), "the panel's world place did not follow its animated parent");
    for (int i = 0; i < 10; ++i)
        ok(session.step(0.1f), "animated step failed");
    check(near(door.get<Transform3D>()->position.x, 2.0f) && near(panel.get<Transform3D>()->rotation.y, half) &&
              door.get<Animator>()->finished,
          "an animation that ends stays on its last frame");

    const SceneFieldEdit3D lift[] = {{door, "Animator", "animation", std::string{"lift"}}};
    ok(session.edit(lift), "an edit to what an Animator plays was refused");
    ok(session.step(0.5f), "animated step failed");
    check(door.get<Animator>()->library && near(door.get<Transform3D>()->scale.y, 2.0f) &&
              !door.get<Animator>()->finished,
          "the edited Animator did not play its new animation from its start");
    const SceneFieldEdit3D missing[] = {{door, "Animator", "asset", std::string{"absent.kinanim"}}};
    check(!session.edit(missing) && door.get<Animator>()->asset.id == "door.kinanim",
          "an Animator naming a file that can't be read was accepted");
}

void headless() {
    App app{{.mode = AppMode::Headless}};
    auto& window = app.create_window({.title = "scene-session-headless", .width = 64, .height = 64, .hidden = true});
    Renderer2D renderer{window};
    Renderer3D r3d{renderer};
    check(!r3d.available(), "the headless renderer has 3D");
    const auto content = std::filesystem::path(KIN_TEST_SUMMIT);
    Assets3D assets{r3d, content};

    // A CPU-only model is what read_model_data reads, with empty mesh handles that keep their counts, bounds and
    // joints.
    {
        const auto path = content / "kenney-character/survivor.glb";
        std::string error;
        const auto model = assets.load_model("kenney-character/survivor.glb").value_or({}).shared();
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(model && error.empty() && !model->skeletons.empty() && !model->clips.empty(),
              "CPU model lost its skeleton or clips");
        ModelData3D data;
        std::string _fixture_error;
        check(kin::test::read_value3d(kin::read_model_data(*read_content_file(path), path), data, _fixture_error),
              "reference model read failed");
        check(model->parts.size() == data.parts.size() && model->node_skeleton == data.node_skeleton &&
                  model->source_files == std::vector<std::filesystem::path>{path.lexically_normal()},
              "CPU model parts/sources differ");
        for (std::size_t i = 0; i < data.parts.size(); ++i) {
            const auto& part = model->parts[i];
            const auto& want = data.parts[i];
            const auto bounds = want.mesh.bounds();
            check(!part.mesh.valid() && part.name == want.name && part.skin == want.skin &&
                      std::ranges::equal(part.transform.m, want.transform.m) && part.node == want.node &&
                      std::ranges::equal(part.node_offset.m, want.node_offset.m) &&
                      part.mesh.vertex_count() == want.mesh.vertices.size() &&
                      part.mesh.skin_joint_count() == want.mesh.skin_joint_count() &&
                      part.mesh.bounds().min == bounds.min && part.mesh.bounds().max == bounds.max,
                  "CPU model part differs from its data");
        }
        check(model->bounds.max.y > model->bounds.min.y &&
                  assets.load_model("kenney-character/survivor.glb").value_or({}).shared() == model,
              "CPU model bounds/sharing");
        check(!assets.load_model("kenney-character/absent.glb").value_or({}) &&
                  !kin::diagnostics3d_text(assets.diagnostics()).empty(),
              "missing CPU model accepted");
    }

    AudioEngine audio{create_null_audio_backend(48000, 2), {}};
    audio.add_clip("dc", make_memory_audio_clip("dc", std::vector<f32>(48000, 0.5f), 1, 48000));
    AudioCatalog catalog;
    catalog.add_cue({.id = "hum",
                     .clips = {"dc"},
                     .bus = "sfx",
                     .loop = true,
                     .spatial = true,
                     .min_distance = 1.0f,
                     .max_distance = 40.0f});
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.pick = true;
    options.physics = World3DConfig{.max_bodies = 64,
                                    .max_body_pairs = 256,
                                    .max_contact_constraints = 256,
                                    .temp_memory_bytes = 1024 * 1024,
                                    .single_threaded = true};
    options.audio = &audio;
    options.audio_catalog = &catalog;
    int ticks = 0;
    options.register_components = [&](kin::EcsWorld& world) {
        world.systems().register_native<SceneCamera3D>(
            {.id = "game.headless.tick",
             .writes = {"SceneCamera3D"},
             .run = [&](kin::EcsEntity, SceneCamera3D&, SystemContext&) { ++ticks; }});
    };
    // The blue barrel hums, to the right of the camera (no AudioListener: the session's camera hears).
    options.initialize = [&](SceneSession3DContext& context) {
        context.world.entities().find_by_authored_id("blue-barrel").set(AudioEmitter{.cue = "hum"});
    };
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* message) {
        if (!result)
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        check(result, message);
    };
    ok(session.load("scenes/camp.kinscene"), "headless camp load failed");
    check(!session.bodies()->config().debug.enabled && session.bodies()->config().debug.contacts &&
              session.bodies()->config().debug.grips,
          "session debug defaults changed");
    check(session.active() && !session.view() && session.physics() && session.physics()->body_count() >= 3,
          "headless camp incomplete");
    const auto hero = session.entity("survivor");
    const auto barrel = session.entity("blue-barrel");
    check(hero && hero.get<SkinnedMeshRenderer3D>()->model &&
              !hero.get<SkinnedMeshRenderer3D>()->model->parts[0].mesh.valid(),
          "headless skinned model");
    const auto start = hero.get<Animator3D>()->player.time();
    const auto particles = [&] {
        u64 count = 0;
        session.world()->raw().each([&](const ParticleEmitter3D& e) { count += e.system.count(); });
        return count;
    };

    // Spawn, pool, commands, physics, queries and edits, all without a GPU.
    const auto crate = session.spawn("prefabs/camp-crate.kinprefab", {.position = Vec3f{0, 3, 3}}).value_or({});
    ok(bool(crate), "headless spawn failed");
    const auto crate_entity = session.resolve(crate.root);
    const auto prepared = session.preload("prefabs/camp-crate.kinprefab").value_or({});
    ok(bool(prepared), "headless preload failed");
    const auto pool = session.create_pool(prepared, {.capacity = 2}).value_or({});
    ok(bool(pool), "headless pool failed");
    auto pooled = session.spawn(pool, {.position = Vec3f{-3, 2, 3}}).value_or({});
    ok(bool(pooled) && session.pool_stats(pool).active == 1, "headless pool spawn failed");
    {
        struct MeshBackend final : IMeshBackend3D {};
        const Mesh3D mesh{std::make_shared<MeshBackend>(), 3, 3, {{-1, -1, -1}, {1, 1, 1}}};
        auto root = session.resolve(pooled.root);
        root.set(MeshRenderer3D{.mesh = mesh, .id = 123});
        ok(session.collect(), "pooled history collect failed");
        const auto identity = session.scene()->instances()[0].history_id;
        ok(identity != 0, "pooled history identity missing");
        ok(session.despawn(pooled), "history test lease return failed");
        pooled = session.spawn(pool, {.position = Vec3f{-3, 2, 3}}).value_or({});
        ok(bool(pooled) && session.resolve(pooled.root).id() == root.id(), "pool did not reuse physical entity");
        session.resolve(pooled.root).set(MeshRenderer3D{.mesh = mesh, .id = 123});
        ok(session.collect(), "reused history collect failed");
        ok(session.scene()->instances()[0].history_id != identity, "pooled lease inherited temporal history");
        // Keep the existing headless gameplay fixture unchanged.
        session.resolve(pooled.root).remove<MeshRenderer3D>();
    }

    auto commands = session.commands();
    EcsCommandBuffer buffer;
    std::string error;
    const auto request = commands.spawn(buffer, "prefabs/camp-crate.kinprefab", {.position = Vec3f{3, 2, 3}});
    check(buffer.flush(*session.world(), error), "headless request flush failed");
    for (int i = 0; i < 30; ++i)
        ok(session.step(1.f / 60), "headless step failed");
    check(ticks == 30 && request.status() == SceneRequestStatus3D::Succeeded && session.runtime_prefabs() == 3,
          "headless systems/commands");
    check(crate_entity.get<Transform3D>()->position.y < 3, "headless physics did not move the crate");
    check(hero.get<Animator3D>()->player.time() != start, "headless animation did not advance");
    check(particles() > 0, "headless particles did not emit");
    const auto hit = session.queries().raycast({0, 10, 3}, {0, -10, 3});
    check(hit && session.queries().resolve(*hit).id() == crate_entity.id(), "headless query did not find the crate");
    const SceneFieldEdit3D move[] = {{barrel, "Transform3D", "position", Vec3f{2.5f, 0, 0}}};
    ok(session.edit(move), "headless edit failed");
    // The same written as the scene file writes it (a tool's view.edit); a batch naming an entity, component or
    // field that is not there fails whole, changing nothing.
    const auto authored = [](std::string_view text) { return *parse_json(text).value; };
    ok(session.edit_authored(authored(R"([{"id":"blue-barrel","components":{"Transform3D":{"position":[3,0,0]}}}])")),
       "authored edit failed");
    check(barrel.get<Transform3D>()->position == Vec3f{3, 0, 0}, "authored edit did not move the barrel");
    for (const char* bad :
         {R"([{"id":"blue-barrel","components":{"Transform3D":{"position":[1,0,0]}}},{"id":"ghost","components":{}}])",
          R"([{"id":"blue-barrel","components":{"Transform3D":{"position":[1,0,0],"wobble":1}}}])",
          R"([{"id":"blue-barrel","components":{"Transform3D":{"position":"left"}}}])", R"({"id":"blue-barrel"})"}) {
        check(!session.edit_authored(authored(bad)) && barrel.get<Transform3D>()->position == Vec3f{3, 0, 0},
              "a bad authored edit was taken");
    }
    ok(session.despawn(pooled) && session.despawn(crate) && session.runtime_prefabs() == 1 &&
           session.pool_stats(pool).available == 2,
       "headless despawn");

    // The listener is the camera, and the barrel's hum comes from its right.
    ok(session.step(1.f / 60), "headless step after edits failed");
    check(barrel.get<AudioEmitter>()->playing && audio.active_voice_count() == 1,
          "headless session did not start the emitter");
    std::vector<f32> out(4800 * 2);
    audio.render(out);
    check(out[out.size() - 1] > out[out.size() - 2] * 1.2f,
          "emitter right of the session camera not heard on the right");

    // Collected on the CPU, with no view: render and pick say why they cannot.
    ok(session.collect(), "headless collect failed");
    check(session.scene()->camera.position == Vec3f{0, 3, 8}, "headless collection lost the camera");
    check(!session.render() && session.diagnostics() == std::vector<std::string>{"no renderer"},
          "headless render did not fail with its reason");
    check(!session.pick({80, 60}).value_or({}) && session.diagnostics() == std::vector<std::string>{"no renderer"},
          "headless pick did not fail with its reason");
    const auto generation = session.generation();
    ok(session.reload() && session.generation() == generation + 1 && !session.view(), "headless reload failed");
    check(session.resize({200, 100}), "headless resize failed");
}

// pick names the entity drawn under a pixel of the last render (its index, or a renderer id of its own), with the point
// there; nothing over the background; and says why without ViewOptions3D::pick, which an environment's view settings do
// not turn off.
// Physics through portals (PortalTraveller3D, carried after the physics step): a character walking into a portal comes
// out of its exit, turned with it (the exit faces +X, the entry +Z: walking -Z, it comes out walking +X), its facing,
// velocity and reported state turned; a ball thrown through keeps its speed, turned; neither is taken for a teleport.
void portal_travel() {
    App app{{.mode = AppMode::Headless}};
    auto& window =
        app.create_window({.title = "scene-session-portal-travel", .width = 64, .height = 64, .hidden = true});
    Renderer2D renderer{window};
    Renderer3D r3d{renderer};
    Scratch scratch;
    write(scratch.path / "travel.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"floor","components":{"Transform3D":{"position":[10,-0.1,0]},"Collider3D":{"kind":"box","half_extents":[20,0.1,20]}}},
      {"id":"entry","components":{"Transform3D":{"position":[0,1.5,0]},"Portal3D":{"size":[2,3],"exit":"exit"}}},
      {"id":"exit","components":{"Transform3D":{"position":[20,1.5,0],"rotation":[0,0.7071068,0,0.7071068]},
        "Portal3D":{"size":[2,3],"exit":"entry"}}},
      {"id":"walker","components":{"Transform3D":{"position":[0,0,2],"rotation":[0,1,0,0]},
        "CharacterController3D":{"radius":0.25,"height":1.8,"walk_speed":3,"facing":[0,1,0,0]},
        "PortalTraveller3D":{"height":1}}},
      {"id":"ball","components":{"Transform3D":{"position":[0.6,2,3]},"Collider3D":{"kind":"sphere","radius":0.1},
        "RigidBody3D":{"gravity_factor":0,"linear_velocity":[0,0,-4]},"PortalTraveller3D":{"height":0}}}]})");
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.warm_up = false;
    options.physics = World3DConfig{.max_bodies = 16,
                                    .max_body_pairs = 64,
                                    .max_contact_constraints = 64,
                                    .temp_memory_bytes = 1024 * 1024,
                                    .single_threaded = true};
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](bool result, const char* why) {
        if (!result)
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        check(result, why);
    };
    ok(bool(session.load("travel.kinscene")), "portal travel scene failed");
    auto walker = session.entity("walker"), ball = session.entity("ball");
    bool walker_through = false, ball_through = false;
    for (int i = 0; i < 120 && !(walker_through && ball_through); ++i) {
        auto* controller = walker.get_mut<CharacterController3D>();
        controller->input.move = {0, 1};
        controller->input.forward = controller->facing.rotate({0, 0, 1});
        ok(bool(session.step(1.0f / 60.0f)), "portal travel step failed");
        const Vec3f at = walker.get<Transform3D>()->position;
        if (!walker_through && at.x > 10) {
            walker_through = true;
            const auto& state = walker.get<CharacterController3D>()->state;
            check(std::abs(state.position.x - at.x) < 1e-3f && std::abs(state.position.z - at.z) < 1e-3f,
                  "a carried character's state is not where it was carried");
            check(state.velocity.x > 1 && std::abs(state.velocity.z) < 0.5f,
                  "a carried character's velocity is not turned with the portal");
            check(walker.get<CharacterController3D>()->facing.rotate({0, 0, 1}).x > 0.9f,
                  "a carried character's facing is not turned with the portal");
            check(at.x > 20 && at.x < 21 && std::abs(at.z) < 1 && at.y > -0.1f,
                  "a carried character is not just out of the exit, on the floor");
        }
        if (!ball_through && ball.get<Transform3D>()->position.x > 10)
            ball_through = true;
    }
    check(walker_through && ball_through, "physics did not carry the character and the ball through the portal");
    // Out of the exit, they go on the way it faces (+X) and stay this side.
    for (int i = 0; i < 30; ++i) {
        walker.get_mut<CharacterController3D>()->input.forward = {1, 0, 0};
        ok(bool(session.step(1.0f / 60.0f)), "portal travel step failed");
    }
    const Vec3f walked = walker.get<Transform3D>()->position, flew = ball.get<Transform3D>()->position;
    const Vec3f flying = session.physics()->linear_velocity(session.bodies()->body_of(ball.raw()));
    check(walked.x > 21 && std::abs(walked.z) < 1, "the character did not walk on out of the exit");
    check(flew.x > 21 && std::abs(flying.x - 4) < 0.05f && std::abs(flying.z) < 0.05f,
          "the ball did not keep its speed out of the exit, turned");
    std::cout << "portal travel: a character and a ball carried through\n";
}
void gpu_pick(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    write(scratch.path / "pick.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,8]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"box","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"parts.glb"}}},
      {"id":"tagged","components":{"Transform3D":{"position":[-3,-2,0]},"ModelRenderer3D":{"asset":"parts.glb","id":77}}}]})");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    options.view.pick = true;
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* message) {
        if (!result)
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        check(result, message);
    };
    ok(session.load("pick.kinscene"), "pick scene failed");
    const auto unrendered = session.pick({80, 60});
    check(!unrendered && !unrendered.diagnostics.empty(), "renderer pick failure became a successful miss");
    renderer.clear();
    ok(session.render(), "pick render failed");
    const auto box = session.entity("box");
    auto tagged = session.entity("tagged");
    const auto centre = session.pick({80, 60}).value_or({});
    ok(centre && centre->entity.id() == box.id() && centre->id == u32(box.id() & 0xffffffffu),
       "centre pick did not name the box");
    // The pixel's centre is half a pixel (about 0.04 m there) off the view's.
    check(std::abs(centre->position.z - .5f) < .02f && std::abs(centre->position.x) < .1f &&
              std::abs(centre->position.y) < .1f,
          "centre pick point is not the box's front face");
    const auto at = session.scene()->camera.project({-3, -2, .5f}, {0, 0, 160, 120});
    check(bool(at), "tagged box off screen");
    const Vec2i tagged_pixel{int(at->pos.x), int(at->pos.y)};
    const auto custom = session.pick(tagged_pixel).value_or({});
    ok(custom && custom->entity.id() == tagged.id() && custom->id == 77,
       "pick did not find the renderer with an id of its own");
    check(!session.pick({2, 2}).value_or({}) && session.diagnostics().empty(), "background pick named something");
    // The frame keeps its ids; one whose renderer no longer draws names no entity.
    tagged.get_mut<ModelRenderer3D>()->visible = false;
    const auto hidden = session.pick(tagged_pixel).value_or({});
    check(hidden && !hidden->entity && hidden->id == 77, "pick named a hidden renderer");
    renderer.present();

    options.view.pick = false;
    SceneSession3D plain{r3d, assets, options};
    check(plain.load("pick.kinscene"), "plain pick scene failed");
    renderer.clear();
    check(plain.render(), "plain render failed");
    check(!plain.pick({80, 60}).value_or({}) && !plain.diagnostics().empty() &&
              plain.diagnostics()[0].find("view.pick") != std::string::npos,
          "pick without a pick pass did not say why");
    renderer.present();
}
// A terrain authored in a scene (TerrainRenderer3D; Terrains3D through the session): a .kinterrain of a bump on flat
// ground, its entity 100 m along x. Drawn there (a pick at the middle names the entity, at the bump's height); a
// static height field of it in the scene's physics (a ray down meets the bump); sculpting it through the session's
// Terrains3D and asking for its collision again moves both.
void gpu_terrain(Renderer2D& renderer) {
    Scratch scratch;
    Renderer3D r3d{renderer};
    const auto surface = compile_terrain_surface(r3d);
    if (!surface) {
        std::cout << "terrain session checks skipped (no glslc for the terrain surface)\n";
        return;
    }
    std::vector<u16> heights(65 * 65);
    for (int z = 0; z < 65; ++z)
        for (int x = 0; x < 65; ++x) {
            const float d = std::hypot(float(x - 32), float(z - 32));
            heights[size_t(z * 65 + x)] = u16(std::lround(std::max(0.0f, 1.0f - d / 12.0f) * 32767.0f));
        }
    auto made = Terrain3D::create(r3d, *surface, {.samples = {65, 65}, .spacing = 1.0f, .max_height = 10.0f}, heights);
    check(bool(made), "the terrain was not made");
    check(bool(made->save(scratch.path / "land.kinterrain")), "the terrain was not saved");
    write(scratch.path / "terrain.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[132,20,32],"rotation":[-0.7071068,0,0,0.7071068]},
        "SceneCamera3D":{"fov":40}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"land","components":{"Transform3D":{"position":[100,0,0]},
        "TerrainRenderer3D":{"terrain":"land.kinterrain"}}}]})");
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.view.pick = true;
    options.warm_up = false;
    options.terrain_surface = *surface;
    options.physics = World3DConfig{};
    SceneSession3D session{r3d, assets, options};
    if (auto loaded = session.load("terrain.kinscene"); !loaded)
        for (const auto& e : loaded.diagnostics)
            std::cerr << "terrain scene: " << e << '\n';
    check(session.active(), "the terrain scene failed");
    {
        // Exhaust the body pool for the first update, then retry with the
        // same terrain and physics world after freeing the slot.
        World3D limited{World3DConfig{.max_bodies = 1}};
        const auto blocker = limited.create_body({.shape = Shape3D::box({1, 1, 1})});
        check(blocker.valid(), "could not fill the physics world");
        Terrains3D terrains{r3d, scratch.path, *surface};
        Scene3D scene;
        const auto failed = terrains.update(*session.world(), scene, &limited);
        check(!failed && !failed.diagnostics.empty(), "missing terrain collision went unreported");
        check(limited.destroy_body(blocker), "could not free the physics slot");
        scene.clear();
        check(terrains.update(*session.world(), scene, &limited), "terrain collision retry failed");
        check(limited.raycast({132, 30, 32}, {132, -10, 32}), "terrain collision was not retried");
    }
    renderer.clear();
    if (!session.render())
        for (const auto& e : session.diagnostics())
            std::cerr << e << '\n';
    renderer.present();
    check(session.terrains() && session.terrains()->size() == 1, "the terrain was not loaded");
    const auto picked = session.pick({80, 60}).value_or(std::nullopt);
    check(picked && picked->entity && picked->entity.id() == session.entity("land").id(),
          "a pick on the terrain did not name its entity");
    check(std::abs(picked->position.x - 132.0f) < 0.5f && std::abs(picked->position.y - 5.0f) < 0.1f,
          "the terrain is not drawn at its entity's place");
    World3D* physics = session.physics();
    check(physics != nullptr, "the scene has no physics");
    physics->step(1.0f / 60.0f);
    const auto ray = physics->raycast({132, 30, 32}, {132, -10, 32});
    check(ray && std::abs(ray->point.y - 5.0f) < 0.1f, "the terrain's collision is not at its place");
    // Sculpted through the session: the drawn surface and, asked again, the collision follow.
    Terrain3D* land = session.terrains()->terrain(session.entity("land"));
    check(land != nullptr, "no terrain for the entity");
    const auto changed = land->brush(
        {.mode = TerrainBrushMode3D::Raise, .radius = 4.0f, .strength = 2.0f, .falloff = 0.0f}, {132.0f, 32.0f});
    session.terrains()->heights_changed(session.entity("land"), changed); // (in place: World3D::set_heights)
    renderer.clear();
    check(bool(session.render()), "the sculpted terrain did not render");
    renderer.present();
    physics->step(1.0f / 60.0f);
    const auto raised = session.pick({80, 60}).value_or(std::nullopt);
    const auto again = physics->raycast({132, 30, 32}, {132, -10, 32});
    check(raised && std::abs(raised->position.y - 7.0f) < 0.1f && again && std::abs(again->point.y - 7.0f) < 0.1f,
          "sculpting did not move the surface and its collision");
    std::cout << "terrain session: drawn, picked, collided and sculpted at its entity's place\n";
}

// Mirrors and portals authored in a scene (Mirror3D, Portal3D; PlanarViews3D through render()): through the portal
// the view shows what a camera standing where the portals take the eye sees; without the planar surfaces the portal
// is its stand-in colour; portal_step goes through it; a mirror's scene renders.
void gpu_planar(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    // Two portals facing +Z, 20 m apart; the model in front of the exit; the eye 6 m in front of the entry.
    write(scratch.path / "portals.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,6]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"entry","components":{"Transform3D":{},"Portal3D":{"size":[2,2],"exit":"exit","stand_in":[255,0,0,255],
        "resolution":1}}},
      {"id":"exit","components":{"Transform3D":{"position":[20,0,0]},"Portal3D":{"size":[2,2],"exit":"entry",
        "effect":"vortex","effect_strength":0.5}}},
      {"id":"box","components":{"Transform3D":{"position":[20,0,4]},"ModelRenderer3D":{"asset":"parts.glb"}}}]})");
    // What the eye sees through it: from 6 m behind the exit, turned half round (looking +Z), no portals.
    write(scratch.path / "direct.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[20,0,-6],"rotation":[0,1,0,0]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"box","components":{"Transform3D":{"position":[20,0,4]},"ModelRenderer3D":{"asset":"parts.glb"}}}]})");
    write(scratch.path / "mirror.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,2,6],"rotation":[-0.1305,0,0,0.9914]},
        "SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"floor","components":{"Transform3D":{"rotation":[-0.7071068,0,0,0.7071068]},"Mirror3D":{"size":[12,12]}}},
      {"id":"box","components":{"Transform3D":{"position":[0,1,0]},"ModelRenderer3D":{"asset":"parts.glb"}}}]})");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    const auto surfaces = compile_planar_surfaces(r3d);
    if (!surfaces) {
        std::cout << "planar session checks skipped (no glslc for the planar surfaces)\n";
        return;
    }
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    const auto centre = [&](SceneSession3D& session) {
        renderer.clear();
        if (!session.render())
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        renderer.draw_texture(session.view()->texture(), {0, 0, 160, 120});
        std::vector<u8> pixels;
        Vec2i size;
        check(renderer.read_rgba({0, 0, 160, 120}, pixels, size) && size == Vec2i{160, 120}, "planar read failed");
        renderer.present();
        const u8* c = &pixels[(60 * 160 + 80) * 4];
        return std::array<int, 3>{c[0], c[1], c[2]};
    };
    SceneSession3D direct{r3d, assets, options};
    check(direct.load("direct.kinscene"), "direct scene failed");
    const auto expected = centre(direct);
    check(!(expected[0] > 200 && expected[1] < 50), "the direct view is red");
    // Without the planar surfaces: the stand-in.
    SceneSession3D plain{r3d, assets, options};
    check(plain.load("portals.kinscene"), "portal scene failed");
    const auto red = centre(plain);
    check(red[0] > 240 && red[1] < 15 && red[2] < 15, "a portal without its surface is not its stand-in");
    // With them: the box, as the direct view has it.
    options.planar_surfaces = *surfaces;
    SceneSession3D session{r3d, assets, options};
    check(session.load("portals.kinscene"), "portal scene failed");
    const auto seen = centre(session);
    for (int i = 0; i < 3; ++i)
        check(std::abs(seen[size_t(i)] - expected[size_t(i)]) <= 12, "the portal does not show what is beyond it");
    // The exit's effect as authored (not seen from here: the entry shows the picture as ever).
    const auto* exit_portal = session.entity("exit").get<Portal3D>();
    check(exit_portal && exit_portal->effect == Portal3D::Effect::Vortex && exit_portal->effect_strength == 0.5f,
          "a portal's effect did not load");
    // Going through it: in at the entry's front, out of the exit's, the rest of the step after.
    const auto step = portal_step(*session.world(), {0.5f, 0, 1}, {0.5f, 0, -1});
    check(step && step->portal.id() == session.entity("entry").id() && step->exit.id() == session.entity("exit").id(),
          "portal_step missed the portal");
    check(std::abs(step->position.x - 19.5f) < 1e-4f && std::abs(step->position.z - 1) < 1e-4f,
          "portal_step did not come out of the exit's front");
    check(!portal_step(*session.world(), {5, 0, 1}, {5, 0, -1}), "portal_step went through beside the opening");
    // Half-way through: a model straddling the entry is drawn at the exit too (PlanarViews3D's images), so the view
    // through the portal shows it beyond the exit. The model is mostly through the entry (its front face just behind
    // the entry's plane: none of it shows before the portal), right of centre; through the portal, the eye sees its
    // image where it would see the model's far part.
    write(scratch.path / "straddle.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,6]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"entry","components":{"Transform3D":{},"Portal3D":{"size":[4,4],"exit":"exit","stand_in":[255,0,0,255]}}},
      {"id":"exit","components":{"Transform3D":{"position":[20,0,0]},"Portal3D":{"size":[4,4],"exit":"entry"}}},
      {"id":"box","components":{"Transform3D":{"position":[0.8,0,-0.35],"scale":[0.6,0.6,0.6]},
        "ModelRenderer3D":{"asset":"parts.glb"}}}]})");
    SceneSession3D straddle{r3d, assets, options};
    check(straddle.load("straddle.kinscene"), "straddle scene failed");
    renderer.clear();
    check(straddle.render(), "straddle render failed");
    renderer.draw_texture(straddle.view()->texture(), {0, 0, 160, 120});
    std::vector<u8> pixels;
    Vec2i size;
    check(renderer.read_rgba({0, 0, 160, 120}, pixels, size), "straddle read failed");
    renderer.present();
    const auto image_at = straddle.scene()->camera.project({0.8f, 0, -0.35f}, {0, 0, 160, 120});
    check(bool(image_at), "straddle point off screen");
    const u8* image = &pixels[(std::size_t(image_at->pos.y) * 160 + std::size_t(image_at->pos.x)) * 4];
    const u8* empty = &pixels[(60 * 160 + 80) * 4]; // the picture's background beyond the exit, nothing in it
    check(std::abs(int(image[0]) - int(empty[0])) + std::abs(int(image[1]) - int(empty[1])) +
                  std::abs(int(image[2]) - int(empty[2])) >
              30,
          "the part through the portal is not drawn beyond its exit");
    // Neither half is cut by the pictures' clip planes: the image whole, the box again whole in the pictures only.
    std::size_t whole = 0, if_cut = 0;
    for (const Scene3D::Draw& draw : straddle.scene()->draws()) {
        whole += draw.clip == DrawClip3D::whole ? draw.count : 0;
        if_cut += draw.clip == DrawClip3D::whole_if_cut ? draw.count : 0;
    }
    check(whole > 0 && if_cut == whole, "the straddling box's draws are cut by the pictures' clip planes");
    // A floor through the portal's plane is too large to be going through it: no image of it (drawn whole, it would
    // stand in front of every picture).
    write(scratch.path / "straddle_floor.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,6]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"entry","components":{"Transform3D":{},"Portal3D":{"size":[4,4],"exit":"exit","stand_in":[255,0,0,255]}}},
      {"id":"exit","components":{"Transform3D":{"position":[20,0,0]},"Portal3D":{"size":[4,4],"exit":"entry"}}},
      {"id":"box","components":{"Transform3D":{"position":[0.8,0,-0.35],"scale":[0.6,0.6,0.6]},
        "ModelRenderer3D":{"asset":"parts.glb"}}},
      {"id":"floor","components":{"Transform3D":{"position":[0,-1.5,0],"scale":[30,0.1,30]},
        "ModelRenderer3D":{"asset":"parts.glb"}}}]})");
    SceneSession3D floored{r3d, assets, options};
    check(floored.load("straddle_floor.kinscene") && floored.render(), "straddle floor scene failed");
    std::size_t floored_whole = 0;
    for (const Scene3D::Draw& draw : floored.scene()->draws())
        floored_whole += draw.clip == DrawClip3D::whole ? draw.count : 0;
    check(floored_whole == whole, "a floor through a portal's plane is drawn as going through it");
    // Water you see into (Mirror3D::refraction): seen from above, a red box just under the surface shows red, one deep
    // down shows the murk's blue; without refraction neither shows (the water reflects).
    write(scratch.path / "red.kinmaterials",
          R"({"schema":"kin.materials3d/1","material":{"color":[230,20,20,255],"unlit":true}})");
    const auto water_scene = [&](f32 depth, f32 refraction) {
        const std::string name =
            "water_" + std::to_string(int(depth * 10)) + "_" + std::to_string(int(refraction)) + ".kinscene";
        write(scratch.path / name, std::string(R"({"schema":"kin.scene/1","entities":[
          {"id":"camera","components":{"Transform3D":{"position":[0,3,0],"rotation":[-0.7071068,0,0,0.7071068]},
            "SceneCamera3D":{"fov":40}}},
          {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
          {"id":"water","components":{"Transform3D":{"rotation":[-0.7071068,0,0,0.7071068]},
            "Mirror3D":{"size":[20,20],"metallic":0,"roughness":0.05,"color":[255,255,255,255],
              "murk":[0,0,255,255],"murk_depth":1,"refraction":)") +
                                       std::to_string(refraction) + R"(}}},
          {"id":"box","components":{"Transform3D":{"position":[0,)" +
                                       std::to_string(-depth) +
                                       R"(,0],"scale":[1.5,0.1,1.5]},"ModelRenderer3D":{"asset":"parts.glb"},
            "ModelMaterials3D":{"asset":"red.kinmaterials"}}}]})");
        SceneSession3D water{r3d, assets, options};
        check(water.load(name), "water scene failed");
        (void)centre(water);
        return centre(water);
    };
    const auto shallow = water_scene(0.2f, 1), deep = water_scene(4.0f, 1), still = water_scene(0.2f, 0);
    std::cerr << "water: shallow " << shallow[0] << "," << shallow[1] << "," << shallow[2] << " deep " << deep[0] << ","
              << deep[1] << "," << deep[2] << " no refraction " << still[0] << "," << still[1] << "," << still[2]
              << '\n';
    check(shallow[0] > shallow[2] + 40, "a box just under the water does not show through it");
    check(deep[2] > deep[0] + 20, "a box deep under the water does not fade into its murk");
    check(!(still[0] > still[2] + 40), "the water shows what is below it without refraction");
    // A mirror renders, and shows something else than kin's own metal does.
    SceneSession3D mirror{r3d, assets, options};
    check(mirror.load("mirror.kinscene"), "mirror scene failed");
    const auto reflected = centre(mirror);
    options.planar_surfaces = {};
    SceneSession3D metal{r3d, assets, options};
    check(metal.load("mirror.kinscene"), "metal scene failed");
    const auto stock = centre(metal);
    check(std::abs(reflected[0] - stock[0]) + std::abs(reflected[1] - stock[1]) + std::abs(reflected[2] - stock[2]) >
              30,
          "the mirror shows what kin's metal shows");
    // A portal in a mirror shows what is beyond it, as the mirror's camera sees through it (not its stand-in): a floor
    // mirror under a portal whose far side holds a green box; where the mirror shows the portal, green.
    write(scratch.path / "green.kinmaterials",
          R"({"schema":"kin.materials3d/1","material":{"color":[20,230,20,255],"unlit":true}})");
    write(scratch.path / "mirror_portal.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,1.5,6],"rotation":[-0.1602,0,0,0.9871]},
        "SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"floor","components":{"Transform3D":{"rotation":[-0.7071068,0,0,0.7071068]},"Mirror3D":{"size":[30,30]}}},
      {"id":"entry","components":{"Transform3D":{"position":[0,1.5,-3]},"Portal3D":{"size":[2,2],"exit":"exit",
        "stand_in":[255,0,0,255]}}},
      {"id":"exit","components":{"Transform3D":{"position":[20,1.5,0]},"Portal3D":{"size":[2,2],"exit":"entry"}}},
      {"id":"box","components":{"Transform3D":{"position":[20,1.5,4],"scale":[4,4,1]},
        "ModelRenderer3D":{"asset":"parts.glb"},"ModelMaterials3D":{"asset":"green.kinmaterials"}}}]})");
    options.planar_surfaces = *surfaces;
    SceneSession3D mirrored{r3d, assets, options};
    check(mirrored.load("mirror_portal.kinscene"), "mirror portal scene failed");
    (void)centre(mirrored);
    renderer.clear();
    check(mirrored.render(), "mirror portal render failed");
    renderer.draw_texture(mirrored.view()->texture(), {0, 0, 160, 120});
    std::vector<u8> seen_pixels;
    Vec2i seen_size;
    check(renderer.read_rgba({0, 0, 160, 120}, seen_pixels, seen_size), "mirror portal read failed");
    renderer.present();
    const auto in_mirror = mirrored.scene()->camera.project({0, -1.5f, -3}, {0, 0, 160, 120});
    check(bool(in_mirror), "the portal's reflection is off screen");
    const u8* c = &seen_pixels[(std::size_t(in_mirror->pos.y) * 160 + std::size_t(in_mirror->pos.x)) * 4];
    std::cerr << "portal in a mirror: " << int(c[0]) << "," << int(c[1]) << "," << int(c[2]) << '\n';
    check(c[1] > c[0] + 60 && c[1] > c[2] + 60, "a portal in a mirror does not show what is beyond it");
    std::cout << "planar session: portals, portal_step, mirror\n";
}
// Reflection probes as entities (ReflectionProbe3D): placed in the scene's lights each frame, captured when first shown
// (filtered by the render that reads it), not again until it moves or `recapture` changes; a shiny sphere's own probe,
// every frame, leaves the sphere out of its picture (hide_self).
void gpu_probes(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    write(scratch.path / "probes.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,1,6]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"ssr_enabled":true,"ssr_steps":24}}},
      {"id":"box","components":{"Transform3D":{"position":[0,0.5,0]},"ModelRenderer3D":{"asset":"parts.glb"}}},
      {"id":"room","components":{"Transform3D":{"position":[0,1,0]},
        "ReflectionProbe3D":{"extent":[6,3,6],"resolution":32}}},
      {"id":"shiny","components":{"Transform3D":{"position":[2,1,0]},
        "ReflectionProbe3D":{"extent":[1,1,1],"parallax":false,"every_frame":true,"hide_self":true,
          "resolution":16,"priority":1}}}]})");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    SceneSession3D session{r3d, assets, options};
    check(session.load("probes.kinscene"), "probes scene failed");
    const auto frame = [&] {
        renderer.clear();
        if (!session.render())
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        renderer.present();
        return r3d.debug_stats();
    };
    const auto first = frame();
    const auto& placed = session.scene()->lights.reflection_probes;
    check(placed.size() == 2, "the probes were not placed");
    const auto probe = [&](Vec3f at) {
        const auto found = std::find_if(placed.begin(), placed.end(),
                                        [&](const ReflectionProbeSource3D& p) { return p.position == at; });
        check(found != placed.end() && found->capture, "a probe is not where its entity is");
        return *found;
    };
    // Captures so far, each probe's.
    const auto captures = [&](Vec3f at) { return probe(at).capture.backend()->generation(); };
    check(probe({0, 1, 0}).extent == Vec3f{6, 3, 6}, "the room's probe's box is not its entity's");
    check(first.reflection_probes == 2, "the render did not read both probes");
    // The authored screen-space reflections: traced from the second frame (the first keeps a picture to read).
    check(session.scene()->ssr.enabled && session.scene()->ssr.steps == 24, "ssr settings were not applied");
    check(first.ssr_traces == 0, "screen-space reflections traced without a picture to read");
    check(captures({0, 1, 0}) == 1 && captures({2, 1, 0}) == 1, "the probes were not captured once");
    // The room's again only when asked or moved; the shiny one's every frame.
    check(frame().ssr_traces == 1, "screen-space reflections were not traced");
    check(captures({0, 1, 0}) == 1 && captures({2, 1, 0}) == 2, "the probes were captured at the wrong times");
    session.entity("room").get_mut<ReflectionProbe3D>()->recapture = 1;
    frame();
    check(captures({0, 1, 0}) == 2, "recapture did not capture the room's probe again");
    session.entity("room").get_mut<Transform3D>()->position = {0, 1.5f, 0};
    frame();
    check(captures({0, 1.5f, 0}) == 3, "moving the room's probe did not capture it again");
    {
        // A budget: one probe captured an update, the others in the next ones.
        ReflectionProbes3D few{r3d, scratch.path};
        few.max_captures = 1;
        session.entity("shiny").get_mut<ReflectionProbe3D>()->every_frame = false;
        u32 made[3]{};
        for (u32& n : made) {
            renderer.clear();
            check(few.update(*session.world(), *session.scene()), "a budgeted update failed");
            n = few.captures();
            renderer.present();
        }
        check(made[0] == 1 && made[1] == 1 && made[2] == 0, "the capture budget was not kept");
        session.entity("shiny").get_mut<ReflectionProbe3D>()->every_frame = true;
    }
    {
        // A budget with live probes that render some of their faces an update: the faces of a capture the budget
        // leaves for later are not skipped, so each probe renders all six in turn and publishes once a round.
        ReflectionProbes3D few{r3d, scratch.path};
        few.max_captures = 1;
        for (const char* id : {"room", "shiny"}) {
            auto* c = session.entity(id).get_mut<ReflectionProbe3D>();
            c->every_frame = true;
            c->faces_per_frame = 3;
        }
        std::vector<ReflectionProbeSource3D>& placed_now = session.scene()->lights.reflection_probes;
        const auto update = [&] {
            session.scene()->time += 0.1f; // (as a session's steps do: the oldest capture goes first)
            placed_now.clear();
            renderer.clear();
            check(few.update(*session.world(), *session.scene()), "a budgeted update failed");
            renderer.present();
        };
        const auto published = [&](Vec3f at) {
            const auto found = std::find_if(placed_now.begin(), placed_now.end(),
                                            [&](const ReflectionProbeSource3D& p) { return p.position == at; });
            check(found != placed_now.end() && found->capture, "a budgeted probe was not placed");
            return found->capture.backend()->generation();
        };
        update(); // (the first captures, whole: one an update)
        update();
        const Vec3f room = session.entity("room").get<Transform3D>()->position, shiny{2, 1, 0};
        const u64 room_before = published(room), shiny_before = published(shiny);
        for (u32 i = 0; i < 8; ++i) // four renders of three faces each probe: two rounds
            update();
        check(published(room) == room_before + 2 && published(shiny) == shiny_before + 2,
              "a budget skipped live probes' faces");
        session.entity("room").get_mut<ReflectionProbe3D>()->every_frame = false;
        for (const char* id : {"room", "shiny"})
            session.entity(id).get_mut<ReflectionProbe3D>()->faces_per_frame = 6;
    }
    // Baked: every probe captured and written to the content (probes/<authored id>.hdr), its `baked` set; a scene
    // naming that picture loads it instead of capturing it, and moving it does not capture it again.
    ReflectionProbes3D baker{r3d, scratch.path};
    check(baker.bake(*session.world(), *session.scene(), scratch.path), "bake failed");
    check(std::filesystem::exists(scratch.path / "probes" / "room.hdr") &&
              session.entity("room").get<ReflectionProbe3D>()->baked.id == "probes/room.hdr",
          "the room's probe was not baked");
    // A cached failure to replace a capture must not let a later bake write the old one.
    auto& picture = session.entity("room").get_mut<ReflectionProbe3D>()->baked.id;
    picture = "probes/missing.hdr";
    check(!baker.update(*session.world(), *session.scene()), "a missing probe loaded");
    const auto stale = baker.bake(*session.world(), *session.scene(), scratch.path, "retry");
    check(!stale && diagnostics3d_text(stale.diagnostics).find("room") != std::string::npos &&
              picture == "probes/missing.hdr" && !std::filesystem::exists(scratch.path / "retry/room.hdr"),
          "a failed replacement baked the old capture");
    picture = "probes/room.hdr";
    write(scratch.path / "baked.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,1,6]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"box","components":{"Transform3D":{"position":[0,0.5,0]},"ModelRenderer3D":{"asset":"parts.glb"}}},
      {"id":"room","components":{"Transform3D":{"position":[0,1,0]},
        "ReflectionProbe3D":{"extent":[6,3,6],"resolution":32,"baked":"probes/room.hdr"}}}]})");
    SceneSession3D baked{r3d, assets, options};
    check(baked.load("baked.kinscene"), "baked scene failed");
    const auto baked_frame = [&] {
        renderer.clear();
        if (!baked.render())
            for (const auto& e : baked.diagnostics())
                std::cerr << e << '\n';
        renderer.present();
        return r3d.debug_stats();
    };
    check(baked_frame().reflection_probes == 1, "the baked probe was not read");
    const auto& baked_placed = baked.scene()->lights.reflection_probes;
    check(baked_placed.size() == 1 && baked_placed[0].capture.backend()->generation() == 1,
          "the baked probe was captured instead of loaded");
    baked.entity("room").get_mut<Transform3D>()->position = {0, 1.5f, 0};
    baked_frame();
    check(baked.scene()->lights.reflection_probes[0].capture.backend()->generation() == 1,
          "moving a baked probe captured it");
    // With global illumination: the probes are lit by the session's view's GI; one captured before it had settled (its
    // first frame) is captured once more when it has (ReflectionProbes3D::gi_settle updates of light), then not again.
    write(scratch.path / "probes_gi.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,1,6]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"gi_enabled":true,
        "gi_min":[-4,-1,-4],"gi_max":[4,4,4]}}},
      {"id":"box","components":{"Transform3D":{"position":[0,0.5,0]},"ModelRenderer3D":{"asset":"parts.glb"}}},
      {"id":"room","components":{"Transform3D":{"position":[0,1,0]},
        "ReflectionProbe3D":{"extent":[6,3,6],"resolution":16}}}]})");
    if (r3d.capabilities().global_illumination) {
        SceneSession3D lit{r3d, assets, options};
        check(lit.load("probes_gi.kinscene"), "GI probes scene failed");
        std::vector<u64> captured;
        u32 borrowed = 0;
        for (int i = 0; i < 90; ++i) {
            renderer.clear();
            if (!lit.render())
                for (const auto& e : lit.diagnostics())
                    std::cerr << e << '\n';
            renderer.present();
            captured.push_back(lit.scene()->lights.reflection_probes.at(0).capture.backend()->generation());
            borrowed += r3d.debug_stats().gi_resolved ? 1 : 0;
        }
        std::cerr << "GI probe captures: first " << captured.front() << ", last " << captured.back() << '\n';
        check(captured.front() == 1 && captured.back() == 2 && captured[captured.size() - 2] == 2,
              "a probe captured before the GI settled was not captured again, once");
        check(borrowed > 0, "the session's GI did not light its view");
    }
    std::cout << "probe session: placed, captured when needed, baked, lit by the GI\n";
}

// The same over a game-owned world (SceneFrame3D::collect, no session): the authored SceneEnvironment3D sets the
// picture (samples) and the game's `pick` survives it, so a view made from the collected options can be picked.
void gpu_frame_pick(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    write(scratch.path / "pick.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,8]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}},
      {"id":"box","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"parts.glb"}}}]})");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    WorldRenderState3D rendering{world};
    SceneAssetRuntime level;
    check(level.load(scratch.path / "pick.kinscene", scratch.path, world.components()), "frame pick scene failed");
    check(instantiate_scene3d(level, world, assets), "frame pick scene binding failed");
    SceneFrame3D frame{world, rendering};
    Scene3D scene;
    ViewOptions3D options{.samples = 4, .pick = true};
    const auto ok = [&](const auto& result, const char* message) {
        if (!result)
            for (const auto& e : frame.diagnostics())
                std::cerr << e << '\n';
        check(result, message);
    };
    ok(frame.collect(scene, &options), "frame pick collection failed");
    check(options.samples == 1 && options.pick, "the environment did not set the picture or took the game's pick");
    auto view = r3d.create_view({160, 120}, options).value_or({});
    check(bool(view), "frame pick view creation failed");
    renderer.clear();
    check(r3d.render(view, scene), "frame pick render failed");
    const auto box = level.instance().by_authored_id.at("box");
    const auto centre = r3d.pick(view, {80, 60}).value_or({});
    check(centre.hit && centre.id == u32(box.id() & 0xffffffffu), "frame pick did not name the box");
    check(!r3d.pick(view, {2, 2}).value_or({}).hit, "frame background pick named something");
    renderer.present();
}
// The CPU cost of a frame of a session with about 500 entities, printed (no assertion: a machine's speed is not a
// test): 20 groups with 10 children each, 100 static and 200 dynamic bodies (a grid of boxes that falls, lands and
// sleeps), 8 particle emitters, 600 steps and collections after a warm-up. The tail of the run is the steady state of
// most games: little moves.
void gpu_frame_cost(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    std::string json = R"({"entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,12,40]},"SceneCamera3D":{"fov":60}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"ambient":[1,1,1]}}},
      {"id":"ground","components":{"Transform3D":{"position":[0,-0.5,0]},"Collider3D":{"kind":"box","half_extents":[60,0.5,60]}}})";
    const auto vec = [](float x, float y, float z) {
        return "[" + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z) + "]";
    };
    for (int g = 0; g < 20; ++g) {
        json += ",{\"id\":\"group" + std::to_string(g) + "\",\"components\":{\"Transform3D\":{\"position\":" +
                vec(float(g % 5) * 8 - 16, 0, float(g / 5) * 8 - 16) + "}}}";
        for (int c = 0; c < 10; ++c)
            json += ",{\"id\":\"decor" + std::to_string(g * 10 + c) + "\",\"parent\":\"group" + std::to_string(g) +
                    "\",\"components\":{\"Transform3D\":{\"position\":" + vec(float(c) * 0.7f, 0.2f, 0) +
                    "},\"ModelRenderer3D\":{\"asset\":\"parts.glb\"}}}";
    }
    for (int i = 0; i < 100; ++i)
        json += ",{\"id\":\"wall" + std::to_string(i) + "\",\"components\":{\"Transform3D\":{\"position\":" +
                vec(float(i % 20) * 2 - 19, 0.25f, -30 - float(i / 20) * 1.5f) +
                "},\"Collider3D\":{\"kind\":\"box\",\"half_extents\":[0.5,0.25,0.5]},\"ModelRenderer3D\":{\"asset\":"
                "\"parts.glb\"}}}";
    for (int i = 0; i < 200; ++i)
        json += ",{\"id\":\"crate" + std::to_string(i) + "\",\"components\":{\"Transform3D\":{\"position\":" +
                vec(float(i % 20) * 1.5f - 14, 1.0f + float(i / 20) * 0.3f, float(i / 20) * 1.5f) +
                "},\"Collider3D\":{\"kind\":\"box\",\"half_extents\":[0.4,0.4,0.4]},\"RigidBody3D\":{\"motion\":"
                "\"dynamic\"},\"ModelRenderer3D\":{\"asset\":\"parts.glb\"}}}";
    for (int i = 0; i < 8; ++i)
        json += ",{\"id\":\"smoke" + std::to_string(i) +
                "\",\"components\":{\"Transform3D\":{\"position\":" + vec(float(i) * 4 - 14, 1, -8) +
                "},\"ParticleEmitter3D\":{\"rate\":10,\"max_particles\":32}}}";
    json += "]}";
    write(scratch.path / "frame.kinscene", json);
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    options.physics = World3DConfig{.max_bodies = 1024,
                                    .max_body_pairs = 16384,
                                    .max_contact_constraints = 8192,
                                    .temp_memory_bytes = 8 * 1024 * 1024,
                                    .single_threaded = true};
    options.particle_limits = {16, 64, 1024};
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& result, const char* why) {
        if (!result)
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        check(result, why);
    };
    ok(session.load("frame.kinscene"), "frame cost fixture failed");
    const std::size_t entities = session.world()->raw().count<Transform3D>();
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point since) {
        return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
    };
    for (int i = 0; i < 60; ++i) {
        ok(session.step(1.f / 60), "frame cost step failed");
        ok(session.collect(), "frame cost collect failed");
    }
    std::vector<double> steps, collects;
    for (int i = 0; i < 600; ++i) {
        auto t = Clock::now();
        ok(session.step(1.f / 60), "frame cost step failed");
        steps.push_back(ms(t));
        t = Clock::now();
        ok(session.collect(), "frame cost collect failed");
        collects.push_back(ms(t));
    }
    const auto median = [](std::vector<double> v) {
        std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
        return v[v.size() / 2];
    };
    const auto mean = [](const std::vector<double>& v) {
        double s = 0;
        for (double x : v)
            s += x;
        return s / double(v.size());
    };
    const auto tail = [](std::vector<double> v) {
        v.erase(v.begin(), v.begin() + long(v.size() / 2));
        return v;
    };
    std::cerr << "scene session, " << entities << " entities (300 bodies, 8 emitters), 600 frames: step " << mean(steps)
              << " ms mean, " << median(steps) << " ms median, " << median(tail(steps))
              << " ms median over the last 300 (bodies asleep); collect " << mean(collects) << " ms mean, "
              << median(collects) << " ms median, " << median(tail(collects)) << " ms over the last 300\n";
    // What a frame does several times over, alone: a step propagates the transforms three times and checks the particle
    // budgets three times, and a collection once more each.
    auto* rendering = session.rendering();
    auto t = Clock::now();
    for (int i = 0; i < 2000; ++i)
        rendering->propagate_transforms();
    const double propagate_us = ms(t) * 1000 / 2000;
    t = Clock::now();
    std::size_t errors = 0;
    for (int i = 0; i < 2000; ++i)
        errors += validate_particles3d(*session.world(), options.particle_limits).diagnostics.size();
    const double validate_us = ms(t) * 1000 / 2000;
    std::cerr << "  propagate_transforms " << propagate_us << " us a call, validate_particles3d " << validate_us
              << " us a call (" << errors << " errors)\n";
}
} // namespace

// Baked lighting on entities: a model standing still (StaticLighting3D, its lightmap UVs laid out at load) under a
// Baked lamp. bake_scene_lighting writes the bake into the content and sets the entity's lightmap and the
// environment's `baked_lighting`; the session then draws it, so that the lamp (not drawn any more) still lights the box
// from its lightmap, switched off or not. Without the bake, the switched-off lamp lights nothing.
void gpu_baked_lighting(Renderer2D& renderer) {
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    write(scratch.path / "baked_lighting.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,5]},"SceneCamera3D":{"fov":50}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"ambient":[0,0,0],"sun_color":[0,0,0],
        "bake_samples":32,"bake_bounces":1,"bake_probe_samples":64}}},
      {"id":"box","components":{"Transform3D":{"position":[0,0,0]},"ModelRenderer3D":{"asset":"parts.glb"},
        "StaticLighting3D":{}}},
      {"id":"lamp","components":{"Transform3D":{"position":[0,0,2.5]},
        "PointLight3D":{"color":[8,8,8],"radius":10,"bake":"baked"}}}]})");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    options.warm_up = false;
    SceneSession3D session{r3d, assets, options};
    check(session.load("baked_lighting.kinscene"), "baked lighting scene failed");
    const auto lit = [&] {
        renderer.clear();
        if (!session.render())
            for (const auto& e : session.diagnostics())
                std::cerr << e << '\n';
        renderer.draw_texture(session.view()->texture(), {0, 0, 160, 120});
        std::vector<u8> pixels;
        Vec2i size;
        check(renderer.read_rgba({0, 0, 160, 120}, pixels, size), "baked lighting read failed");
        renderer.present();
        const auto at = session.scene()->camera.project({0, 0, 0.5f}, {0, 0, 160, 120});
        check(bool(at), "the box is off screen");
        // (The box is red: the lamp's light on it, red.)
        return int(pixels[(std::size_t(at->pos.y) * 160 + std::size_t(at->pos.x)) * 4]);
    };
    const int drawn = lit();
    check(session.scene()->lights.points.size() == 1 && session.scene()->lights.points[0].bake == LightBake3D::Baked,
          "the lamp's bake mode was not collected");
    auto stats = bake_scene_lighting(*session.world(), r3d, scratch.path, "lighting");
    if (!stats)
        for (const auto& e : stats.diagnostics)
            std::cerr << e << '\n';
    check(stats.ok() && stats->lightmapped > 0, "bake_scene_lighting failed");
    check(std::filesystem::exists(scratch.path / "lighting" / "lighting.json") &&
              std::filesystem::exists(scratch.path / "lighting" / "lightmap_0.hdr"),
          "the bake was not written");
    check(session.entity("box").get<StaticLighting3D>()->lightmap == 1, "the box's lightmap was not set");
    check(session.entity("environment").get<SceneEnvironment3D>()->baked_lighting == "lighting",
          "the environment does not name the bake");
    session.entity("lamp").get_mut<PointLight3D>()->enabled = false;
    const int baked = lit();
    check(bool(session.scene()->baked_lighting), "the session did not draw the bake");
    session.entity("environment").get_mut<SceneEnvironment3D>()->baked_lighting.clear();
    const int dark = lit();
    std::cerr << "baked lighting: lamp drawn " << drawn << ", baked (lamp off) " << baked << ", unbaked (lamp off) "
              << dark << '\n';
    check(drawn > 100 && baked > 100 && dark < 10, "the bake does not light the box as the lamp did");
    // Baked again into the same folder: the running session draws the new bake. What is not baked this time loses the
    // place it had (it would read another copy's).
    const auto bake = [&] {
        const auto made = bake_scene_lighting(*session.world(), r3d, scratch.path, "lighting");
        if (!made)
            for (const auto& e : made.diagnostics)
                std::cerr << e << '\n';
        check(made.ok(), "baking again failed");
    };
    auto lamp = session.entity("lamp");
    const auto lamp_on = [&](bool on) { lamp.get_mut<PointLight3D>()->enabled = on; };
    const auto look = [&](const char* what) {
        lamp_on(false);
        const int at = lit();
        std::cerr << "baked lighting, " << what << ": " << at << '\n';
        return at;
    };
    lamp_on(true);
    lamp.get_mut<PointLight3D>()->color = {0.05f, 0.05f, 0.05f};
    bake();
    check(look("the lamp dimmed, baked again") < baked / 2, "the session kept the bake before");
    lamp_on(true);
    lamp.get_mut<PointLight3D>()->color = {8, 8, 8};
    auto away = session.world()->entity();
    away.set(Transform3D{.position = {50, 0, 0}})
        .set(ModelRenderer3D{.model = session.entity("box").get<ModelRenderer3D>()->model, .visible = false})
        .set(StaticLighting3D{.lightmap = 7});
    bake();
    check(look("bright, baked again") > baked - 6, "the session kept the bake before");
    check(away.get<StaticLighting3D>()->lightmap == 0, "a copy that was not baked kept a place in the bake");
    // Between the lamp and the box: a pane of clear glass and a cut-out with nothing left in it let the light through;
    // the same card solid hides it.
    const auto card_mesh = r3d.create_mesh(meshes::plane({6, 6})).value_or({});
    auto card = session.world()->entity();
    const auto with_card = [&](const Material3D& material, const char* what) {
        card.set(Transform3D{.position = {0, 0, 1.2f}, .rotation = Quatf::axis_angle({1, 0, 0}, 90)})
            .set(MeshRenderer3D{.mesh = card_mesh, .material = material})
            .set(StaticLighting3D{.lightmapped = false});
        lamp_on(true);
        (void)lit();
        bake();
        card.remove<MeshRenderer3D>();
        return look(what);
    };
    const int solid = with_card({.double_sided = true}, "behind a solid card");
    const int glass =
        with_card({.color = Color::rgba(255, 255, 255, 20), .double_sided = true, .blend = Blend3D::Alpha}, "glass");
    const int cut = with_card({.color = Color::rgba(255, 255, 255, 0), .double_sided = true, .blend = Blend3D::Mask},
                              "a cut-out, cut away");
    check(solid < 20 && glass > baked - 30 && cut > baked - 12, "the bake takes glass or a cut-out as solid");
    std::cout << "baked lighting: baked from entities, drawn by the session\n";

    // Another run of the game: the box's lightmap UVs are the bake's, not laid out again. The bake's are turned round
    // here, which laying out would not give.
    const auto shipped = load_lightmap_layouts(scratch.path / "lighting");
    check(shipped && !shipped->empty(), "the bake kept no lightmap layouts");
    const auto ship = [&](const std::function<void(LightmapLayout3D&)>& change) {
        LightmapLayouts3D changed;
        for (const auto& layout : *shipped) {
            auto copy = std::make_shared<LightmapLayout3D>(*layout);
            change(*copy);
            changed.push_back(std::move(copy));
        }
        write(scratch.path / "lighting" / "layouts.bin", write_lightmap_layouts(changed));
    };
    write(scratch.path / "shipped.kinscene", R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,0,5]},"SceneCamera3D":{"fov":50}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"ambient":[0,0,0],"sun_color":[0,0,0],
        "baked_lighting":"lighting"}}},
      {"id":"box","components":{"Transform3D":{"position":[0,0,0]},"ModelRenderer3D":{"asset":"parts.glb"},
        "StaticLighting3D":{"lightmap":1}}}]})");
    // The first lightmap UV of the box's first part, and what the log said of the model.
    const auto loaded = [&]() -> std::pair<Vec2f, int> {
        const LoggerConfig before = logger_config();
        std::vector<LogEvent> events;
        set_logger_config({.sdl_sink = false, .memory_events = &events});
        Assets3D fresh{r3d, scratch.path};
        SceneSession3D run{r3d, fresh, options};
        const bool ok = bool(run.load("shipped.kinscene")) && bool(run.render());
        renderer.present();
        set_logger_config(before);
        check(ok, "the shipped scene failed");
        const auto mesh = r3d.read_mesh(run.entity("box").get<ModelRenderer3D>()->model->parts[0].mesh);
        check(mesh && mesh->lightmapped(), "the shipped box has no lightmap UVs");
        const auto told = std::ranges::count_if(events, [](const LogEvent& event) {
            return event.message.find("is not the one the scene's lighting was baked with") != std::string::npos;
        });
        return {mesh->lightmap_uv[0], static_cast<int>(told)};
    };
    const auto [baked_uv, quiet] = loaded();
    ship([](LightmapLayout3D& layout) {
        for (Vec2f& uv : layout.uv)
            uv = {1.0f - uv.x, 1.0f - uv.y};
    });
    const auto [turned_uv, still_quiet] = loaded();
    check(std::abs(turned_uv.x - (1.0f - baked_uv.x)) < 1e-4f && std::abs(turned_uv.y - (1.0f - baked_uv.y)) < 1e-4f,
          "the box was laid out again and not as the bake has it");
    // A model changed since the bake: laid out as without one, and said once with its name.
    ship([](LightmapLayout3D& layout) { layout.key.shape[6] *= 1.1f; });
    const auto [own_uv, told] = loaded();
    check(std::abs(own_uv.x - baked_uv.x) < 1e-4f && std::abs(own_uv.y - baked_uv.y) < 1e-4f,
          "the box is laid out otherwise");
    check(quiet == 0 && still_quiet == 0 && told == 1, "a model changed since the bake was not told once");
    // A bake from before kin kept them: as it was then, nothing said.
    std::filesystem::remove(scratch.path / "lighting" / "layouts.bin");
    const auto [old_uv, old_told] = loaded();
    check(std::abs(old_uv.x - baked_uv.x) < 1e-4f && old_told == 0, "an older bake no longer loads as it did");
    std::cout << "baked lighting: the bake's lightmap layouts used where the scene is loaded\n";
}

// A scene prepared in the background is the scene prepare makes, picture for picture; the active one goes on meanwhile,
// and a drop, a missing model or a broken one leaves it as it was.
void gpu_begin_prepare(Renderer2D& renderer) {
    Scratch scratch;
    for (const char* name : {"parts.glb", "textured.glb"})
        if (std::filesystem::exists(std::filesystem::path(KIN_TEST_MODELS) / name))
            std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / name, scratch.path / name);
    const auto scene_of = [](std::string_view model, std::string_view more = "") {
        return std::string{R"({"schema":"kin.scene/1","entities":[
      {"id":"camera","components":{"Transform3D":{"position":[0,1,6]},"SceneCamera3D":{"fov":50}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"samples":1,"lod_enabled":true,"lod_levels":3}}},
      {"id":"still","components":{"Transform3D":{"position":[-1.5,0,0]},"ModelRenderer3D":{"asset":")"} +
               std::string{model} + R"("},"StaticLighting3D":{}}},
      {"id":"moving","components":{"Transform3D":{"position":[1.5,0,0]},"ModelRenderer3D":{"asset":")" +
               std::string{model} + R"("}}})" + std::string{more} + "]}";
    };
    write(scratch.path / "a.kinscene", scene_of("parts.glb"));
    write(scratch.path / "missing.kinscene", scene_of("nowhere.glb"));
    write(scratch.path / "broken.glb", "not a model");
    write(scratch.path / "broken.kinscene", scene_of("broken.glb"));
    Renderer3D r3d{renderer};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    const auto picture = [&](SceneSession3D& session) {
        renderer.clear();
        check(session.render(), "the scene did not draw");
        renderer.draw_texture(session.view()->texture(), {0, 0, 160, 120});
        std::vector<u8> pixels;
        Vec2i size;
        check(renderer.read_rgba({0, 0, 160, 120}, pixels, size), "read failed");
        renderer.present();
        return pixels;
    };
    std::vector<u8> at_once;
    {
        Assets3D assets{r3d, scratch.path};
        SceneSession3D session{r3d, assets, options};
        const Status3D loaded = session.load("a.kinscene");
        for (const auto& e : loaded.diagnostics)
            std::cerr << e << '\n';
        check(loaded.ok(), "the scene does not load");
        at_once = picture(session);
    }
    for (const int workers : {0, 3}) {
        JobSystem jobs{{.workers = std::max(workers, 1), .single_threaded = workers == 0}};
        Assets3D assets{r3d, scratch.path};
        SceneSession3D session{r3d, assets, options};
        const auto finish = [&] {
            f32 last = 0.0f;
            for (int frame = 0; frame < 20000; ++frame) {
                const ScenePreparing3D state = session.pump_prepare(0.0f); // a texture or a mesh a frame
                if (state != ScenePreparing3D::Loading)
                    return state;
                check(session.prepare_progress() >= last && session.prepare_progress() <= 1.0f, "progress went back");
                last = session.prepare_progress();
                if (session.scene())
                    (void)picture(session); // the active scene goes on
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            return ScenePreparing3D::Loading;
        };
        check(session.pump_prepare() == ScenePreparing3D::None, "nothing is being prepared");
        check(session.begin_prepare("a.kinscene", jobs), "begin_prepare failed");
        check(!session.activate(), "a scene still loading was activated");
        check(finish() == ScenePreparing3D::Ready && session.prepare_progress() == 1.0f, "it did not get ready");
        check(assets.stats().model_loads == 2, "a model was loaded again"); // (with and without lightmap UVs)
        check(session.activate(), "it does not activate");
        check(picture(session) == at_once, "prepared in the background it looks otherwise");
        // What fails, fails as prepare does, once, and the active scene stays.
        for (const char* bad : {"missing.kinscene", "broken.kinscene"}) {
            check(session.begin_prepare(bad, jobs), "a scene file that reads was refused");
            check(finish() == ScenePreparing3D::Failed && !session.diagnostics().empty(), "a bad model was not told");
            check(session.pump_prepare() == ScenePreparing3D::None, "it failed twice");
        }
        check(!session.begin_prepare("nowhere.kinscene", jobs) && !session.diagnostics().empty(), "no scene file");
        // Dropped half-way.
        check(session.begin_prepare("a.kinscene", jobs), "begin_prepare failed");
        (void)session.pump_prepare(0.0f);
        check(session.cancel() && session.pump_prepare() == ScenePreparing3D::None, "cancel did not drop it");
        check(picture(session) == at_once, "the active scene changed");
        check(session.begin_prepare("a.kinscene", jobs), "begin_prepare failed");
        check(session.load("a.kinscene") && session.pump_prepare() == ScenePreparing3D::None, "a load did not drop it");
        check(session.begin_prepare("a.kinscene", jobs), "begin_prepare failed"); // (and gone with the session)
    }
    std::cout << "Scenes prepared in the background\n";
}

int main(int argc, char** argv) {
    // The CPU and headless checks run everywhere (CI's jobs without a GPU too); only the GPU checks are skipped there.
    try {
        cpu();
        animators();
        headless();
        portal_travel();
        std::cout << "Headless scene session checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    if (argc > 1 && std::string_view(argv[1]) == "cpu")
        return 0;
    bool ready = false;
    try {
        App app{};
        auto& window = app.create_window({.title = "scene-session-tests", .width = 192, .height = 128, .hidden = true});
        auto backend = make_render_backend(window, false, true);
        if (!backend || backend->name() != "SDL_GPU")
            throw std::runtime_error("GPU backend required for lifecycle checks");
        ready = true;
        Renderer2D renderer{std::move(backend)};
        gpu_temporal_view_options(renderer);
        gpu_camera_effect_settings(renderer);
        gpu_cloud_settings(renderer);
        gpu_live_edits(renderer);
        gpu_session(renderer);
        gpu_prepared_requests(renderer);
        gpu_pick(renderer);
        gpu_planar(renderer);
        gpu_terrain(renderer);
        gpu_probes(renderer);
        gpu_baked_lighting(renderer);
        gpu_begin_prepare(renderer);
        gpu_frame_pick(renderer);
        gpu_frame_cost(renderer);
        std::cout << "Transactional scene lifecycle, reload, budgets and ownership checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        const char* required = std::getenv("KIN_REQUIRE_GPU_TESTS");
        if (ready || (required && std::string_view(required) != "0"))
            return 1;
        std::cout << "GPU scene session checks skipped (no GPU)\n";
    }
    return 0;
}
