#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <kin/assets/content.hpp>
#include <kin/ecs/scene3d.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/material_graph3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/renderer/shader_compiler.hpp>
#include <kin/scene/scene_session3d.hpp>
#include <stdexcept>

namespace {
using namespace kin;
// An environment variable set, or removed (null), on POSIX and Windows.
void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : ""); // an empty value removes it
#else
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

void check(const auto& value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
}
struct Scratch {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("kin-materials-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() { std::filesystem::create_directories(path); }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};
void write(const std::filesystem::path& path, std::string_view text) {
    std::ofstream(path, std::ios::binary) << text;
    static int revision = 0;
    std::filesystem::last_write_time(path,
                                     std::filesystem::file_time_type::clock::now() + std::chrono::seconds(++revision));
}
std::string read(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}
constexpr auto materials = R"({"schema":"kin.materials3d/1","material":{
  "color":[255,0,0,255],"unlit":true,"texture":null,"normal":null,"metallic_roughness":null,"occlusion":null,
  "roughness":0.75},"variants":{
  "green":{"material":{"color":[0,255,0,255],"metallic":0.6}},
  "ghost":{"material":{"color":[0,120,255,128],"blend":"alpha","casts_shadow":false}},
  "mask":{"material":{"blend":"mask","alpha_cutoff":0.4}},
  "glow":{"material":{"emissive":2,"blend":"additive"}}}})";
constexpr auto prefab = R"({"schema":"kin.prefab/1","id":"quad","root":"root","entities":[
  {"id":"root","components":{"Transform3D":{},"ModelRenderer3D":{"asset":"shared-a.gltf"},
   "ModelMaterials3D":{"asset":"colors.kinmaterials"}}}]})";
constexpr auto scene = R"({"schema":"kin.scene/1","entities":[
  {"id":"camera","components":{"Transform3D":{"position":[0,0,5]},"SceneCamera3D":{"fov":60}}},
  {"id":"environment","components":{"SceneEnvironment3D":{"samples":1}}}],"prefabs":[
  {"id":"left","asset":"quad.kinprefab","overrides":{"root":{"Transform3D":{"position":[-1.25,0,0],"scale":[0.8,0.8,0.8]}}}},
  {"id":"right","asset":"quad.kinprefab","overrides":{"root":{"Transform3D":{"position":[1.25,0,0],"scale":[0.8,0.8,0.8]},
   "ModelMaterials3D":{"variant":"green"}}}}]})";

void cpu() {
    const auto parsed = parse_materials3d_asset(materials);
    check(parsed.ok() && parsed.value->variants.size() == 4, "valid material variants rejected");
    check(parsed.value->base.material.texture && parsed.value->base.material.texture->asset.empty(),
          "explicit texture clearing lost");
    const auto authored = parse_materials3d_asset(R"({"schema":"kin.materials3d/1",
        "parent":{"asset":"paint.kinmaterials","variant":"red"},
        "material":{"base_color_linear":[0.05,0.2,0.6,0.5009],"params":{"tint":null},"shader":null}})");
    check(authored.ok(), "material instance rejected");
    const auto back = parse_materials3d_asset(write_materials3d_asset(*authored));
    check(back && back->parent == "paint.kinmaterials" && back->parent_variant == "red" &&
              back->base.material.base_color_linear == LinearColor{.05f, .2f, .6f, .5009f} &&
              back->base.material.params.at("tint").count == 0 && back->base.material.shader &&
              back->base.material.shader->empty(),
          "material instance lost fields on save");
    for (const auto* text :
         {R"({"schema":"kin.materials3d/1","material":{"shader":12}})",
          R"({"schema":"kin.materials3d/1","parent":{"variant":"wet"}})",
          R"({"schema":"kin.materials3d/1","parent":"../outside.kinmaterials"})",
          R"({"schema":"kin.materials3d/1","material":{"color":[1,2,3],"base_color_linear":[0,0,1]}})",
          R"({"schema":"kin.materials3d/1","material":{"base_color_linear":[0,0,0,1.1]}})",
          R"({"schema":"kin.materials3d/1","material":{"shader_params":[1,2,3]}})",
          R"({"schema":"kin.materials3d/1","material":{"shader_params":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,"bad"]}})",
          R"({"schema":"unknown"})",
          R"({"schema":"kin.materials3d/1","metallic":0.1})",
          R"({"schema":"kin.materials3d/1","material":{"roughnes":0.1}})",
          R"({"schema":"kin.materials3d/1","material":{"roughness":-0.1}})",
          R"({"schema":"kin.materials3d/1","material":{"metallic":1.1}})",
          R"({"schema":"kin.materials3d/1","material":{"color":[256,0,0,255]}})",
          R"({"schema":"kin.materials3d/1","material":{"unlit":1}})",
          R"({"schema":"kin.materials3d/1","material":{"blend":"multiply"}})",
          R"({"schema":"kin.materials3d/1","material":{"wrap_u":"invalid"}})",
          R"({"schema":"kin.materials3d/1","material":{"texture":{"asset":"a.png","filter":"invalid"}}})",
          R"({"schema":"kin.materials3d/1","parts":[{"part":-1,"material":{}}]})",
          R"({"schema":"kin.materials3d/1","parts":[{"part":0.5,"material":{}}]})",
          R"({"schema":"kin.materials3d/1","parts":[{"part":0,"material":{}},{"part":0,"material":{}}]})"})
        check(!parse_materials3d_asset(text).ok(), "invalid material source accepted");
    check(!parse_materials3d_asset(std::string(1024 * 1024 + 1, ' ')).ok(), "material source budget ignored");
    const auto shader = parse_materials3d_asset(
        R"({"schema":"kin.materials3d/1","material":{"shader":"glass.spv","shader_params":[1.45,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]},"variants":{"plain":{"material":{"shader":null}}}})");
    check(shader.ok() && shader.value->base.material.shader == std::filesystem::path{"glass.spv"} &&
              (*shader.value->base.material.shader_params)[0] == 1.45f &&
              shader.value->variants.at("plain").material.shader->empty(),
          "shader parameters or explicit clearing lost");
    Scratch scratch;
    write(scratch.path / "colors.kinmaterials", materials);
    write(scratch.path / "quad.kinprefab", prefab);
    kin::EcsWorld world;
    register_builtin_editor_components(world);
    auto loaded = parse_scene_asset(scene, world.components());
    check(loaded.ok(), "shared scene codec rejected material component");
    auto instance = instantiate_scene_asset(world, *loaded.scene, scratch.path, world.components());
    check(instance.ok(), "material prefab instances failed");
    auto left = instance.by_authored_id.at("left"), right = instance.by_authored_id.at("right");
    check(left.get<ModelMaterials3D>()->variant.empty() && right.get<ModelMaterials3D>()->variant == "green",
          "prefab variant override leaked");
    check(world.components().patch_field(right, "ModelMaterials3D", "variant", std::string("ghost")),
          "material variant field patch failed");
    auto saved = build_scene_asset(world);
    check(saved.ok() && saved.scene->entities.size() == 2 && saved.scene->prefabs.size() == 2,
          "material save flattened prefab links");
    kin::EcsWorld copy;
    register_builtin_editor_components(copy);
    auto restored = instantiate_scene_asset(copy, *saved.scene, scratch.path, copy.components());
    check(restored.ok() && restored.by_authored_id.at("right").get<ModelMaterials3D>()->variant == "ghost" &&
              !restored.by_authored_id.at("right").get<ModelMaterials3D>()->binding,
          "save serialized runtime binding or lost variant");
}

void material_gpu(Renderer2D& renderer) {
    Scratch scratch;
    for (auto file : {"shared-a.gltf", "shared pixel.png", "parts.glb"})
        std::filesystem::copy_file(std::filesystem::path(KIN_TEST_MODELS) / file, scratch.path / file);
    write(scratch.path / "colors.kinmaterials", materials);
    write(scratch.path / "quad.kinprefab", prefab);
    write(scratch.path / "test.kinscene", scene);
    Renderer3D r3d{renderer};
    Assets3D assets{r3d, scratch.path};
    SceneSession3DOptions options;
    options.viewport = {160, 120};
    options.view.samples = 1;
    SceneSession3D session{r3d, assets, options};
    const auto ok = [&](const auto& value, const char* message) {
        if (!value)
            for (const auto& error : session.diagnostics())
                std::cerr << error << '\n';
        check(value, message);
    };
    ok(session.load("test.kinscene"), "material scene load failed");
    auto left = session.entity("left"), right = session.entity("right");
    auto model = left.get<ModelRenderer3D>()->model;
    {
        kin::EcsWorld manual;
        WorldRenderState3D state{manual};
        state.mutation_mode(SceneMutationMode3D::Tracked);
        auto prop = manual.entity("plain").set(Transform3D{}).set(ModelRenderer3D{.model = model});
        Scene3D collected;
        state.propagate_transforms();
        state.collect(collected);
        check(collected.draws().size() == model->parts.size(), "material-free C++ world collection regressed");
        prop.set(ModelMaterials3D{.asset = {"colors.kinmaterials"}, .variant = "green"});
        check(resolve_materials3d_assets(manual, assets), "tracked material bind failed");
        collected.clear();
        state.collect(collected);
        check(collected.draws()[0].material.color == Color::rgb(0, 255, 0), "tracked material binding was stale");
        prop.get_mut<ModelMaterials3D>()->asset = {};
        check(resolve_materials3d_assets(manual, assets), "tracked material clear failed");
        state.reset_work_stats();
        collected.clear();
        state.collect(collected);
        check(state.work_stats().collection_fallbacks == 1 && collected.draws()[0].material == model->parts[0].material,
              "native material resolver did not invalidate tracked extraction");
    }
    auto red = left.get<ModelMaterials3D>()->binding, green = right.get<ModelMaterials3D>()->binding;
    check(model == right.get<ModelRenderer3D>()->model && assets.stats().model_loads == 1,
          "variants duplicated model geometry");
    check(red && green && red != green && red->materials[0].color == Color::rgb(255, 0, 0) &&
              green->materials[0].color == Color::rgb(0, 255, 0),
          "variant colors incorrect");
    check(model->parts[0].material.texture && !red->materials[0].texture && red->materials[0].roughness == .75f &&
              green->materials[0].metallic == .6f,
          "patch changed imported material or lost inheritance");
    check(assets.load_materials("colors.kinmaterials", model).value_or({}).shared() == red,
          "identical bindings not shared");
    check(!left.raw().target(flecs::IsA).get<ModelMaterials3D>()->binding, "binding mutated prefab prototype");
    renderer.clear();
    ok(session.render(), "variant render failed");
    renderer.draw_texture(session.view()->texture(), {0, 0, 160, 120});
    std::vector<u8> pixels;
    Vec2i size;
    check(renderer.read_rgba({0, 0, 160, 120}, pixels, size) && size == Vec2i{160, 120}, "variant readback failed");
    const auto pixel = [&](int x, int y, int c) { return pixels[(y * 160 + x) * 4 + c]; };
    check(pixel(54, 60, 0) > 240 && pixel(54, 60, 1) < 10 && pixel(106, 60, 1) > 240 && pixel(106, 60, 0) < 10,
          "per-instance material colors not rendered");
    renderer.present();
    std::string error;
    const auto ghost = assets.load_materials("colors.kinmaterials", model, "ghost").value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    const auto glow = assets.load_materials("colors.kinmaterials", model, "glow").value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    const auto mask = assets.load_materials("colors.kinmaterials", model, "mask").value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(ghost && glow && mask && ghost->materials[0].blend == Blend3D::Alpha && !ghost->materials[0].casts_shadow &&
              mask->materials[0].alpha_cutoff == .4f && mask->materials[0].blend == Blend3D::Mask &&
              glow->materials[0].emissive == 2 && glow->materials[0].blend == Blend3D::Additive,
          "transparency/emissive settings lost");

#ifdef KIN_TEST_MATERIAL_SHADER
    {
        std::filesystem::copy_file(KIN_TEST_MATERIAL_SHADER, scratch.path / "custom.spv");
        write(
            scratch.path / "shader.kinmaterials",
            R"({"schema":"kin.materials3d/1","material":{"shader":"custom.spv","shader_params":[0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0]},"variants":{"plain":{"material":{"shader":null}}}})");
        auto shaded = assets.load_materials("shader.kinmaterials", model, {}).value_or({});
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(shaded && shaded->materials[0].shader && shaded->materials[0].shader_params[5] == 1,
              "shader material did not bind");
        auto shared = assets.load_material_shader("custom.spv").value_or({});
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(shared == shaded->materials[0].shader &&
                  assets.load_material_shader("./custom.spv").value_or({}) == shared,
              "shader source aliases not shared");
        const auto plain = assets.load_materials("shader.kinmaterials", model, "plain").value_or({});
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(plain && !plain->materials[0].shader, "plain variant did not clear custom shader");
        auto view = r3d.create_view({64, 64}).value_or({});
        Scene3D probe;
        probe.camera = Camera3D::look_at({0, 0, 3}, {0, 0, 0});
        (void)probe.draw(*model, Mat4f::identity(), colors::white, 0, shaded->materials);
        check(r3d.render(view, probe), "custom asset shader render failed");
        {
            auto target = renderer.create_render_target({64, 64});
            auto bind = renderer.scoped_render_target(target);
            renderer.clear();
            renderer.draw_texture(view.texture(), {0, 0, 64, 64});
            std::vector<u8> rgba;
            Vec2i size;
            check(renderer.read_rgba({0, 0, 64, 64}, rgba, size), "custom asset shader readback failed");
            const auto i = (32 * 64 + 32) * 4;
            check(rgba[i] < 10 && rgba[i + 1] > 150 && rgba[i + 2] < 10, "shader_params did not affect actual pixels");
        }
        const auto old = shaded->materials[0].shader;
        assets.invalidate("custom.spv");
        auto rebound = assets.load_materials("shader.kinmaterials", model, {}).value_or({});
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(rebound && rebound.shared() != shaded.shared() && rebound->materials[0].shader != old && old,
              "shader dependency invalidation lost retained handles");
        write(scratch.path / "broken.spv", "bad");
        write(scratch.path / "header.spv", std::string(20, 'x'));
        const auto entries = assets.stats().shader_entries;
        check(!assets.load_material_shader("broken.spv").value_or({}) && !assets.diagnostics().empty() &&
                  !assets.load_material_shader("missing.spv").value_or({}) &&
                  !assets.load_material_shader("header.spv").value_or({}) && assets.stats().shader_entries == entries,
              "failed shader cached or missing error");
        Assets3D uncached{r3d, scratch.path, {.shaders = 0}};
        const auto one = uncached.load_materials("shader.kinmaterials", model, {}).value_or({});
        error = kin::diagnostics3d_text(uncached.diagnostics());
        check(one && uncached.stats().shader_entries == 0 && uncached.stats().shader_loads == 1,
              "disabled shader cache duplicated one binding's shader");
    }
#endif
    // A material graph as a material file's surface: its parameters' values (merged across layers) in shader_params,
    // its texture in its slot; compiled now (glslc), or cooked (<graph>.spv) when glslc is not there; invalidated
    // when its source or its cooked file changes.
    if (shader_compiler_available()) {
        write(scratch.path / "glow.kingraph", R"({"schema": "kin.material-graph/1", "name": "glow",
            "parameters": [{"name": "tint", "type": "color", "default": [1, 1, 1, 1]},
                           {"name": "albedo", "type": "texture", "slot": "base"},
                           {"name": "wear", "type": "float", "min": 0, "max": 1, "step": 0.1, "default": 0.2}],
            "nodes": [{"id": "map", "type": "texture", "texture": "albedo"},
                      {"id": "color", "type": "multiply", "inputs": {"a": "map.rgb", "b": "tint.rgb"}}],
            "outputs": {"base_color": "color", "roughness": 1}})");
        write(scratch.path / "graph.kinmaterials", R"({"schema":"kin.materials3d/1","material":{
            "graph": "glow.kingraph", "params": {"tint": [0, 1, 0, 1],
            "albedo": {"asset":"shared pixel.png","sampler":{"wrap_u":"mirror"}}}},
            "variants": {"red": {"material": {"params": {"tint": [1, 0, 0]}}},
                         "off": {"material": {"graph": null}}}})");
        auto green = assets.load_materials("graph.kinmaterials", model, {}).value_or({});
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(green && green->materials[0].surface && green->materials[0].shader_params[0] == 0 &&
                  green->materials[0].shader_params[1] == 1 && green->materials[0].texture,
              "graph material did not bind");
        const auto red = assets.load_materials("graph.kinmaterials", model, "red").value_or({});
        check(red && red->materials[0].shader_params[0] == 1 && red->materials[0].shader_params[1] == 0 &&
                  red->materials[0].shader_params[3] == 1 && red->materials[0].surface == green->materials[0].surface,
              "a variant's param did not merge over the base's (or the graph was compiled twice)");
        const auto off = assets.load_materials("graph.kinmaterials", model, "off").value_or({});
        check(off && !off->materials[0].surface, "graph: null did not clear the surface");
        write(scratch.path / "child.kinmaterials", R"({"schema":"kin.materials3d/1","parent":"graph.kinmaterials",
            "material":{"params":{"tint":null,"wear":0.75,"albedo":{"asset":"shared pixel.png","sampler":"inherit"}}}})");
        const auto child = assets.load_materials("child.kinmaterials", model, {}).value_or({});
        check(child && child->materials[0].surface == green->materials[0].surface &&
                  child->materials[0].texture == green->materials[0].texture &&
                  child->materials[0].texture_samplers[0] &&
                  child->materials[0].texture_samplers[0]->wrap_u == Wrap3D::Mirror &&
                  child->materials[0].shader_params[0] == 1 && child->materials[0].shader_params[4] == .75f,
              "inherited graph lost its texture, reset or parameter override");
        for (const char* bad :
             {R"({"schema":"kin.materials3d/1","material":{"params":{"tint":[1,0,0,1]}}})",
              R"({"schema":"kin.materials3d/1","material":{"graph":"glow.kingraph","params":{"nope":1}}})",
              R"({"schema":"kin.materials3d/1","parent":"graph.kinmaterials","material":{"params":{"nope":null}}})",
              R"({"schema":"kin.materials3d/1","parent":"graph.kinmaterials","material":{"params":{"wear":1.1}}})",
              R"({"schema":"kin.materials3d/1","material":{"graph":"glow.kingraph","params":{"albedo":1}}})",
              R"({"schema":"kin.materials3d/1","material":{"graph":"missing.kingraph"}})"}) {
            write(scratch.path / "badgraph.kinmaterials", bad);
            assets.invalidate("badgraph.kinmaterials");
            check(!assets.load_materials("badgraph.kinmaterials", model, {}).value_or({}) &&
                      !assets.diagnostics().empty(),
                  "a bad graph material was accepted");
        }
        // Drawn: the graph's green on the model.
        {
            auto view = r3d.create_view({64, 64}).value_or({});
            Scene3D probe;
            probe.camera = Camera3D::look_at({0, 0, 3}, {0, 0, 0});
            probe.lights.ambient = {1, 1, 1};
            (void)probe.draw(*model, Mat4f::identity(), colors::white, 0, green->materials);
            check(r3d.render(view, probe), "graph material render failed");
            auto target = renderer.create_render_target({64, 64});
            auto bind = renderer.scoped_render_target(target);
            renderer.clear();
            renderer.draw_texture(view.texture(), {0, 0, 64, 64});
            std::vector<u8> rgba;
            Vec2i size;
            check(renderer.read_rgba({0, 0, 64, 64}, rgba, size), "graph material readback failed");
            const auto i = (32 * 64 + 32) * 4;
            check(rgba[i + 1] > rgba[i] + 20 && rgba[i + 1] > rgba[i + 2] + 20, "the graph's tint did not draw");
        }
        // Edited: invalidating the source rebinds a new surface.
        const auto before = green->materials[0].surface;
        write(scratch.path / "glow.kingraph",
              read(scratch.path / "glow.kingraph")
                  .replace(read(scratch.path / "glow.kingraph").find("\"roughness\": 1"), 14, "\"roughness\": 0.5"));
        assets.invalidate("glow.kingraph");
        auto edited = assets.load_materials("graph.kinmaterials", model, {}).value_or({});
        check(edited && edited->materials[0].surface && edited->materials[0].surface != before,
              "editing the graph did not rebind it");
        // Cooked: what a game without glslc loads; a newer source is not shadowed by an older cooked file.
        std::string why;
        const auto cooked = cook_material_graph3d(read(scratch.path / "glow.kingraph"), &why);
        check(cooked.has_value(), "the graph did not cook");
        const auto bytes = pack_cooked_material_graph3d(*cooked);
        write(scratch.path / "glow.kingraph.spv", std::string(bytes.begin(), bytes.end()));
        const char* glslc = std::getenv("KIN_GLSLC");
        const std::string kept = glslc ? glslc : "";
        set_env("KIN_GLSLC", "/nonexistent/glslc");
        {
            Assets3D shipped{r3d, scratch.path};
            const auto loaded = shipped.load_materials("graph.kinmaterials", model, {}).value_or({});
            error = kin::diagnostics3d_text(shipped.diagnostics());
            check(loaded && loaded->materials[0].surface && loaded->materials[0].shader_params[1] == 1,
                  "the cooked graph did not load without glslc");
            const std::string graph_text = read(scratch.path / "glow.kingraph");
            std::filesystem::remove(scratch.path / "glow.kingraph");
            Assets3D source_less{r3d, scratch.path};
            auto held = source_less.load_material_graph("glow.kingraph").value_or({});
            check(held.surface && held.graph.parameters.back().max == 1, "cooked graph lost its parameter range");
            source_less.clear();
            const auto fresh = source_less.load_material_graph("glow.kingraph").value_or({});
            check(fresh.surface && fresh.surface != held.surface, "clear retained a cached graph");
            write(scratch.path / "glow.kingraph", read(scratch.path / "graph.kinmaterials")); // newer, not a graph
            Assets3D stale{r3d, scratch.path};
            check(!stale.load_material_graph("glow.kingraph").value_or({}).surface &&
                      kin::diagnostics3d_text(stale.diagnostics()).find("not cooked") != std::string::npos,
                  "an older cooked graph shadowed its newer source");
            // A sound graph newer than its cooked file (an update that rewrote the graph alone): with no glslc
            // to compile it, the cooked file is used.
            write(scratch.path / "glow.kingraph", graph_text);
            Assets3D updated{r3d, scratch.path};
            check(updated.load_material_graph("glow.kingraph").value_or({}).surface,
                  "a sound graph newer than its cooked file was refused without glslc");
        }
        set_env("KIN_GLSLC", kept.empty() ? nullptr : kept.c_str());
    }
    // Sampling belongs to each map: images share by colour/data role, including a legacy nearest material override.
    write(scratch.path / "maps.kinmaterials", R"({"schema":"kin.materials3d/1","material":{
        "texture":{"asset":"shared pixel.png","filter":"nearest"},
        "normal":{"asset":"shared pixel.png","filter":"nearest"},
        "occlusion":{"asset":"shared pixel.png","filter":"nearest"}}})");
    auto maps = assets.load_materials("maps.kinmaterials", model, {}).value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(maps && maps->materials[0].texture == model->parts[0].material.texture &&
              maps->materials[0].normal == model->parts[0].material.normal &&
              maps->materials[0].normal == maps->materials[0].occlusion &&
              maps->materials[0].texture != maps->materials[0].normal,
          "texture sharing lost colour/data role semantics");
    auto filtered = assets.load_texture("shared pixel.png", false, true).value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(filtered && filtered == maps->materials[0].texture &&
              maps->materials[0].texture_samplers[0]->min == TextureFilter3D::Nearest &&
              maps->materials[0].texture_samplers[0]->mip == MipFilter3D::None,
          "independent nearest sampling duplicated an image or lost its filter");

    {
        Assets3D maps{r3d, scratch.path};
        const std::filesystem::path layers[] = {"shared pixel.png"};
        const auto first = maps.load_map_array(layers).value_or({});
        check(first && maps.load_map_array(layers).value_or({}) == first, "graph maps not shared");
        maps.invalidate("shared pixel.png");
        const auto edited = maps.load_map_array(layers).value_or({});
        check(edited && edited != first, "a changed layer did not invalidate the graph map array");
        maps.clear();
        const auto fresh = maps.load_map_array(layers).value_or({});
        check(fresh && fresh != edited, "clear retained a cached graph map array");
    }
    auto parts = assets.load_model("parts.glb").value_or({}).shared();
    // The imported material has no normal or AO slots. Assigning only the maps should enable both.
    const auto assigned = assets.load_materials("maps.kinmaterials", parts, {}).value_or({});
    check(assigned && assigned->materials[0].normal && assigned->materials[0].normal_scale == 1 &&
              assigned->materials[0].occlusion && assigned->materials[0].occlusion_strength == 1,
          "import disabled normal or occlusion maps assigned later");
    write(scratch.path / "parts.kinmaterials", R"({"schema":"kin.materials3d/1","material":{"roughness":0.9},
      "parts":[{"part":0,"material":{"metallic":0.4}}],"variants":{"wet":{"material":{"roughness":0.2},
      "parts":[{"part":1,"material":{"emissive":3}}]}}})");
    auto layered = assets.load_materials("parts.kinmaterials", parts, "wet").value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(layered && layered->materials.size() == parts->parts.size() && layered->materials[0].metallic == .4f &&
              layered->materials[0].roughness == .2f && layered->materials[1].emissive == 3 &&
              layered->materials[2].emissive == parts->parts[2].material.emissive,
          "per-part layering incorrect");
    {
        write(scratch.path / "base.kinmaterials", read(scratch.path / "parts.kinmaterials"));
        write(scratch.path / "finish.kinmaterials", R"({"schema":"kin.materials3d/1",
            "parent":{"asset":"base.kinmaterials","variant":"wet"},
            "material":{"texture":"absent.png","normal":{"asset":"absent.png","filter":"nearest"},
                        "base_color_linear":[0.1,0.2,0.3,0.5009]}})");
        write(scratch.path / "instance.kinmaterials", R"({"schema":"kin.materials3d/1",
            "parent":"finish.kinmaterials","material":{"texture":null,"roughness":0.1,
                "normal":{"asset":"shared pixel.png","sampler":"inherit"}},
            "variants":{"blue":{"parts":[{"part":0,"material":{"color":[0,0,255]}}]}}})");
        const auto load = [&] { return assets.load_materials("instance.kinmaterials", parts, "blue").value_or({}); };
        const auto before = load();
        check(before && before->materials[0].metallic == .4f && before->materials[1].emissive == 3 &&
                  before->materials[1].roughness == .1f && before->materials[0].base_color_linear().b == 1 &&
                  before->materials[1].base_color_linear().a == .5009f && !before->materials[0].texture &&
                  before->materials[0].texture_samplers[2] &&
                  before->materials[0].texture_samplers[2]->min == TextureFilter3D::Nearest,
              "parent variant and part overrides merged incorrectly");
        write(scratch.path / "base.kinmaterials",
              R"({"schema":"kin.materials3d/1","parent":"./instance.kinmaterials"})");
        assets.invalidate("base.kinmaterials");
        check(!load() && diagnostics3d_text(assets.diagnostics()).find("cycle") != std::string::npos,
              "parent cycle accepted or dependency not tracked");
        write(scratch.path / "base.kinmaterials", R"({"schema":"kin.materials3d/1",
            "variants":{"wet":{"material":{"metallic":0.7}}}})");
        assets.invalidate("base.kinmaterials");
        const auto after = load();
        check(after && after->materials[0].metallic == .7f && before->materials[0].metallic == .4f,
              "an inherited material failed to rebind or changed its last good handle");
    }
    {
        Scene3D direct;
        const Material3D wrong[] = {{}};
        bool rejected = false;
        rejected = !direct.draw(*parts, {}, colors::white, 0, wrong);
        check(!direct.diagnostics().empty(), "missing draw rejection diagnostics");
        check(rejected && direct.draws().empty(), "mismatched material array partially submitted a model");
    }
    // A unique name resolves to the same index; duplicate names require indices.
    auto named_model = std::make_shared<Model3D>(*parts);
    named_model->parts[0].name = "unique";
    write(scratch.path / "names.kinmaterials",
          R"({"schema":"kin.materials3d/1","parts":[{"part":"unique","material":{"metallic":0.8}}]})");
    auto named = assets.load_materials("names.kinmaterials", named_model, {}).value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(named && named->materials[0].metallic == .8f, "unique name selector failed");
    named_model->parts[1].name = "unique";
    assets.invalidate("names.kinmaterials");
    check(!assets.load_materials("names.kinmaterials", named_model, {}).value_or({}) &&
              kin::diagnostics3d_text(assets.diagnostics()).find("ambiguous") != std::string::npos,
          "ambiguous part name accepted");
    for (const auto* rules : {R"({"schema":"kin.materials3d/1","parts":[{"part":99,"material":{}}]})",
                              R"({"schema":"kin.materials3d/1","parts":[{"part":"missing","material":{}}]})"}) {
        write(scratch.path / "bad.kinmaterials", rules);
        assets.invalidate("bad.kinmaterials");
        check(!assets.load_materials("bad.kinmaterials", parts, {}).value_or({}) &&
                  !kin::diagnostics3d_text(assets.diagnostics()).empty(),
              "bad selector accepted");
    }
    check(!assets.load_materials("colors.kinmaterials", model, "unknown").value_or({}), "unknown variant accepted");

    // Activated session registry edits validate/bind transactionally. Standalone
    // registry worlds retain their explicit binding contract above.
    const auto original_variant = left.get<ModelMaterials3D>()->variant;
    check(!session.world()->components().patch_field(left, "ModelMaterials3D", "variant", std::string("unknown")) &&
              !session.world()->components().last_error().empty() &&
              left.get<ModelMaterials3D>()->variant == original_variant && left.get<ModelMaterials3D>()->binding == red,
          "invalid live material edit changed reference/binding");
    check(session.world()->components().patch_field(left, "ModelMaterials3D", "asset", ComponentAssetRef{}),
          "clear material edit failed");
    check(!left.get<ModelMaterials3D>()->binding && right.get<ModelMaterials3D>()->binding == green &&
              resolve_materials3d_assets(*session.world(), assets).diagnostics.empty(),
          "clearing overrides mutated sibling");
    ok(session.reload(), "material reload failed");
    auto* old_world = session.world();
    const auto old_model = session.entity("left").get<ModelRenderer3D>()->model;
    write(scratch.path / "colors.kinmaterials", "broken");
    check(!session.reload_if_changed() && session.world() == old_world, "broken material replaced active scene");
    std::filesystem::remove(scratch.path / "colors.kinmaterials");
    check(!session.reload_if_changed() && session.world() == old_world, "deleted material replaced active scene");
    write(scratch.path / "colors.kinmaterials", std::string(materials) + "\n");
    check(session.reload_if_changed().value == SceneSession3DReload::Activated &&
              session.entity("left").get<ModelRenderer3D>()->model == old_model,
          "material edit reuploaded model or failed recovery");

    std::filesystem::copy_file(scratch.path / "shared pixel.png", scratch.path / "override.png");
    const auto png = read(scratch.path / "override.png");
    write(scratch.path / "colors.kinmaterials",
          R"({"schema":"kin.materials3d/1","material":{"texture":"override.png"},"variants":{"green":{}}})");
    check(session.reload_if_changed().value == SceneSession3DReload::Activated, "map dependency load failed");
    auto previous = session.entity("left").get<ModelMaterials3D>()->binding;
    write(scratch.path / "override.png", "corrupt");
    old_world = session.world();
    check(!session.reload_if_changed() && session.world() == old_world, "corrupt material texture replaced scene");
    write(scratch.path / "override.png", png);
    check(session.reload_if_changed().value == SceneSession3DReload::Activated &&
              session.entity("left").get<ModelRenderer3D>()->model == old_model &&
              session.entity("left").get<ModelMaterials3D>()->binding->materials[0].texture !=
                  previous->materials[0].texture,
          "texture edit did not refresh material independently of geometry");

    session.entity("left").get_mut<ModelRenderer3D>()->model = parts;
    ok(session.collect(), "collection after model replacement failed");
    for (const auto& part : parts->parts) {
        check(std::ranges::any_of(
                  session.scene()->draws(),
                  [&](const auto& draw) { return draw.mesh == part.mesh && draw.material == part.material; }),
              "model replacement used stale material indices");
    }
    check(resolve_materials3d_assets(*session.world(), assets).diagnostics.empty() &&
              session.entity("left").get<ModelMaterials3D>()->binding->materials.size() == parts->parts.size(),
          "material binding did not follow replacement model");

    // Shared binding metadata must never pin meshes. A failed model replacement
    // cannot accidentally apply a stale per-part array to the new model.
    std::filesystem::copy_file(scratch.path / "parts.glb", scratch.path / "release.glb");
    {
        auto isolated = assets.load_model("release.glb").value_or({}).shared();
        auto binding = assets.load_materials("parts.kinmaterials", isolated, "wet").value_or({}).shared();
        std::weak_ptr<IMeshBackend3D> mesh_weak = isolated->parts[0].mesh.backend();
        isolated.reset();
        check(binding && binding->model.expired() && mesh_weak.expired(),
              "material binding/cache pinned model geometry");
    }
    previous.reset();
    red.reset();
    green.reset();
    assert(session.unload());
    assets.trim();
    {
        Assets3D small{r3d, scratch.path, {.materials = 1}};
        auto one = small.load_materials("colors.kinmaterials", model).value_or({}).shared();
        auto two = small.load_materials("colors.kinmaterials", model, "green").value_or({}).shared();
        std::weak_ptr<const MaterialBinding3D> weak = two;
        check(one && two && small.stats().material_entries == 1, "material cache exceeded metadata budget");
        one.reset();
        two.reset();
        small.trim();
        check(weak.expired() && small.stats().material_entries == 0, "material cache retained binding ownership");
    }

    Scratch packed;
    const auto archive = packed.path / "art.kinpak";
    write(scratch.path / "colors.kinmaterials", materials);
    // The graph as a game ships it: cooked beside it in its pack (its source left out, as the cooked file is enough).
    const bool cooked_graph = std::filesystem::exists(scratch.path / "glow.kingraph.spv");
    std::filesystem::remove(scratch.path / "glow.kingraph");
    check(write_content_pack(scratch.path, archive).ok, "material pack write failed");
    const auto mount = packed.path / "virtual";
    mount_content_pack(mount, ContentPack::open(archive));
    {
        Assets3D packed_assets{r3d, mount};
        SceneSession3D packed_session{r3d, packed_assets, options};
        check(packed_session.load("test.kinscene"), "packed material references failed");
        if (cooked_graph) {
            const char* glslc = std::getenv("KIN_GLSLC");
            const std::string kept = glslc ? glslc : "";
            set_env("KIN_GLSLC", "/nonexistent/glslc");
            const auto shipped = packed_assets.load_materials("graph.kinmaterials", model, {}).value_or({});
            const auto inherited = packed_assets.load_materials("child.kinmaterials", model, {}).value_or({});
            const auto graph = packed_assets.load_material_graph("glow.kingraph").value_or({});
            error = kin::diagnostics3d_text(packed_assets.diagnostics());
            set_env("KIN_GLSLC", kept.empty() ? nullptr : kept.c_str());
            check(shipped && shipped->materials[0].surface && shipped->materials[0].shader_params[1] == 1,
                  "the cooked graph in a pack did not load without glslc");
            check(inherited && inherited->materials[0].surface == shipped->materials[0].surface &&
                      inherited->materials[0].shader_params[4] == .75f && !graph.graph.surface.empty(),
                  "packed inheritance lost the cooked graph's GLSL or a child override");
        }
#ifdef KIN_TEST_MATERIAL_SHADER
        const auto packed_shader = packed_assets.load_materials("shader.kinmaterials", model, {}).value_or({});
        error = kin::diagnostics3d_text(packed_assets.diagnostics());
        check(packed_shader && packed_shader->materials[0].shader, "packed shader reference failed");
#endif
    }
    unmount_content_pack(mount);

    if (r3d.capabilities().skinning) {
        Assets3D real_assets{r3d, KIN_TEST_SUMMIT};
        SceneSession3D camp{r3d, real_assets, options};
        check(camp.load("scenes/camp.kinscene") && camp.step(1.f / 60), "camp material variants failed");
        if (std::getenv("KIN_TEST_MATERIAL_CAPTURE"))
            check(camp.resize({640, 360}), "camp capture resize failed");
        renderer.clear();
        check(camp.render(), "camp material render failed");
        const bool capture = std::getenv("KIN_TEST_MATERIAL_CAPTURE") != nullptr;
        renderer.draw_texture(camp.view()->texture(), capture ? Rectf{0, 0, 640, 360} : Rectf{0, 0, 160, 120});
        if (const auto* path = std::getenv("KIN_TEST_MATERIAL_CAPTURE"))
            check(renderer.save_png(path), "camp material capture failed");
        renderer.present();
        auto survivor = camp.entity("survivor");
        survivor.set(ModelMaterials3D{.asset = {(scratch.path / "colors.kinmaterials").string()}, .variant = "green"});
        check(resolve_materials3d_assets(*camp.world(), real_assets).diagnostics.empty() && camp.collect(),
              "skinned material binding failed");
        bool green_skin = false;
        for (const auto& draw : camp.scene()->draws())
            if (draw.mesh.skinned() && draw.material.color == Color::rgb(0, 255, 0))
                green_skin = true;
        check(green_skin, "skinned draw ignored material override");
    }
}
} // namespace
int main(int argc, char** argv) {
    try {
        cpu();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    if (argc > 1 && std::string_view(argv[1]) == "cpu")
        return 0;
    bool ready = false;
    try {
        App app{};
        const bool capture = std::getenv("KIN_TEST_MATERIAL_CAPTURE") != nullptr;
        auto& window = app.create_window({.title = "material-assets3d-tests",
                                          .width = capture ? 640 : 160,
                                          .height = capture ? 360 : 120,
                                          .hidden = true});
        auto backend = make_render_backend(window, false, true);
        if (!backend || backend->name() != "SDL_GPU")
            throw std::runtime_error("GPU backend required for material checks");
        ready = true;
        Renderer2D renderer{std::move(backend)};
        material_gpu(renderer);
        std::cout << "Material variants, prefab overrides, texture sharing and reload checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        const char* required = std::getenv("KIN_REQUIRE_GPU_TESTS");
        return ready || (required && std::string_view(required) != "0") ? 1 : 77;
    }
}
