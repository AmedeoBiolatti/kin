#include "skin_fixtures.hpp"

#include <kin/renderer/backend.hpp>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <kin/anim/events.hpp>
#include <kin/assets/asset_manager.hpp>
#include <kin/assets/content.hpp>
#include <kin/ecs/component_schema.hpp>
#include <kin/ecs/editor.hpp>
#include <kin/ecs/physics3d.hpp>
#include <kin/ecs/scene3d.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/scene/scene_asset_runtime.hpp>
#include <kin/scripting/script_scene.hpp>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace {
using namespace kin;
void check(const auto& value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
}
bool near(Vec3f a, Vec3f b) {
    return length(a - b) < .0001f;
}
struct Scratch {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("kin-scene3d-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() { std::filesystem::create_directories(path); }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

constexpr auto prefab_text = R"json({
  "schema":"kin.prefab/1", "id":"lit-prop", "root":"root", "entities":[
    {"id":"root", "components":{
      "Transform3D":{"position":[1,2,3],"rotation":[0,0,0,1],"scale":[1,1,1]},
      "ModelRenderer3D":{"asset":"parts.glb","id":71},
      "Collider3D":{"kind":"box","half_extents":[0.5,1,0.5]},
      "RigidBody3D":{"motion":"kinematic"}}},
    {"id":"lamp","parent":"root","components":{
      "Transform3D":{"position":{"x":0,"y":2,"z":0}},
      "PointLight3D":{"color":[2,1,0.5],"shadow_enabled":true}}}
  ]})json";
constexpr auto scene_text = R"json({
  "schema":"kin.scene/1", "name":"Authored 3D", "entities":[], "prefabs":[
    {"id":"left","asset":"prop.kinprefab","overrides":{
      "root":{"Transform3D":{"position":[-4,0,0]}}}},
    {"id":"right","asset":"prop.kinprefab","overrides":{
      "root":{"Transform3D":{"position":[3,0,0]},"ModelRenderer3D":{"id":82}}}}
  ]})json";

void codecs_and_shared_tools() {
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    const auto count = world.components().descriptors().size();
    register_builtin_editor_components(world);
    check(world.components().descriptors().size() == count, "registration is not idempotent");
    for (auto name : {"Transform3D", "ModelRenderer3D", "SkinnedMeshRenderer", "Animator3D", "PointLight3D",
                      "SpotLight3D", "Collider3D", "RigidBody3D"})
        check(world.components().find(name) != nullptr, "standard registry missing 3D component");
    // Tools offer models for the renderers' assets, and the camera's projections, as they do for 2D's.
    const auto field = [&](std::string_view component, std::string_view name) -> const ComponentFieldDescriptor& {
        const auto* descriptor = world.components().find(component);
        check(descriptor != nullptr, "3D component not registered");
        for (const auto& f : descriptor->fields)
            if (f.name == name)
                return f;
        check(false, "3D component field not registered");
        return descriptor->fields.front();
    };
    check(field("ModelRenderer3D", "asset").asset_type == "Model", "ModelRenderer3D.asset is not a Model");
    check(field("SkinnedMeshRenderer", "asset").asset_type == "Model", "SkinnedMeshRenderer.asset is not a Model");
    check(field("AnimatorAsset3D", "asset").asset_type == "Animator3D", "AnimatorAsset3D.asset is not an Animator3D");
    check(field("Collider3D", "asset").asset_type == "Collider3D", "Collider3D.asset is not a Collider3D");
    check(field("ModelMaterials3D", "asset").asset_type == "Materials3D", "ModelMaterials3D.asset is not a Materials3D");
    // Their files' types, as tools find them by name.
    check(infer_asset_type("animations/hero.kinanimator") == AssetType::Animator3D &&
              infer_asset_type("colliders/rock.kincollider") == AssetType::Collider3D &&
              infer_asset_type("materials/camp.KINMATERIALS") == AssetType::Materials3D,
          "3D asset files' types are not inferred");
    check(asset_type_name(AssetType::Animator3D) == "Animator3D" && asset_type_name(AssetType::Collider3D) == "Collider3D" &&
              asset_type_name(AssetType::Materials3D) == "Materials3D",
          "3D asset types are not named");
    check(field("ParticleEmitter3D", "texture").asset_type == "Image", "ParticleEmitter3D.texture is not an Image");
    check(field("SceneCamera3D", "projection").choices.size() == 2, "SceneCamera3D.projection has no choices");
    check(field("SceneCamera3D", "fov").units == "degrees", "SceneCamera3D.fov has no units");
    check(!field("Transform3D", "rotation").description.empty(), "Transform3D.rotation has no description");

    const auto decode = [](ComponentFieldKind kind, std::string_view text) {
        auto json = parse_json(text);
        std::string error;
        check(json.ok(), "test JSON invalid");
        return component_field_value_from_json(kind, *json.value, error);
    };
    check(decode(ComponentFieldKind::Vec3f, "[1,2,3]").has_value(), "vec3 array rejected");
    check(decode(ComponentFieldKind::Quatf, R"({"x":0,"y":0,"z":0,"w":1})").has_value(), "quat object rejected");
    check(!decode(ComponentFieldKind::Vec3f, "[1,2]"), "short vector accepted");
    check(!decode(ComponentFieldKind::Vec3f, "[1,2,3,4]"), "long vector accepted");
    check(!decode(ComponentFieldKind::Vec3f, "[1,2,1e100]"), "float overflow accepted");
    check(!decode(ComponentFieldKind::Quatf, "[0,0,0,0]"), "zero quaternion accepted");
    check(!decode(ComponentFieldKind::Quatf, "[0,0,0,2]"), "nonunit quaternion accepted");

    const auto schema = parse_component_schema_asset(R"({"schema":"kin.components/1","components":[
      {"name":"Spawn3D","fields":[{"name":"position","kind":"vec3f","default":[1,2,3]},
        {"name":"rotation","kind":"quatf","default":[0,0,0,1]}]}]})");
    check(schema.ok(), "data schema does not understand 3D fields");
    std::vector<std::string> errors;
    check(apply_component_schema_asset(world.components(), *schema.document, errors),
          "3D data schema registration failed");
    auto data = world.entities().create({.name = "spawn", .authored_id = "spawn"});
    check(world.components().add(data, "Spawn3D"), "3D data component add failed");
    check(world.components().patch_field(data, "Spawn3D", "position", Vec3f{7, 8, 9}), "3D data patch failed");

    const auto loaded = parse_prefab_asset(prefab_text, world.components());
    check(loaded.ok(), "standard prefab parser rejected 3D components");
    auto first = instantiate_prefab(world, *loaded.prefab, {}, world.components());
    auto second = instantiate_prefab(world, *loaded.prefab, {}, world.components());
    check(first.ok() && second.ok(), "standard prefab instantiate failed");
    check(world.components().patch_field(first.root, "Transform3D", "position", Vec3f{8, 0, 0}),
          "native vec3 patch failed");
    check(near(second.root.get<Transform3D>()->position, {1, 2, 3}), "prefab patch mutated another instance");
    check(!world.components().patch_field(first.root, "Transform3D", "rotation", Quatf{0, 0, 0, 0}),
          "patch bypassed quaternion validation");
    check(!world.components().patch_field(first.root, "Transform3D", "position",
                                          Vec3f{0, std::numeric_limits<float>::infinity(), 0}),
          "patch accepted infinite position");
    check(!world.components().patch_field(first.root, "Collider3D", "kind", std::string("convex")),
          "enum adapter accepted unsupported shape");
    check(first.root.get<Collider3D>()->kind == Collider3D::Kind::Box, "failed enum patch mutated collider");
    check(first.by_authored_id.at("lamp").get<PointLight3D>()->shadow_enabled, "nested property not authored");

    const auto document = scene_document_from_prefab_asset(*loaded.prefab);
    auto rebuilt =
        prefab_asset_from_scene_document(document, {.prefab_id = "roundtrip", .root = "root"}, world.components());
    check(rebuilt.ok(), "shared scene-to-prefab utility lost new field kinds");
    std::ostringstream text;
    write_prefab_asset(text, *rebuilt.prefab);
    auto roundtrip = parse_prefab_asset(text.str(), world.components());
    check(roundtrip.ok(), "prefab JSON roundtrip failed");
    auto third = instantiate_prefab(world, *roundtrip.prefab, {}, world.components());
    check(third.ok() && near(third.root.get<Transform3D>()->position, {1, 2, 3}), "prefab roundtrip changed transform");
    check(third.root.get<ModelRenderer3D>()->asset.id == "parts.glb", "prefab asset reference lost");
    PrefabOverrideSet bad;
    bad.entities["root"] = {{"Collider3D", {{"kind", std::string("unsupported")}}}};
    const auto rejected = instantiate_prefab(world, *loaded.prefab, {}, world.components(), bad);
    check(!rejected.ok() && !rejected.root.alive() && !rejected.diagnostics.empty(),
          "invalid adapted property did not roll back prefab");

    kin::EcsWorld edit;
    register_builtin_editor_components(edit);
    edit.entities()
        .create({.name = "actor", .authored_id = "actor"})
        .set(Transform3D{.position = {5, 6, 7}})
        .set(ModelRenderer3D{.asset = {"parts.glb"}});
    PlayWorldSession play;
    check(play.start(edit, {.configure_play_world = register_builtin_editor_components}).ok,
          "editor play clone rejected authored 3D");
    const auto actor = play.play_world()->entities().find_by_authored_id("actor");
    check(actor.get<ModelRenderer3D>()->asset.id == "parts.glb" && !actor.get<ModelRenderer3D>()->model,
          "editor clone serialized runtime handles");
    check(near(actor.get<Transform3D>()->position, {5, 6, 7}), "editor clone lost 3D values");

    Scratch scratch;
    std::ofstream(scratch.path / "scene.lua") << R"lua(
function on_load(scene)
    assert(scene:count("Transform3D")==1)
    assert(scene:count("Transform3D","UnknownComponent")==0)
    local entity=scene:with("Transform3D","ModelRenderer3D")[1]
    local transform=entity:get("Transform3D")
    assert(transform.position.z==7 and transform.rotation.w==1)
    entity:patch("Transform3D", {position={x=9,y=8,z=7},rotation={x=0,y=1,z=0,w=0}})
    entity:patch("ModelRenderer3D", {asset="changed.glb"})
    assert(entity:get("ModelRenderer3D").asset=="changed.glb")
end
)lua";
    ScriptScene script{{.asset_root = scratch.path, .script_path = "scene.lua", .name = "3D Lua", .hot_reload = false},
                       &edit};
    check(script.script_loaded(), "shared Lua get/patch rejected 3D fields");
    const auto changed = edit.entities().find_by_authored_id("actor");
    check(near(changed.get<Transform3D>()->position, {9, 8, 7}) && changed.get<Transform3D>()->rotation.y == 1 &&
              changed.get<ModelRenderer3D>()->asset.id == "changed.glb",
          "Lua patches did not reach native 3D components");
}

void authorable_api_settings() {
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    auto asset = parse_scene_asset(R"({"entities":[
      {"id":"env","components":{"SceneEnvironment3D":{
        "sun_color":[4,2,1],"ground_ambient_enabled":true,"ground_ambient":[0.1,0.2,0.3],
        "sky_ground_color":[0.4,0.3,0.2],"sky_night_color":[0.01,0.02,0.03],"sky_mode":"procedural",
        "sky_sun_size":1.2,"sky_sun_disc":12,"sky_moon":true,"sky_moon_direction":[0,1,0],
        "sky_moon_size":2,"sky_moon_light":0.1,"sky_moon_color":[0.6,0.7,0.8],
        "sky_light_threshold":0.02,"sky_light_interval":3,"fog_color":[2,3,4],
        "lod_enabled":true,"lod_error_pixels":2,"lod_bias":1.5,"lod_max_cluster_triangles":12345,"anisotropy":8,"texture_lod_bias":-0.5,
        "gi_enabled":true,"gi_min":[-8,-1,-8],"gi_max":[8,6,8],"gi_cell":0.2,"gi_levels":2,"gi_side":96,"gi_height":48,"gi_skinned":false,"gi_probe_spacing":3,"gi_probe_rays":96,
        "gi_probes_per_render":512,"gi_hysteresis":0.9,"gi_intensity":1.5,"gi_filter_radius":1.75,"gi_emitters":"probes",
        "gi_area_max_emitters":32,"gi_area_max_triangles":50000,"gi_area_interleave":2}}},
      {"id":"lamp","components":{"Transform3D":{},"PointLight3D":{
        "color":[6,3,1],"shadow_enabled":true,"shadow_resolution":512,"shadow_bias":0.7,
        "shadow_normal_offset":0.8,"shadow_near_plane":0.1,"shadow_distance":4,"shadow_softness":1.2}}},
      {"id":"cone","components":{"Transform3D":{},"SpotLight3D":{
        "shadow_enabled":true,"shadow_resolution":256,"shadow_bias":0.4,"shadow_normal_offset":0.9,
        "shadow_near_plane":0.2,"shadow_distance":5,"shadow_softness":1.3}}}
    ]})",
                                   world.components());
    check(asset.ok(), "extended light/sky settings rejected");
    auto instance = instantiate_scene_asset(world, *asset.scene, {}, world.components());
    check(instance.ok(), "settings did not instantiate");
    WorldRenderState3D state{world};
    state.propagate_transforms();
    Scene3D scene;
    ViewOptions3D view;
    view.pick = true;
    for (int frame = 0; frame < 2; ++frame) {
        scene.clear();
        check(apply_scene3d_settings(world, scene, &view).diagnostics.empty(), "settings failed to apply");
        state.collect(scene);
        check(scene.lights.sun.color.r == 4 && scene.lights.ground_ambient.enabled &&
                  scene.lights.ground_ambient.color.b == .3f,
              "HDR/ground light lost on collect");
        check(scene.sky.moon && scene.sky.moon_color.g == .7f && scene.sky.night_color.b == .03f &&
                  scene.sky.light_interval == 3 && scene.fog.colour.b == 4,
              "typed sky/fog settings lost");
        check(scene.lod.enabled && scene.lod.max_cluster_triangles == 12345 && scene.lod.bias == 1.5f &&
                  scene.anisotropy == 8 && scene.texture_lod_bias == -0.5f && view.pick,
              "authored quality or game-owned picking lost");
        const kin::GlobalIllumination3D& gi = scene.global_illumination;
        check(gi.enabled && gi.area.min.x == -8 && gi.area.max.y == 6 && gi.cell == .2f && gi.levels == 2 &&
                  gi.side == 96 && gi.height == 48 && !gi.skinned && gi.probes.enabled && gi.probes.spacing == 3 &&
                  gi.probes.rays == 96 && gi.probes.per_render == 512 && gi.probes.hysteresis == .9f &&
                  gi.probes.intensity == 1.5f && gi.probes.filter_radius == 1.75f &&
                  gi.emitters == kin::GiEmitters3D::Probes &&
                  gi.area_lights.max_emitters == 32 && gi.area_lights.max_triangles == 50000 &&
                  gi.area_lights.interleave == 2,
              "authored global illumination lost");
        check(scene.lights.points.size() == 1 && scene.lights.points[0].shadow_resolution == 512 &&
                  scene.lights.points[0].shadow_bias == .7f && scene.lights.points[0].shadow_near_plane == .1f,
              "point shadow settings lost");
        check(scene.lights.spots.size() == 1 && scene.lights.spots[0].shadow_resolution == 256 &&
                  scene.lights.spots[0].shadow_softness == 1.3f,
              "spot shadow settings lost");
    }
    const auto legacy = parse_scene_asset(
        R"({"entities":[{"id":"legacy","components":{"PointLight3D":{"shadows":true,"shadow_near":0.1}}}]})",
        world.components());
    check(!legacy.ok(), "removed local-light schema was silently accepted");
    const auto lamp_entity = instance.by_authored_id.at("lamp");
    check(!world.components().patch_field(lamp_entity, "PointLight3D", "shadows", true),
          "removed light field remained writable");
    check(!world.components().patch_field(lamp_entity, "PointLight3D", "shadow_near", f32{.1f}),
          "removed near-plane field remained writable");
    auto saved = build_scene_asset(world);
    check(saved.ok(), "extended settings save failed");
    std::ostringstream text;
    write_scene_asset(text, *saved.scene);
    kin::EcsWorld restored;
    register_builtin_editor_components(restored);
    auto parsed = parse_scene_asset(text.str(), restored.components());
    check(parsed.ok(), "extended settings round trip failed");
    auto loaded = instantiate_scene_asset(restored, *parsed.scene, {}, restored.components());
    check(loaded.ok(), "saved settings did not instantiate");
    const auto* env = loaded.by_authored_id.at("env").get<SceneEnvironment3D>();
    check(env->lights.ground_ambient.enabled && env->lights.ground_ambient.color.b == .3f &&
              env->sky.moon_color.g == .7f && env->anisotropy == 8 && env->texture_lod_bias == -0.5f &&
              env->global_illumination.probes.rays == 96 && env->global_illumination.area.max.z == 8,
          "ground/sky colour, anisotropy or global illumination changed in round trip");
    auto environment = instance.by_authored_id.at("env");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "ground_ambient_enabled", false),
          "ground light disable failed");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "ground_ambient", Vec3f{.4f, .5f, .6f}),
          "disabled ground colour edit failed");
    check(!environment.get<SceneEnvironment3D>()->lights.ground_ambient.enabled,
          "editing an inactive colour enabled the feature");
    auto inactive = build_scene_asset(world);
    check(inactive.ok(), "inactive RGB save failed");
    kin::EcsWorld idle;
    register_builtin_editor_components(idle);
    auto inactive_instance = instantiate_scene_asset(idle, *inactive.scene, {}, idle.components());
    check(inactive_instance.ok(), "inactive RGB reload failed");
    const auto& ground = inactive_instance.by_authored_id.at("env").get<SceneEnvironment3D>()->lights.ground_ambient;
    check(!ground.enabled && ground.color.b == .6f, "inactive RGB value or enable flag changed on reload");

    check(!world.components().patch_field(instance.by_authored_id.at("lamp"), "PointLight3D", "shadow_near_plane", f32{0}),
          "invalid shadow near plane accepted");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "anisotropy", u32{17}),
          "anisotropy edit failed");
    check(!apply_scene3d_settings(world, scene).diagnostics.empty() && scene.anisotropy == 8,
          "anisotropy past 16 applied");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "anisotropy", u32{8}),
          "anisotropy restore failed");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "gi_probe_rays", u32{4}),
          "probe rays edit failed");
    check(!apply_scene3d_settings(world, scene).diagnostics.empty() && scene.global_illumination.probes.rays == 96,
          "too few probe rays applied");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "gi_probe_rays", u32{96}),
          "probe rays restore failed");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "gi_filter_radius", f32{2.1f}),
          "GI filter radius edit failed");
    check(!apply_scene3d_settings(world, scene).diagnostics.empty() &&
              scene.global_illumination.probes.filter_radius == 1.75f,
          "oversized GI filter applied");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "gi_filter_radius", f32{0}),
          "GI filter disable failed");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "gi_height", u32{512}),
          "GI height edit failed");
    check(!apply_scene3d_settings(world, scene).diagnostics.empty() && scene.global_illumination.height == 48,
          "too many GI voxels applied");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "gi_height", u32{48}),
          "GI height restore failed");
    const auto old = scene.sky;
    environment.get_mut<SceneEnvironment3D>()->sky.moon_color.r = std::numeric_limits<f32>::quiet_NaN();
    check(!apply_scene3d_settings(world, scene).diagnostics.empty() && scene.sky.moon_color == old.moon_color,
          "invalid direct RGB edit partially applied");
}

std::vector<u8> image(Renderer2D& renderer, Renderer3D& r3d, View3D& view, Scene3D& scene) {
    renderer.clear();
    check(r3d.render(view, scene), "scene render failed");
    renderer.draw_texture(view.texture(), {0, 0, 160, 120});
    std::vector<u8> rgba;
    Vec2i size;
    check(renderer.read_rgba({0, 0, 160, 120}, rgba, size) && size == Vec2i{160, 120}, "readback failed");
    renderer.present();
    return rgba;
}

void authored_settings_and_animation() {
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    auto parsed = parse_scene_asset(R"({"entities":[
      {"id":"rig","components":{"Transform3D":{"position":[4,0,0],"rotation":[0,0.70710678,0,0.70710678],"scale":[2,2,2]}}},
      {"id":"camera","parent":"rig","components":{"Transform3D":{"position":[0,1,5]},"SceneCamera3D":{"fov":75,"far":0}}},
      {"id":"environment","components":{"SceneEnvironment3D":{"sky_enabled":true,"fog_enabled":true,"fog_density":0.02,"hdr":true,"bloom":0.2},"TimeOfDay3D":{"hours":17}}}
    ]})",
                                    world.components());
    check(parsed.ok(), "camera/environment JSON rejected");
    WorldRenderState3D state{world};
    auto instance = instantiate_scene_asset(world, *parsed.scene, {}, world.components());
    check(instance.ok(), "camera/environment instantiation failed");
    state.propagate_transforms();
    Scene3D scene;
    ViewOptions3D view;
    check(apply_scene3d_settings(world, scene, &view).diagnostics.empty(), "camera/environment application failed");
    check(near(scene.camera.position, {14, 2, 0}) && near(scene.camera.forward(), {-1, 0, 0}) &&
              scene.camera.fov == 75 && std::isinf(scene.camera.z_far),
          "authored parented camera pose/projection lost");
    check(scene.sky.enabled && scene.fog.enabled && scene.fog.density == .02f && view.hdr && view.bloom == .2f,
          "environment/view settings lost");
    check(state.apply_time_of_day(scene), "authored time of day missing");
    auto saved = build_scene_asset(world);
    check(saved.ok(), "camera/environment save failed");
    std::ostringstream text;
    write_scene_asset(text, *saved.scene);
    check(parse_scene_asset(text.str(), world.components()).ok(), "infinite far-plane save is not valid JSON");
    auto camera = instance.by_authored_id.at("camera");
    check(world.components().patch_field(camera, "SceneCamera3D", "far", f32{.01f}), "far edit rejected prematurely");
    const auto previous = scene.camera;
    check(apply_scene3d_settings(world, scene).diagnostics.size() == 1 && near(scene.camera.position, previous.position) &&
              scene.camera.z_far == previous.z_far,
          "invalid projection partially applied");
    auto environment = instance.by_authored_id.at("environment");
    check(world.components().patch_field(environment, "SceneEnvironment3D", "samples", u32{64}), "sample edit failed");
    check(apply_scene3d_settings(world, scene, &view).diagnostics.size() == 2 && view.samples == 4,
          "invalid environment partially applied");
    {
        // What is wrong is said by name, with what it may be; what the renderer takes is taken.
        check(world.components().patch_field(environment, "SceneEnvironment3D", "local_shadow_resolution", u32{8192}) &&
                  world.components().patch_field(environment, "SceneEnvironment3D", "fog_density", f32{-1}),
              "range edits failed");
        const auto said = diagnostics3d_text(apply_scene3d_settings(world, scene, &view, environment).diagnostics);
        check(said.find("samples") != std::string::npos &&
                  said.find("local_shadow_resolution is 8192 (64 to 4096)") != std::string::npos &&
                  said.find("fog_density is -1 (0 or more)") != std::string::npos,
              "an invalid setting is not named");
        check(world.components().patch_field(environment, "SceneEnvironment3D", "samples", u32{4}) &&
                  world.components().patch_field(environment, "SceneEnvironment3D", "local_shadow_resolution", u32{4096}) &&
                  world.components().patch_field(environment, "SceneEnvironment3D", "fog_density", f32{.02f}) &&
                  world.components().patch_field(environment, "SceneEnvironment3D", "max_shadowed_points", u32{8}),
              "range edits failed");
        check(apply_scene3d_settings(world, scene, &view, environment).diagnostics.empty() &&
                  scene.lights.max_shadowed_points == 8,
              "eight shadowed point lights refused");
        check(world.components().patch_field(environment, "SceneEnvironment3D", "samples", u32{64}), "sample edit failed");
    }
    camera.get_mut<SceneCamera3D>()->enabled = false;
    environment.get_mut<SceneEnvironment3D>()->enabled = false;
    check(apply_scene3d_settings(world, scene).diagnostics.empty(), "disabled settings still applied");

    kin::EcsWorld animation;
    register_builtin_editor_components(animation);
    const auto root = std::filesystem::path(KIN_TEST_SUMMIT);
    auto prefab = load_prefab_asset(root / "prefabs/survivor.kinprefab", animation.components());
    check(prefab.ok(), "authored animator prefab rejected");
    auto actor = instantiate_prefab(animation, *prefab.prefab, {}, animation.components());
    check(actor.ok() && resolve_animator3d_assets(animation, root).diagnostics.empty(), "CPU-only animator asset binding failed");
    const auto config = actor.root.get<AnimatorAsset3D>()->configuration;
    auto* animator = actor.root.get_mut<Animator3D>();
    check(config && animator->machine && animator->blend_spaces.at("ground").matches_speed() &&
              animator->layers.empty() && animator->ik_constraints.size() == 3 && animator->lean,
          "advanced animation configuration lost");
    animator->params.set_bool("airborne", true);
    const auto* transition = evaluate(*animator->machine, "ground", animator->params);
    check(transition && transition->to == "air", "shared kinanim machine transition failed");
    animator->state = "air";
    check(resolve_animator3d_assets(animation, root).diagnostics.empty() && actor.root.get<Animator3D>()->state == "air" &&
              actor.root.get<AnimatorAsset3D>()->configuration == config,
          "unchanged explicit resolution reset animation");
    check(animation.components().patch_field(actor.root, "AnimatorAsset3D", "asset",
                                             ComponentAssetRef{"missing.kinanimator"}),
          "animator ref patch failed");
    auto errors = resolve_animator3d_assets(animation, root).diagnostics;
    check(errors.size() == 1 && errors[0].find("missing.kinanimator") != std::string::npos &&
              actor.root.get<AnimatorAsset3D>()->configuration == config,
          "invalid animator replacement discarded last good data");
    Scratch scratch;
    const auto path = scratch.path / "layers.kinanimator";
    std::ofstream(path)
        << R"({"schema":"kin.animator3d/1","layers":[{"clip":"Idle","mask_joint":"spine","weight":0.4,"additive":true}],"fades":[{"seconds":0.3}]})";
    check(animation.components().patch_field(actor.root, "AnimatorAsset3D", "asset", ComponentAssetRef{path.string()}),
          "layer config ref failed");
    check(resolve_animator3d_assets(animation, root).diagnostics.empty(), "layer/fade asset rejected");
    animator = actor.root.get_mut<Animator3D>();
    check(!animator->machine && animator->layers.size() == 1 && animator->layers[0].mask_joint == "spine" &&
              animator->layers[0].additive && animator->fades.size() == 1,
          "layer/fade configuration lost");
    const auto last_good = actor.root.get<AnimatorAsset3D>()->configuration;
    std::ofstream(path) << R"({"schema":"kin.animator3d/1","layers":[{"clip":"Idle","weght":0.4}]})";
    const auto malformed = resolve_animator3d_assets(animation, root).diagnostics;
    check(malformed.size() == 1 && malformed[0].find("weght") != std::string::npos &&
              actor.root.get<AnimatorAsset3D>()->configuration == last_good,
          "malformed config did not preserve last good data or diagnose typo");

    // States that end, a transition that waits for it, and the IK limits: all from files.
    std::ofstream(scratch.path / "jump.kinanim") << "statemachine jumper\n  initial idle\n  state idle Idle\n"
                                                    "  state jump Jump\n  transition idle -> jump when trigger:jump mode replace\n"
                                                    "  transition jump -> idle when finished mode replace blend 0.15\n";
    const auto resolve = [&](const std::string& rest) {
        std::ofstream(path) << R"({"schema":"kin.animator3d/1",)" + rest + "}";
        const auto diagnostics = resolve_animator3d_assets(animation, scratch.path).diagnostics;
        return diagnostics.empty() ? std::string{} : diagnostics[0];
    };
    const std::string machine = R"("machine":{"asset":"jump.kinanim"})";
    const std::string all = resolve(machine + R"(,"once":["jump"],"ik":[
        {"name":"feet","kind":"foot_placer","joints":["pelvis","hip_L","knee_L","ankle_L"],"hinge_axis":[0,0,2],
         "min_bend_degrees":3,"max_bend_degrees":150,"max_twist_degrees":45,"bend_swing_degrees_per_second":720,
         "lock_feet":true,"lock_height":0.03,"lock_release_height":0.08,"lock_release_distance":0.2,"lock_replant_seconds":0.1},
        {"name":"gaze","kind":"look_at","joints":["neck","head"],"aim_axis":[0,1,0],"up_axis":[0,0,1],"eye_offset":[0,0.1,0],
         "look_smooth_seconds":0.1,"look_max_speed_degrees":240,"look_release_degrees":20,
         "look_links":[{"weight":0.3,"max_yaw_degrees":30},{"weight":0.7,"max_yaw_degrees":50,"max_pitch_up_degrees":25,"max_pitch_down_degrees":35}]}])");
    check(all.empty(), all.c_str());
    animator = actor.root.get_mut<Animator3D>();
    check(animator->once == std::vector<std::string>{"jump"} && animator->machine->transitions[1].blend == .15f &&
              animator->ik_constraints.size() == 2,
          "states played once or their transitions lost");
    const auto& feet = animator->ik("feet");
    check(feet.foot.lock_feet && feet.foot.lock_height == .03f && feet.foot.lock_release_height == .08f &&
              feet.foot.lock_release_distance == .2f && feet.foot.lock_replant_seconds == .1f && feet.two_bone.hinge &&
              feet.two_bone.hinge_axis == Vec3f(0, 0, 2) && feet.two_bone.min_bend_degrees == 3 &&
              feet.two_bone.max_bend_degrees == 150 && feet.two_bone.max_twist_degrees == 45 &&
              feet.two_bone.bend_swing_degrees_per_second == 720,
          "foot lock or knee limits lost");
    const auto& gaze = animator->ik("gaze");
    check(gaze.look_at.aim_axis == Vec3f(0, 1, 0) && gaze.look_at.up_axis == Vec3f(0, 0, 1) &&
              gaze.look_at.eye_offset == Vec3f(0, .1f, 0) && gaze.look_at.smooth_seconds == .1f &&
              gaze.look_at.max_speed_degrees == 240 && gaze.look_at.release_degrees == 20 && gaze.look_links.size() == 2 &&
              gaze.look_links[0].max_yaw_degrees == 30 && gaze.look_links[0].max_pitch_up_degrees == 180 &&
              gaze.look_links[1].weight == .7f && gaze.look_links[1].max_pitch_down_degrees == 35,
          "look-at limits lost");
    const auto refused = [&](const std::string& rest, const char* why) {
        const auto error = resolve(rest);
        check(error.find(why) != std::string::npos, ("accepted, or not explained: " + rest + ": " + error).c_str());
    };
    refused(machine, "list it in 'once'"); // it waits for a state that repeats
    refused(machine + R"(,"once":["jump","hop"])", "undefined state 'hop'");
    refused(R"("once":["jump"])", "there is none");
    const auto limb = [](const std::string& kind, const std::string& joints, const std::string& option) {
        return R"("ik":[{"name":"x","kind":")" + kind + R"(","joints":)" + joints + "," + option + "}]";
    };
    refused(limb("look_at", R"(["head"])", R"("lock_feet":true)"), "does nothing for IK kind 'look_at'");
    refused(limb("two_bone", R"(["a","b","c"])", R"("look_release_degrees":5)"), "does nothing for IK kind 'two_bone'");
    refused(limb("two_bone", R"(["a","b","c"])", R"("hinge_axis":[0,0,0])"), "no direction");
    refused(limb("two_bone", R"(["a","b","c"])", R"("min_bend_degrees":90,"max_bend_degrees":20)"), "exceeds");
    refused(limb("look_at", R"(["neck","head"])", R"("look_links":[{"weight":1}])"), "one entry for each");

    // Clips of other files, by path alone or with names of their own here, for a character with a skeleton of its own;
    // joints by the part of the body, which the feet need not even name.
    namespace biped = skin_fixtures::biped;
    const auto person = skin_fixtures::make_biped();
    AnimClip3D nod;
    nod.name = "mixamo.com";
    nod.duration = 1;
    nod.channels.resize(biped::count);
    nod.channels[biped::head].rotation.times = {0, 1};
    nod.channels[biped::head].rotation.values = {Quatf{}, Quatf::axis_angle({1, 0, 0}, 40)};
    std::ofstream(scratch.path / "Nod.gltf") << skin_fixtures::make_animation_gltf(person, {nod});
    auto model = std::make_shared<Model3D>();
    model->skeletons.push_back(person);
    model->skeletons[0].names[biped::shoulder_l] = "LeftArm";
    model->skeletons[0].names[biped::elbow_l] = "LeftForeArm";
    actor.root.get_mut<SkinnedMeshRenderer3D>()->model = model;
    const std::string lent = resolve(R"("clips":["Nod.gltf",
        {"asset":"Nod.gltf","names":{"bow":"mixamo.com"},"joints":{"chest":"head"}}],
        "layers":[{"clip":"Nod","mask_joint":"left_upper_arm"},{"clip":"bow"}],
        "actions":[{"name":"yes","clip":"Nod","mask_joint":"chest"}],
        "ik":[{"name":"feet","kind":"foot_placer"},
              {"name":"hand","kind":"two_bone","joints":["left_upper_arm","left_lower_arm","left_hand"]}])");
    check(lent.empty(), lent.c_str());
    animator = actor.root.get_mut<Animator3D>();
    const auto* yes = find_clip3d(actor.root, "Nod");
    const auto* bow = find_clip3d(actor.root, "bow");
    check(yes && bow && yes->name == "Nod" && !yes->channels[biped::head].rotation.empty() &&
              !bow->channels[biped::chest].rotation.empty() && !find_clip3d(actor.root, "shrug"),
          "clips of another file lost or not fitted");
    check(animator->ik("feet").joints.size() == 7 && animator->ik("feet").joints[3] == "left_foot" &&
              play_action3d(actor.root, "yes"),
          "the feet's own joints, or an action of another file's clip, lost");
    const auto lent_config = actor.root.get<AnimatorAsset3D>()->configuration;
    check(resolve_animator3d_assets(animation, scratch.path).diagnostics.empty() &&
              actor.root.get<AnimatorAsset3D>()->configuration == lent_config,
          "files read again as they were reset the animation");
    refused(R"("clips":["Shrug.gltf"])", "Shrug.gltf");
    refused(R"("clips":[{"asset":"Nod.gltf","name":"nod"}])", "unknown field 'name'");
    refused(R"("clips":[{"asset":"Nod.gltf","names":{"shrug":"Shrug"}}])", "it has mixamo.com");
    refused(R"("clips":["Nod.gltf"],"layers":[{"clip":"Nodd"}])", "missing model clip 'Nodd'; there are Nod, mixamo.com");
    refused(R"("clips":[{"asset":"Nod.gltf","joints":{"head":"tail"}}],"layers":[{"clip":"Nod"}])", "no joint 'tail'");
    refused(R"("layers":[{"clip":"","mask_joint":"left_paw"}])", "layer requires a clip");
    refused(R"("clips":["Nod.gltf"],"layers":[{"clip":"Nod","mask_joint":"left_paw"}])", "missing model joint 'left_paw'");
    refused(limb("foot_placer", "[]", R"("weight":1)"), "invalid IK chain size");

    // Walks at the speed of their own steps, which are heard as the feet come down.
    const auto toes = skin_fixtures::make_biped_toes();
    auto stand = nod;
    stand.name = "Stand";
    std::ofstream(scratch.path / "Moves.gltf") << skin_fixtures::make_animation_gltf(
        toes, {stand, skin_fixtures::make_walk(toes, "Walk"),
               skin_fixtures::make_walk(toes, "Run", {.speed = 4, .duration = .6f, .down = .3f})});
    std::ofstream(scratch.path / "move.kinanim") << "statemachine mover\n  initial ground\n  state ground Stand\n";
    const auto ground = [](const std::string& entries, const std::string& rest) {
        return R"("clips":["Moves.gltf"],"machine":{"asset":"move.kinanim"},"blend_spaces":{"ground":{"parameter":"speed",)" +
               entries + "}}" + rest;
    };
    const std::string steps = R"(,"footsteps":{"channel":"game","name":"step"})";
    const std::string measured = resolve(ground(R"("entries":[{"clip":"Run"},{"clip":"Stand"},{"clip":"Walk"}])", steps));
    check(measured.empty(), measured.c_str());
    animator = actor.root.get_mut<Animator3D>();
    const auto& space = animator->blend_spaces.at("ground");
    check(space.matches_speed() && space.entries.size() == 3, "entries without positions lost, or not matched");
    for (const auto& entry : space.entries) {
        const f32 at = blend_point3d(space, entry, find_clip3d(actor.root, entry.clip)).position;
        check(!entry.position && std::abs(at - (entry.clip == "Run" ? 4 : entry.clip == "Walk" ? 1.2f : 0)) < .15f,
              "a clip is not at the speed of its steps");
    }
    animator->params.set_float("speed", 1.2f);
    WorldRenderState3D walking{animation};
    std::string heard;
    AnimationEventDispatch dispatch;
    dispatch.on("game", [&](kin::EcsEntity, const AnimationEvent& event) { heard += event.name + " " + event.value + ","; });
    for (int i = 0; i < 120; ++i) {
        walking.animate(.01f);
        (void)dispatch_animation_events3d(animation, dispatch);
    }
    check(heard.find("step right,step left") != std::string::npos || heard.find("step left,step right") != std::string::npos,
          ("footsteps lost: " + heard).c_str());
    const std::string placed = R"("entries":[{"clip":"Stand","position":0},{"clip":"Walk","position":2}])";
    check(resolve(ground(placed, "")).empty() &&
              !actor.root.get<Animator3D>()->blend_spaces.at("ground").matches_speed() &&
              resolve(ground(R"("match_speed":true,)" + placed, "")).empty() &&
              actor.root.get<Animator3D>()->blend_spaces.at("ground").matches_speed(),
          "positions given, or the speed matched with them, lost");
    refused(ground(R"("entries":[{"clip":"Stand"},{"clip":"Walk","position":0}])", ""), "are both at 0");
    refused(ground(R"("entries":[{"clip":"Stand"}])", steps), "finds no steps");
    refused(ground(placed, R"(,"footsteps":{"name":"step"})"), "require a channel");

    // Two parameters, layers that show by one, actions beside each other, a lean, and joints that swing.
    const auto sideways = skin_fixtures::make_walk(toes, "Side", {.way = {-1, 0, 0}});
    std::ofstream(scratch.path / "Side.gltf") << skin_fixtures::make_animation_gltf(toes, {sideways});
    const std::string more = resolve(R"("clips":["Moves.gltf","Side.gltf"],"machine":{"asset":"move.kinanim"},
        "blend_spaces":{"ground":{"parameter":"forward","across":"sideways",
            "entries":[{"clip":"Stand"},{"clip":"Walk"},{"clip":"Side"},{"clip":"Run","position":5,"across":-1}]}},
        "layers":[{"clip":"Stand","parameter":"aiming","fade_seconds":0.5},{"clip":"Stand"}],
        "actions":[{"name":"reload","clip":"Stand","slot":2},{"name":"flinch","clip":"Stand"}],
        "lean":{"amount":1,"seconds":0.1},
        "springs":[{"joints":["head"],"frequency":3,"damping":0.5,"colliders":[{"joint":"left_hand","to":"chest",
            "offset":[0,0.1,0],"radius":0.2}]},{"joints":["left_hand","right_hand"],"gravity":0}])");
    check(more.empty(), more.c_str());
    animator = actor.root.get_mut<Animator3D>();
    const auto& ways = animator->blend_spaces.at("ground");
    check(ways.across == "sideways" && ways.entries.size() == 4 && !ways.matches_speed(), "a second parameter lost");
    for (const auto& entry : ways.entries) {
        const auto at = blend_point3d(ways, entry, find_clip3d(actor.root, entry.clip));
        const Vec2f is = entry.clip == "Run"    ? Vec2f{5, -1}
                         : entry.clip == "Walk" ? Vec2f{1.2f, 0}
                         : entry.clip == "Side" ? Vec2f{0, 1.2f}
                                                : Vec2f{};
        check(std::abs(at.position - is.x) < .1f && std::abs(at.across - is.y) < .1f, "a clip is not the way it goes");
    }
    check(animator->layers[0].parameter == "aiming" && animator->layers[0].fade_seconds == .5f &&
              animator->layers[1].parameter.empty() && (*animator->actions)[0].playback.slot == 2,
          "a layer's parameter or an action's slot lost");
    check(animator->lean && animator->lean->amount == 1 && animator->lean->seconds == .1f && animator->springs.size() == 2 &&
              animator->springs[0].frequency == 3 && animator->springs[0].colliders.at(0).offset.y == .1f &&
              animator->springs[1].joints.size() == 2 && animator->springs[1].gravity == 0,
          "a lean or springs lost");
    check(play_action3d(actor.root, "reload") && play_action3d(actor.root, "flinch") && !play_action3d(actor.root, "flinch"),
          "actions in two slots do not play together");
    check(resolve(R"("clips":["Moves.gltf"])").empty() && !actor.root.get<Animator3D>()->lean &&
              actor.root.get<Animator3D>()->springs.empty(),
          "a lean or springs outlived their file");
    refused(ground(R"("entries":[{"clip":"Stand","across":1}])", ""), "no such parameter");
    refused(ground(R"("across":"sideways","entries":[{"clip":"Stand"},{"clip":"Walk","position":0}])", ""),
            "are both at 0.000000, 0.000000");
    refused(ground(R"("across":"s","entries":[{"clip":"Stand","across":1},{"clip":"Walk","across":1}])", ""), "duplicate");
    refused(R"("actions":[{"name":"x","clip":"Stand","slot":4}])", "invalid number 'slot'");
    refused(R"("actions":[{"name":"x","clip":"Stand","slot":0.5}])", "whole number");
    refused(R"("springs":[{"frequency":2}])", "need the joints");
    refused(R"("springs":[{"joints":["left_paw"]}])", "missing model joint 'left_paw'");
    refused(R"("springs":[{"joints":["head"],"colliders":[{"joint":"left_paw"}]}])", "missing model joint 'left_paw'");
    refused(R"("springs":[{"joints":["head"],"damping":2}])", "invalid number 'damping'");
    refused(R"("lean":{"amount":-1})", "invalid number 'amount'");
}

void gpu_scene(Renderer2D& renderer) {
    Scratch scratch;
    std::ofstream(scratch.path / "prop.kinprefab") << prefab_text;
    std::ofstream(scratch.path / "test.kinscene") << scene_text;
    std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb", scratch.path / "parts.glb");
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    SceneAssetRuntime runtime;
    check(runtime.load(scratch.path / "test.kinscene", scratch.path, world.components()),
          "existing runtime load failed");
    check(runtime.instantiate(world), "existing runtime instantiate failed");
    auto left = runtime.instance().prefab_instances.at("left").root;
    auto right = runtime.instance().prefab_instances.at("right").root;
    check(!left.get<ModelRenderer3D>()->model, "instantiation did hidden GPU loading");
    check(resolve_render3d_assets(world, assets).diagnostics.empty(), "3D asset binding failed");
    auto model = left.get<ModelRenderer3D>()->model;
    check(model && model == right.get<ModelRenderer3D>()->model, "prefab instances did not share Assets3D models");
    check(assets.stats().model_loads == 1, "prefab prototypes loaded or duplicate models uploaded");
    const auto base = world.raw().prefab().set(ModelRenderer3D{.asset = {"parts.glb"}});
    auto inherited_a = kin::EcsEntity{world.raw().entity().is_a(base)};
    auto inherited_b = kin::EcsEntity{world.raw().entity().is_a(base)};
    check(resolve_render3d_assets(world, assets).diagnostics.empty(), "inherited renderer binding failed");
    check(inherited_a.raw().owns<ModelRenderer3D>() && inherited_b.raw().owns<ModelRenderer3D>() &&
              !base.get<ModelRenderer3D>()->model,
          "binding mutated shared prefab base");
    inherited_a.destroy();
    inherited_b.destroy();
    base.destruct();

    WorldRenderState3D state{world};
    state.propagate_transforms();
    const auto lamp = runtime.instance().prefab_instances.at("left").by_authored_id.at("lamp");
    check(near(lamp.get<WorldTransform3D>()->position(), {-4, 2, 0}), "prefab hierarchy transform wrong");
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 2, 12}, {0, 1, 0}, 60);
    (void)scene.draw(*model, Mat4f::translation({-4, 0, 0}), colors::white, 71);
    (void)scene.draw(*model, Mat4f::translation({3, 0, 0}), colors::white, 82);
    auto view = r3d.create_view({160, 120}, {.samples = 1}).value_or({});
    const auto reference = image(renderer, r3d, view, scene);
    scene.clear();
    state.collect(scene);
    check(scene.lights.points.size() == 2, "authored lights not collected");
    scene.lights.points.clear(); // Same lighting as the direct-model reference.
    const auto authored = image(renderer, r3d, view, scene);
    check(reference.size() == authored.size(), "scene readback sizes differ");
    int colored = 0;
    for (size_t i = 0; i < reference.size(); ++i) {
        check(std::abs(int(reference[i]) - int(authored[i])) <= 1, "authored static model changed pixels");
        if (i % 4 != 3 && reference[i] > 10)
            ++colored;
    }
    check(colored > 1000 && r3d.stats().instances == 6, "blank/incomplete authored model parity");

    auto saved = scene_asset_from_world(world);
    std::ostringstream text;
    write_scene_asset(text, saved);
    auto parsed = parse_scene_asset(text.str(), world.components());
    check(parsed.ok() && parsed.scene->entities.empty() && parsed.scene->prefabs.size() == 2,
          "scene save lost prefab links");
    kin::EcsWorld copy;
    register_builtin_editor_components(copy);
    auto copied = instantiate_scene_asset(copy, *parsed.scene, scratch.path, copy.components());
    check(copied.ok(), "saved 3D scene did not instantiate");
    const auto copy_left = copied.by_authored_id.at("left");
    check(!copy_left.get<ModelRenderer3D>()->model && near(copy_left.get<Transform3D>()->position, {-4, 0, 0}),
          "save serialized GPU handles or lost overrides");

    World3D physics;
    WorldPhysicsState3D bodies{world, physics};
    bodies.sync_bodies();
    check(bool(bodies.body_of(left.raw())) && bool(bodies.body_of(right.raw())),
          "authored primitive physics bodies absent");
    check(world.components().patch_field(left, "ModelRenderer3D", "asset", ComponentAssetRef{"late.glb"}),
          "asset ref edit failed");
    const auto errors = resolve_render3d_assets(world, assets).diagnostics;
    check(errors.size() == 1 && errors[0].find("late.glb") != std::string::npos &&
              errors[0].find("ModelRenderer3D") != std::string::npos,
          "asset failure diagnostic lacks context");
    check(left.get<ModelRenderer3D>()->model == model && right.get<ModelRenderer3D>()->asset.id == "parts.glb",
          "failed replacement destroyed previous model or sibling");
    std::filesystem::copy_file(scratch.path / "parts.glb", scratch.path / "late.glb");
    check(resolve_render3d_assets(world, assets).diagnostics.empty() && left.get<ModelRenderer3D>()->model != model,
          "explicit failed-asset retry did not work");

    std::weak_ptr<const Model3D> weak = model;
    std::weak_ptr<IMeshBackend3D> mesh_weak = model->parts[0].mesh.backend();
    model.reset();
    scene.clear();
    runtime.clear(world);
    state.collect(scene);
    assets.trim();
    check(weak.expired() && mesh_weak.expired() && assets.stats().model_entries == 0,
          "scene unloading/prototypes/buckets pinned GPU assets");

    const auto packed = write_content_pack(scratch.path, scratch.path / "scene.kinpak");
    check(packed.ok, "scene content pack write failed");
    auto pack = ContentPack::open(scratch.path / "scene.kinpak");
    check(bool(pack), "scene pack open failed");
    const auto mount = scratch.path / "virtual";
    mount_content_pack(mount, pack);
    kin::EcsWorld packed_world;
    register_builtin_editor_components(packed_world);
    auto loaded = load_scene_asset(mount / "test.kinscene", packed_world.components());
    check(loaded.ok(), "packed scene load failed");
    auto packed_instance = instantiate_scene_asset(packed_world, *loaded.scene, mount, packed_world.components());
    Assets3D packed_assets{r3d, mount};
    check(packed_instance.ok() && resolve_render3d_assets(packed_world, packed_assets).diagnostics.empty(),
          "packed prefab/model dependencies failed");
    unmount_content_pack(mount);

    if (r3d.capabilities().skinning) {
        kin::EcsWorld skin_world;
        register_builtin_editor_components(skin_world);
        Assets3D skin_assets{r3d, KIN_TEST_SUMMIT};
        const auto skin_prefab = load_prefab_asset(
            std::filesystem::path(KIN_TEST_SUMMIT) / "prefabs/survivor.kinprefab", skin_world.components());
        check(skin_prefab.ok(), "Summit survivor prefab invalid");
        auto survivor = instantiate_prefab(skin_world, *skin_prefab.prefab, {}, skin_world.components());
        const auto binding_errors = resolve_render3d_assets(skin_world, skin_assets).diagnostics;
        for (const auto& error : binding_errors)
            std::cerr << error << '\n';
        check(survivor.ok() && binding_errors.empty(), "authored skinned binding failed");
        WorldRenderState3D skin_state{skin_world};
        skin_state.animate(.1f);
        auto* animator = survivor.root.get_mut<Animator3D>();
        const auto old = survivor.root.get<SkinnedMeshRenderer3D>()->model;
        check(animator->bound == old.get(), "authored animator did not bind");
        const auto good_config = survivor.root.get<AnimatorAsset3D>()->configuration;
        const auto invalid_path = scratch.path / "bad-clip.kinanimator";
        std::ofstream(invalid_path) << R"({"schema":"kin.animator3d/1","layers":[{"clip":"AbsentClip"}]})";
        check(skin_world.components().patch_field(survivor.root, "AnimatorAsset3D", "asset",
                                                  ComponentAssetRef{invalid_path.string()}),
              "bad clip ref edit failed");
        const auto invalid_clip = resolve_render3d_assets(skin_world, skin_assets).diagnostics;
        check(invalid_clip.size() == 1 && invalid_clip[0].find("AbsentClip") != std::string::npos &&
                  survivor.root.get<AnimatorAsset3D>()->configuration == good_config,
              "bad clip accepted or discarded last good config");
        check(skin_world.components().patch_field(survivor.root, "AnimatorAsset3D", "asset",
                                                  ComponentAssetRef{"animations/survivor.kinanimator"}),
              "restore animator ref failed");
        check(resolve_render3d_assets(skin_world, skin_assets).diagnostics.empty(), "restore animator binding failed");
        skin_assets.clear();
        check(resolve_render3d_assets(skin_world, skin_assets).diagnostics.empty(), "skinned explicit refresh failed");
        check(!animator->bound && animator->clip == "Idle", "skinned refresh failed to reset runtime or erased config");
        skin_state.animate(.1f);
        check(animator->bound != old.get(), "skinned animator kept stale model pointers");
        auto inherited_base = skin_world.raw()
                                  .prefab()
                                  .set(SkinnedMeshRenderer3D{.asset = {"kenney-character/survivor.glb"}})
                                  .set(Animator3D{.clip = "Idle"});
        auto inherited = kin::EcsEntity{skin_world.raw().entity().is_a(inherited_base)};
        check(resolve_render3d_assets(skin_world, skin_assets).diagnostics.empty() &&
                  inherited.get<SkinnedMeshRenderer3D>()->model && inherited.raw().owns<Animator3D>() &&
                  !inherited_base.get<SkinnedMeshRenderer3D>()->model,
              "skinned binding failed inherited copy-on-write");
        skin_world.entity("bad-static").set(ModelRenderer3D{.asset = {"kenney-character/survivor.glb"}});
        skin_world.entity("bad-skin")
            .set(SkinnedMeshRenderer3D{.asset = {(std::filesystem::path(KIN_TEST_MODELS) / "parts.glb").string()}});
        const auto incompatible = resolve_render3d_assets(skin_world, skin_assets).diagnostics;
        check(incompatible.size() == 2 && incompatible[0].find("requires") != std::string::npos &&
                  incompatible[1].find("requires") != std::string::npos,
              "incompatible static/skinned asset was accepted");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        codecs_and_shared_tools();
        authored_settings_and_animation();
        authorable_api_settings();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    if (argc > 1 && std::string_view(argv[1]) == "cpu")
        return 0;
    bool ready = false;
    try {
        App app{};
        auto& window = app.create_window({.title = "scene3d-asset-tests", .width = 160, .height = 120, .hidden = true});
        auto backend = make_render_backend(window, false, true);
        if (!backend || backend->name() != "SDL_GPU")
            throw std::runtime_error("GPU backend required for scene asset checks");
        ready = true;
        Renderer2D renderer{std::move(backend)};
        gpu_scene(renderer);
        std::cout << "Unified 3D scenes, prefabs, assets and ownership checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        const char* required = std::getenv("KIN_REQUIRE_GPU_TESTS");
        return ready || (required && std::string_view(required) != "0") ? 1 : 77;
    }
}
