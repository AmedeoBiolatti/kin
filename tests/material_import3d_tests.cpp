// Other engines' materials as kin's (kin/render3d/material_import3d.hpp), on the CPU: Godot's StandardMaterial3D and
// ORMMaterial3D read into kin.materials3d/1 with the textures kin needs (metallic and roughness channels packed into
// one map, occlusion moved to R, an added emission colour put into its map); what kin can't show is noted; files that
// aren't such materials are refused. With KIN_TEST_GODOT_PROJECT (a Godot project folder), every material of it is
// imported (a dry run); with KIN_TEST_UNITY_PROJECT, every .mat of a Unity project. Unity's .mat: URP Lit, Standard,
// HDRP Lit, their maps packed, tiling, emission, surfaces; TIFF and PSD pictures decoded; Unreal's, as
// tools/import_material/unreal_export.py exports them.
#include "image_decode3d.hpp"
#include "material_import3d_impl.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <kin/assets/image.hpp>
#include <kin/render3d/material_asset3d.hpp>
#include <kin/render3d/material_graph3d.hpp>
#include <kin/render3d/material_import3d.hpp>
#include <kin/renderer/color.hpp>
#include <kin/renderer/shader_compiler.hpp>
#include <string>

namespace {
using namespace kin;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::cerr << __FILE__ << ":" << __LINE__ << ": " #condition "\n";                                          \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

struct Scratch {
    fs::path path =
        fs::temp_directory_path() /
        ("kin-material-import-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() { fs::create_directories(path); }
    ~Scratch() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

void write(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

// A picture of 4 x 2 texels, each (r, g, b, a) made from its index.
Image picture(u8 r, u8 g, u8 b, u8 a = 255) {
    Image image{{4, 2}, std::vector<u8>(4 * 2 * 4)};
    for (int i = 0; i < 8; ++i) {
        image.rgba[i * 4 + 0] = u8(r + i);
        image.rgba[i * 4 + 1] = u8(g + i);
        image.rgba[i * 4 + 2] = u8(b + i);
        image.rgba[i * 4 + 3] = a;
    }
    return image;
}

bool contains_text(const std::string& text, std::string_view what) {
    return text.find(what) != std::string::npos;
}
// Every texture parameter of an imported graph repeats (the engines' default; a map without a sampler would clamp).
bool graph_maps_repeat(const MaterialPatch3D& p) {
    for (const auto& [name, v] : p.params)
        if (v.texture && (!v.texture->sampler || v.texture->sampler->wrap_u != Wrap3D::Repeat ||
                          v.texture->sampler->wrap_v != Wrap3D::Repeat))
            return false;
    return true;
}

bool has_note(const ImportedMaterial3D& m, std::string_view what) {
    return std::any_of(m.notes.begin(), m.notes.end(), [&](const std::string& n) { return n.find(what) == 0; });
}

void standard_material() {
    Scratch scratch;
    const fs::path project = scratch.path / "game", content = scratch.path;
    write(project / "project.godot", "[rendering]\nlights_and_shadows/use_physical_light_units=true\n");
    CHECK(save_image(picture(10, 20, 30), project / "tex/albedo.png"));
    CHECK(save_image(picture(100, 0, 0), project / "tex/metal.png")); // metallic in R
    CHECK(save_image(picture(0, 50, 0), project / "tex/rough.png"));  // roughness in G
    CHECK(save_image(picture(0, 0, 200), project / "tex/ao.png"));    // occlusion in B
    CHECK(save_image(picture(40, 40, 40), project / "tex/glow.png"));
    write(project / "materials/brick.tres",
          R"([gd_resource type="StandardMaterial3D" load_steps=6 format=3 uid="uid://x"]

[ext_resource type="Texture2D" uid="uid://a" path="res://tex/albedo.png" id="1_a"]
[ext_resource type="Texture2D" uid="uid://m" path="res://tex/metal.png" id="2_m"]
[ext_resource type="Texture2D" uid="uid://r" path="res://tex/rough.png" id="3_r"]
[ext_resource type="Texture2D" uid="uid://o" path="res://tex/ao.png" id="4_o"]
[ext_resource type="Texture2D" uid="uid://e" path="res://tex/glow.png" id="5_e"]

[resource]
resource_name = "Brick"
transparency = 2
alpha_scissor_threshold = 0.3
cull_mode = 2
albedo_color = Color(1, 0.5, 0.25, 1)
albedo_texture = ExtResource("1_a")
metallic = 0.5
metallic_texture = ExtResource("2_m")
roughness = 0.8
roughness_texture = ExtResource("3_r")
roughness_texture_channel = 1
normal_enabled = false
ao_enabled = true
ao_texture = ExtResource("4_o")
ao_texture_channel = 2
emission_enabled = true
emission = Color(0.5, 0, 0, 1)
emission_energy_multiplier = 2.0
emission_intensity = 10.0
emission_texture = ExtResource("5_e")
backlight_enabled = true
texture_filter = 0
texture_repeat = false
)");
    const auto result = import_godot_material(project / "materials/brick.tres",
                                              {.project = project, .content = content, .out = content / "kin"});
    if (!result) {
        for (const auto& d : result.diagnostics)
            std::cerr << d << '\n';
        CHECK(false);
    }
    const auto& m = *result;
    const auto& p = m.asset.base.material;
    CHECK(m.name == "Brick");
    CHECK(p.color && p.color->r == 255 && p.color->g == 128 && p.color->b == 64 && p.color->a == 255);
    CHECK(p.texture && p.texture->asset == fs::path("game/tex/albedo.png")); // in place: inside the content
    CHECK(p.texture->sampler && p.texture->sampler->min == TextureFilter3D::Nearest &&
          p.texture->sampler->mip == MipFilter3D::None && p.texture->sampler->wrap_u == Wrap3D::Clamp);
    CHECK(*p.metallic == 0.5f && std::abs(*p.roughness - 0.8f) < 1e-6f);
    CHECK(*p.blend == Blend3D::Mask && std::abs(*p.alpha_cutoff - 0.3f) < 1e-6f && *p.double_sided);
    CHECK(p.normal && p.normal->asset.empty()); // off: the model's own cleared
    // Metallic and roughness packed as kin's map: roughness's G in G, metallic's R in B.
    const Image packed = load_image(content / p.metallic_roughness->asset);
    CHECK(packed.size == (Vec2i{4, 2}));
    for (int i = 0; i < 8; ++i)
        CHECK(packed.rgba[i * 4 + 1] == 50 + i && packed.rgba[i * 4 + 2] == 100 + i);
    // Occlusion's B moved to R.
    const Image ao = load_image(content / p.occlusion->asset);
    for (int i = 0; i < 8; ++i)
        CHECK(ao.rgba[i * 4] == 200 + i);
    // Emission: colour added to the map (linear), the brightest texel 1, its strength the energy (2 x 10 nits).
    CHECK(*p.emission_mode == EmissionMode3D::Independent && p.emissive_texture && !p.emissive_texture->asset.empty());
    const Image glow = load_image(content / p.emissive_texture->asset);
    const auto linear = [](u8 c) {
        const float v = c / 255.0f;
        return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    const float red = 0.214041f; // Color(0.5) in linear light
    const float peak = linear(47) + red;
    CHECK(std::abs(*p.emissive - 20.0f * peak) < 0.05f);
    CHECK(glow.rgba[7 * 4] == 255 && glow.rgba[7 * 4 + 1] < glow.rgba[7 * 4]); // the brightest, red
    CHECK(has_note(m, "backlight_enabled") && has_note(m, "emission in nits"));
    CHECK(m.written.size() == 3 && fs::exists(m.file));
    // The file kin reads.
    const auto read_back = load_materials3d_asset(m.file);
    CHECK(read_back && read_back->base.material.metallic == p.metallic);
}

void orm_and_refusals() {
    Scratch scratch;
    const fs::path project = scratch.path / "game";
    write(project / "project.godot", "[application]\n");
    CHECK(save_image(picture(255, 128, 64), project / "orm.png"));
    write(project / "orm.tres", R"([gd_resource type="ORMMaterial3D" format=3]
[ext_resource type="Texture2D" path="res://orm.png" id="1"]
[sub_resource type="NoiseTexture2D" id="noise"]
[resource]
orm_texture = ExtResource("1")
ao_enabled = true
emission_enabled = true
emission = Color(0, 0.2, 0, 1)
detail_albedo = SubResource("noise")
uv1_scale = Vector3(2, 2, 1)
)");
    // Outside the content: the map is copied in.
    const fs::path content = scratch.path / "content";
    const auto orm = import_godot_material(project / "orm.tres",
                                           {.project = project, .content = content, .out = content / "materials"});
    CHECK(orm.ok());
    const auto& p = orm->asset.base.material;
    CHECK(p.metallic_roughness && p.occlusion && p.metallic_roughness->asset == p.occlusion->asset);
    CHECK(fs::exists(content / p.metallic_roughness->asset));
    CHECK(*p.emissive == 1.0f && p.emission_color->g > 0.0f && p.emissive_texture->asset.empty()); // no units: x1
    CHECK(has_note(*orm, "detail_albedo") && !has_note(*orm, "uv1_scale"));
    CHECK(p.uv_scale->x == 2.0f && p.uv_scale->y == 2.0f && p.uv_offset->x == 0.0f);
    // A dry run writes nothing.
    const auto dry = import_godot_material(
        project / "orm.tres", {.project = project, .content = content, .out = content / "dry", .write = false});
    CHECK(dry.ok() && !fs::exists(content / "dry"));

    write(project / "env.tres", "[gd_resource type=\"Environment\" format=3]\n[resource]\nbackground_mode = 2\n");
    CHECK(!import_godot_material(project / "env.tres", {.project = project, .content = content, .out = content}).ok());
    write(project / "broken.tres", "[gd_resource type=\"StandardMaterial3D\" format=3]\n[resource]\nroughness = \n");
    CHECK(
        !import_godot_material(project / "broken.tres", {.project = project, .content = content, .out = content}).ok());
    write(project / "missing.tres", "[gd_resource type=\"StandardMaterial3D\" format=3]\n"
                                    "[ext_resource type=\"Texture2D\" path=\"res://gone.png\" id=\"1\"]\n"
                                    "[resource]\nalbedo_texture = ExtResource(\"1\")\n");
    const auto missing =
        import_godot_material(project / "missing.tres", {.project = project, .content = content, .out = content});
    CHECK(missing.ok() && has_note(*missing, "albedo_texture") && missing->asset.base.material.texture->asset.empty());
}

// The writer's text reads back as the asset it was made from.
void writer_round_trip() {
    MaterialsAsset3D asset;
    auto& p = asset.base.material;
    p.color = Color{1, 2, 3, 4};
    p.roughness = 0.73f;
    p.blend = Blend3D::Additive;
    p.emission_mode = EmissionMode3D::Independent;
    p.emission_color = LinearRgb{0.5f, 0.25f, 2.0f};
    p.texture = MaterialTexture3D{.asset = "a/b.png", .nearest = true};
    p.normal = MaterialTexture3D{};
    p.uv_scale = Vec2f{2.0f, 0.5f};
    p.uv_offset = Vec2f{0.25f, -1.0f};
    asset.base.parts.push_back({.name = "Canvas", .material = {.double_sided = true}});
    asset.variants["wet"].material.roughness = 0.2f;
    const std::string text = write_materials3d_asset(asset);
    CHECK(text.find("0.73,") != std::string::npos); // as written, not 0.7300000190734863
    const auto back = parse_materials3d_asset(text);
    CHECK(back.ok());
    const auto& q = back->base.material;
    CHECK(q.color == p.color && q.roughness == p.roughness && q.blend == p.blend && q.emission_color->b == 2.0f);
    CHECK(q.texture->asset == "a/b.png" && q.texture->nearest && q.normal && q.normal->asset.empty());
    CHECK(q.uv_scale == p.uv_scale && q.uv_offset == p.uv_offset);
    CHECK(back->base.parts.size() == 1 && back->base.parts[0].name == "Canvas" &&
          *back->base.parts[0].material.double_sided);
    CHECK(back->variants.at("wet").material.roughness == 0.2f);
}

// A Unity project's asset: the file and its .meta with its GUID.
void unity_asset(const fs::path& file, const std::string& guid) {
    write(fs::path(file.string() + ".meta"), "fileFormatVersion: 2\nguid: " + guid + "\nTextureImporter:\n");
}

std::string unity_mat(const std::string& name, const std::string& shader, const std::string& textures,
                      const std::string& floats, const std::string& colors, const std::string& keywords = "") {
    return "%YAML 1.1\n%TAG !u! tag:unity3d.com,2011:\n--- !u!21 &2100000\nMaterial:\n  serializedVersion: 6\n"
           "  m_Name: " +
           name + "\n  m_Shader: " + shader + "\n  m_ShaderKeywords: " + keywords +
           "\n  m_SavedProperties:\n    serializedVersion: 3\n    m_TexEnvs:\n" + textures + "    m_Floats:\n" +
           floats + "    m_Colors:\n" + colors + "--- !u!114 &1\nMonoBehaviour:\n  m_Name: \n";
}
std::string tex(const std::string& key, const std::string& guid, std::string scale = "{x: 1, y: 1}",
                std::string offset = "{x: 0, y: 0}") {
    return "    - " + key + ":\n        m_Texture: {fileID: 2800000, guid: " + guid +
           ", type: 3}\n        m_Scale: " + scale + "\n        m_Offset: " + offset + "\n";
}

void unity_materials() {
    Scratch scratch;
    const fs::path project = scratch.path / "unity", content = scratch.path;
    const fs::path textures = project / "Assets/Textures";
    CHECK(save_image(picture(10, 20, 30), textures / "albedo.png"));
    unity_asset(textures / "albedo.png", "a0000000000000000000000000000001");
    CHECK(save_image(picture(100, 0, 0, 200), textures / "metal.png")); // metallic R, smoothness A
    unity_asset(textures / "metal.png", "a0000000000000000000000000000002");
    CHECK(save_image(picture(0, 120, 0), textures / "occlusion.png")); // Unity's occlusion: G
    unity_asset(textures / "occlusion.png", "a0000000000000000000000000000003");
    CHECK(save_image(picture(128, 128, 255), textures / "normal.png"));
    unity_asset(textures / "normal.png", "a0000000000000000000000000000004");
    CHECK(save_image(picture(60, 0, 0, 100), textures / "mask.png")); // HDRP: R metal, G AO, A smoothness
    unity_asset(textures / "mask.png", "a0000000000000000000000000000005");
    fs::copy_file(fs::path(KIN_TEST_IMAGES) / "rgba_lzw_predictor.tif", textures / "tiled.tif");
    unity_asset(textures / "tiled.tif", "a0000000000000000000000000000006");
    write(project / "Assets/Shaders/Water.shadergraph", "{}");
    unity_asset(project / "Assets/Shaders/Water.shadergraph", "b0000000000000000000000000000001");
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};

    // URP Lit: tiling, the metallic map's alpha as smoothness, occlusion from G, emission, a double-sided cut-out.
    write(project / "Assets/Lit.mat",
          unity_mat("Brass", "{fileID: 4800000, guid: 933532a4fcc9baf4fa0491de14d08ed7, type: 3}",
                    tex("_BaseMap", "a0000000000000000000000000000001", "{x: 2, y: 3}", "{x: 0.5, y: 0}") +
                        tex("_MetallicGlossMap", "a0000000000000000000000000000002") +
                        tex("_OcclusionMap", "a0000000000000000000000000000003") +
                        tex("_BumpMap", "a0000000000000000000000000000004") +
                        "    - _EmissionMap:\n        m_Texture: {fileID: 0}\n        m_Scale: {x: 1, y: 1}\n"
                        "        m_Offset: {x: 0, y: 0}\n",
                    "    - _Smoothness: 0.5\n    - _Metallic: 0.9\n    - _SmoothnessTextureChannel: 0\n"
                    "    - _BumpScale: 0.8\n    - _OcclusionStrength: 0.7\n    - _Surface: 0\n    - _AlphaClip: 1\n"
                    "    - _Cutoff: 0.4\n    - _Cull: 0\n    - _WorkflowMode: 1\n",
                    "    - _BaseColor: {r: 1, g: 0.5, b: 0.25, a: 1}\n    - _EmissionColor: {r: 2, g: 1, b: 0, a: 1}\n",
                    "_EMISSION _METALLICSPECGLOSSMAP _NORMALMAP"));
    const auto lit = import_unity_material(project / "Assets/Lit.mat", options);
    if (!lit) {
        for (const auto& d : lit.diagnostics)
            std::cerr << d << '\n';
        CHECK(false);
    }
    const auto& p = lit->asset.base.material;
    CHECK(lit->name == "Brass" && lit->notes.empty());
    CHECK(p.color->r == 255 && p.color->g == 128 && p.color->b == 64);
    CHECK(p.texture->asset == fs::path("unity/Assets/Textures/albedo.png"));
    CHECK(*p.uv_scale == (Vec2f{2, 3}) && *p.uv_offset == (Vec2f{0.5f, 0}));
    CHECK(*p.metallic == 1.0f && *p.roughness == 1.0f); // both in the map
    const Image mr = load_image(content / p.metallic_roughness->asset);
    for (int i = 0; i < 8; ++i) {
        const float smooth = (200 / 255.0f) * 0.5f;
        CHECK(std::abs(int(mr.rgba[i * 4 + 1]) - int(std::lround((1.0f - smooth) * 255))) <= 1);
        CHECK(mr.rgba[i * 4 + 2] == 100 + i);
    }
    const Image ao = load_image(content / p.occlusion->asset);
    CHECK(ao.rgba[3 * 4] == 123 && std::abs(*p.occlusion_strength - 0.7f) < 1e-6f);
    CHECK(std::abs(*p.normal_scale - 0.8f) < 1e-6f && p.normal->asset == fs::path("unity/Assets/Textures/normal.png"));
    CHECK(*p.blend == Blend3D::Mask && std::abs(*p.alpha_cutoff - 0.4f) < 1e-6f && *p.double_sided);
    CHECK(*p.emissive == 1.0f && std::abs(p.emission_color->r - 4.9538f) < 0.01f && p.emission_color->b == 0.0f);

    // Standard (built-in), fade: blended; no map: roughness 1 - glossiness.
    write(project / "Assets/Standard.mat",
          unity_mat("Glass", "{fileID: 46, guid: 0000000000000000f000000000000000, type: 0}",
                    tex("_MainTex", "a0000000000000000000000000000001"),
                    "    - _Mode: 2\n    - _Glossiness: 0.8\n    - _Metallic: 0.3\n",
                    "    - _Color: {r: 1, g: 1, b: 1, a: 0.5}\n"));
    const auto standard = import_unity_material(project / "Assets/Standard.mat", options);
    CHECK(standard.ok());
    const auto& q = standard->asset.base.material;
    CHECK(*q.blend == Blend3D::Alpha && std::abs(*q.roughness - 0.2f) < 1e-6f && std::abs(*q.metallic - 0.3f) < 1e-6f);
    CHECK(q.color->a == 128 && q.metallic_roughness->asset.empty());

    // HDRP Lit: the mask map remapped; an additive transparent surface.
    write(project / "Assets/Hdrp.mat",
          unity_mat("Panel", "{fileID: 4800000, guid: 6e4ae4064600d784cac1e41a9e6f2e59, type: 3}",
                    tex("_BaseColorMap", "a0000000000000000000000000000001") +
                        tex("_MaskMap", "a0000000000000000000000000000005"),
                    "    - _SmoothnessRemapMin: 0.2\n    - _SmoothnessRemapMax: 0.8\n    - _SurfaceType: 1\n"
                    "    - _BlendMode: 1\n    - _DoubleSidedEnable: 1\n",
                    "    - _BaseColor: {r: 1, g: 1, b: 1, a: 1}\n    - _EmissiveColor: {r: 0, g: 0, b: 0, a: 1}\n"));
    const auto hdrp = import_unity_material(project / "Assets/Hdrp.mat", options);
    CHECK(hdrp.ok());
    const auto& h = hdrp->asset.base.material;
    CHECK(*h.blend == Blend3D::Additive && *h.double_sided && *h.emissive == 0.0f);
    const Image mask = load_image(content / h.metallic_roughness->asset);
    CHECK(std::abs(int(mask.rgba[1]) - int(std::lround((1.0f - (0.2f + 0.6f * 100 / 255.0f)) * 255))) <= 1);
    CHECK(mask.rgba[2] == 60 && h.occlusion && !h.occlusion->asset.empty());

    // A Shader Graph's material, a TIFF base map (decoded into a PNG), a texture whose file is gone.
    write(project / "Assets/Water.mat",
          unity_mat("Water", "{fileID: -6465566751694194690, guid: b0000000000000000000000000000001, type: 3}",
                    tex("_BaseMap", "a0000000000000000000000000000006") +
                        tex("_BumpMap", "c0000000000000000000000000000009"),
                    "    - _Smoothness: 0.9\n", "    - _BaseColor: {r: 1, g: 1, b: 1, a: 1}\n", "BOOLEAN_ABC_ON"));
    const auto water = import_unity_material(project / "Assets/Water.mat", options);
    CHECK(water.ok() && has_note(*water, "a Shader Graph (Water.shadergraph)") && has_note(*water, "_BumpMap"));
    CHECK(!has_note(*water, "keyword")); // a graph's keywords are its own
    const Image tiled = load_image(content / water->asset.base.material.texture->asset);
    CHECK(tiled.size == (Vec2i{5, 3}) && tiled.rgba[(2 * 5 + 4) * 4] == 200 && tiled.rgba[(2 * 5 + 4) * 4 + 3] == 208);

    write(project / "Assets/NotOne.mat", "%YAML 1.1\n--- !u!28 &1\nTexture2D:\n  m_Name: x\n");
    CHECK(!import_unity_material(project / "Assets/NotOne.mat", options).ok());
}

// Godot's subsurface scattering: kin's, its widest radius the strength times the project's scale (0.1 here), skin's
// colours in skin mode, grey's else; transmittance as kin's light through thin parts; without either, none.
void godot_subsurface() {
    Scratch scratch;
    const fs::path project = scratch.path / "game", content = scratch.path;
    write(project / "project.godot",
          "[rendering]\nenvironment/subsurface_scattering/subsurface_scattering_scale=0.1\n");
    const auto import = [&](const char* name, const std::string& body) {
        write(project / (std::string(name) + ".tres"),
              "[gd_resource type=\"StandardMaterial3D\" format=3]\n[resource]\n" + body);
        auto m = import_godot_material(project / (std::string(name) + ".tres"),
                                       {.project = project, .content = content, .out = content / "kin"});
        CHECK(m.ok());
        return m;
    };
    const auto skin =
        import("skin", "subsurf_scatter_enabled = true\nsubsurf_scatter_strength = 0.5\n"
                       "subsurf_scatter_skin_mode = true\nsubsurf_scatter_transmittance_enabled = true\n");
    const auto& p = skin->asset.base.material;
    const LinearRgb s = subsurface_radius3d(SubsurfacePreset3D::Skin);
    CHECK(p.subsurface && *p.subsurface == 1.0f && *p.subsurface_transmission);
    CHECK(std::abs(p.subsurface_radius->r - 0.05f) < 1e-7f &&
          std::abs(p.subsurface_radius->b - 0.05f * s.b / s.r) < 1e-7f);
    CHECK(!has_note(*skin, "not shown") && has_note(*skin, "subsurface scattering: Godot's blur"));
    const auto wax = import("wax", "subsurf_scatter_enabled = true\nsubsurf_scatter_strength = 0.2\n");
    const auto& q = wax->asset.base.material;
    CHECK(std::abs(q.subsurface_radius->g - 0.02f) < 1e-7f && !*q.subsurface_transmission);
    const auto off = import("off", "subsurf_scatter_strength = 0.5\n");
    CHECK(!off->asset.base.material.subsurface);
}

// HDRP's subsurface scattering: Material Type Subsurface Scattering (_MaterialID 0) as kin's scattering, its Subsurface
// Mask the share, its diffusion profile (found by the GUID _DiffusionProfileAsset keeps as four floats' bits) the
// radius (scattering distance x multiplier, millimetres, over the world scale's metres a unit) and the thickness
// (remapped, millimetres); transmission on. Without the profile: kin's skin, noted. A Standard material: none.
void unity_hdrp_subsurface() {
    Scratch scratch;
    const fs::path project = scratch.path / "unity", content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    write(project / "Assets/Skin.asset",
          "%YAML 1.1\n--- !u!114 &11400000\nMonoBehaviour:\n  m_Name: Skin\n  m_Version: 1\n  profile:\n"
          "    name: Skin\n    scatteringDistance: {r: 0.75, g: 0.3, b: 0.2, a: 1}\n"
          "    scatteringDistanceMultiplier: 2\n    transmissionMode: 0\n    thicknessRemap: {x: 1, y: 9}\n"
          "    worldScale: 0.5\n    ior: 1.4\n");
    // The GUID's 16 bytes as the floats 1, 2, 3, 4 (little-endian), as HDRP writes them.
    unity_asset(project / "Assets/Skin.asset", "0000803f000000400000404000008040");
    const auto import = [&](const char* name, const char* id, bool profiled) {
        write(project / "Assets" / (std::string(name) + ".mat"),
              unity_mat(name, "{fileID: 4800000, guid: 6e4ae4064600d784cac1e41a9e6f2e59, type: 3}", "",
                        std::string("    - _MaterialID: ") + id +
                            "\n    - _SubsurfaceMask: 0.8\n    - _Thickness: 0.5\n    - _TransmissionEnable: 1\n",
                        std::string("    - _BaseColor: {r: 1, g: 1, b: 1, a: 1}\n") +
                            (profiled ? "    - _DiffusionProfileAsset: {r: 1, g: 2, b: 3, a: 4}\n" : ""),
                        "_MATERIAL_FEATURE_SUBSURFACE_SCATTERING _MATERIAL_FEATURE_TRANSMISSION"));
        auto m = import_unity_material(project / "Assets" / (std::string(name) + ".mat"), options);
        CHECK(m.ok());
        return m;
    };
    const auto skin = import("Skin", "0", true);
    const auto& p = skin->asset.base.material;
    CHECK(p.subsurface && std::abs(*p.subsurface - 0.8f) < 1e-6f && *p.subsurface_transmission);
    CHECK(p.subsurface_radius && std::abs(p.subsurface_radius->r - 0.003f) < 1e-7f &&
          std::abs(p.subsurface_radius->g - 0.0012f) < 1e-7f && std::abs(p.subsurface_radius->b - 0.0008f) < 1e-7f);
    CHECK(p.subsurface_thickness && std::abs(*p.subsurface_thickness - 0.01f) < 1e-7f); // (1 + 0.5 x 8) mm / 500
    CHECK(!has_note(*skin, "keyword") && !has_note(*skin, "diffusion profile"));
    const auto lost = import("Lost", "0", false);
    CHECK(*lost->asset.base.material.subsurface_radius == subsurface_radius3d(SubsurfacePreset3D::Skin));
    CHECK(has_note(*lost, "no diffusion profile"));
    write(project / "Assets/Plain.mat",
          unity_mat("Plain", "{fileID: 4800000, guid: 6e4ae4064600d784cac1e41a9e6f2e59, type: 3}", "",
                    "    - _MaterialID: 1\n", "    - _BaseColor: {r: 1, g: 1, b: 1, a: 1}\n"));
    const auto plain = import_unity_material(project / "Assets/Plain.mat", options);
    CHECK(plain.ok() && !plain->asset.base.material.subsurface);
}

// TIFF (made by PIL: LZW with the horizontal predictor, Deflate, PackBits, uncompressed, 16-bit grey) and PSD (made
// here) as 8-bit RGBA.
extern "C" {
unsigned char* kin_zlib_deflate(const unsigned char* bytes, int size, int* out_size);
void kin_deflate_free(void* bytes);
}

namespace {
// An OpenEXR file (scanlines, HALF channels B, G, R) of `value(x, y, channel)`: uncompressed, or ZIP (16 lines a
// block: the bytes split in halves, the byte predictor, zlib).
std::vector<u8> exr_file(int w, int h, bool zip, const std::function<float(int, int, int)>& value) {
    std::vector<u8> out;
    const auto put = [&](const void* p, size_t n) {
        out.insert(out.end(), static_cast<const u8*>(p), static_cast<const u8*>(p) + n);
    };
    const auto i32v = [&](i32 v) { put(&v, 4); };
    const auto text = [&](const std::string& t) { put(t.c_str(), t.size() + 1); };
    const auto half = [](float f) { // (exact for the test's values)
        u32 b;
        std::memcpy(&b, &f, 4);
        const u32 sign = (b >> 16) & 0x8000u;
        const i32 e = i32((b >> 23) & 255) - 127 + 15;
        if ((b & 0x7fffffffu) == 0)
            return u16(sign);
        return u16(sign | u32(e) << 10 | ((b >> 13) & 1023));
    };
    i32v(20000630);
    i32v(2);
    text("channels");
    text("chlist");
    i32v(3 * 18 + 1);
    for (const char* c : {"B", "G", "R"}) {
        text(c);
        i32v(1); // HALF
        const u8 linear[4] = {0, 0, 0, 0};
        put(linear, 4);
        i32v(1);
        i32v(1);
    }
    out.push_back(0);
    text("compression");
    text("compression");
    i32v(1);
    out.push_back(zip ? 3 : 0);
    text("dataWindow");
    text("box2i");
    i32v(16);
    for (const i32 v : {0, 0, w - 1, h - 1})
        i32v(v);
    out.push_back(0);
    const int lines = zip ? 16 : 1, blocks = (h + lines - 1) / lines;
    const size_t table = out.size();
    out.resize(out.size() + 8 * size_t(blocks));
    for (int k = 0; k < blocks; ++k) {
        const u64 at = out.size();
        std::memcpy(out.data() + table + 8 * size_t(k), &at, 8);
        std::vector<u8> raw;
        for (int y = k * lines; y < std::min(h, (k + 1) * lines); ++y)
            for (int c = 0; c < 3; ++c) // B, G, R: channel 2, 1, 0
                for (int x = 0; x < w; ++x) {
                    const u16 v = half(value(x, y, 2 - c));
                    raw.push_back(u8(v & 255));
                    raw.push_back(u8(v >> 8));
                }
        std::vector<u8> data = raw;
        if (zip) {
            std::vector<u8> split(raw.size());
            const size_t first = (raw.size() + 1) / 2;
            for (size_t i = 0; i < raw.size(); ++i)
                (i % 2 == 0 ? split[i / 2] : split[first + i / 2]) = raw[i];
            for (size_t i = split.size() - 1; i > 0; --i)
                split[i] = u8(split[i] - split[i - 1] + 128);
            int size = 0;
            unsigned char* z = kin_zlib_deflate(split.data(), int(split.size()), &size);
            data.assign(z, z + size);
            kin_deflate_free(z);
        }
        i32v(k * lines);
        i32v(i32(data.size()));
        put(data.data(), data.size());
    }
    return out;
}
} // namespace

void pictures() {
    const fs::path dir = KIN_TEST_IMAGES;
    for (const char* name : {"rgba_lzw_predictor.tif", "rgba_deflate.tif", "rgba_packbits.tif", "rgb_raw.tif"}) {
        std::ifstream in(dir / name, std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        std::string why;
        const auto image =
            material_import::decode_extra_image({reinterpret_cast<const u8*>(bytes.data()), bytes.size()}, &why);
        if (!image) {
            std::cerr << name << ": " << why << '\n';
            CHECK(false);
        }
        CHECK(image->size == (Vec2i{5, 3}));
        const bool alpha = std::string_view(name).rfind("rgba", 0) == 0;
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 5; ++x) {
                const u8* p = &image->rgba[(y * 5 + x) * 4];
                CHECK(p[0] == x * 50 && p[1] == y * 100 && p[2] == 255 - x * 40 &&
                      p[3] == (alpha ? 128 + y * 40 : 255));
            }
    }
    // OpenEXR: half floats, uncompressed or ZIP; channels past 0 to 1 fitted into 8 bits, their range said.
    for (const bool zip : {false, true}) {
        const auto value = [](int x, int y, int c) {
            return c == 0 ? float(x) - 2.0f : c == 1 ? 0.25f * float(y) : 0.5f;
        };
        const auto bytes = exr_file(5, 20, zip, value);
        std::string why;
        material_import::ImageRange range;
        const auto image = material_import::decode_extra_image(bytes, &why, &range);
        if (!image)
            std::cerr << "exr: " << why << '\n';
        CHECK(image && image->size == (Vec2i{5, 20}));
        CHECK(range.bias[0] == -2.0f && range.scale[0] == 4.0f && range.bias[1] == 0.0f && range.scale[1] == 4.75f &&
              range.bias[2] == 0.0f && range.scale[2] == 1.0f && range.scale[3] == 1.0f);
        for (int y = 0; y < 20; ++y)
            for (int x = 0; x < 5; ++x) {
                const u8* p = &image->rgba[size_t(y * 5 + x) * 4];
                for (int c = 0; c < 3; ++c)
                    CHECK(std::abs(range.bias[size_t(c)] + range.scale[size_t(c)] * p[c] / 255.0f - value(x, y, c)) <
                          range.scale[size_t(c)] / 255.0f);
                CHECK(p[3] == 255);
            }
    }
    // A block whose offset wraps around is past the end, whatever its low bits say.
    {
        auto bytes = exr_file(5, 1, false, [](int, int, int) { return 0.5f; });
        const u64 wrapping = ~u64{0} - 3;
        const size_t table = bytes.size() - (8 + 5 * 3 * 2) - 8; // before the one block: its header and 5 x 3 halves
        std::memcpy(bytes.data() + table, &wrapping, 8);
        std::string why;
        CHECK(!material_import::decode_extra_image(bytes, &why) && why.find("past the end") != std::string::npos);
    }
    {
        std::ifstream in(dir / "grey16_lzw.tif", std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        const auto image =
            material_import::decode_extra_image({reinterpret_cast<const u8*>(bytes.data()), bytes.size()});
        CHECK(image && image->size == (Vec2i{5, 3}));
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 5; ++x) {
                const int want = int(std::lround((x * 13000 + y * 700) / 65535.0 * 255));
                CHECK(std::abs(int(image->rgba[(y * 5 + x) * 4]) - want) <= 1);
            }
    }
    // Radiance HDR: a new run-length coded scanline (each component apart: dumps and runs) and an old one (a texel,
    // then 1, 1, 1, n: it n times more); its colour fitted into 8 bits by its logarithm, the range said.
    {
        std::string hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 8\n";
        hdr += {2, 2, 0, 8};
        hdr += char(8); // R: a dump of 8
        for (int x = 0; x < 8; ++x)
            hdr += char(16 * x + 8);
        hdr += {char(128 + 8), char(64)};                      // G: a run of 8
        hdr += {char(128 + 4), char(32), char(4), 0, 0, 0, 0}; // B: a run of 4, a dump of 4
        hdr += {char(128 + 8), char(130)};                     // E: 2^(130 - 136) x (m + 0.5)
        hdr += {char(100), char(50), char(25), char(129), 1, 1, 1, 7};
        std::string why;
        material_import::ImageRange range;
        const auto image =
            material_import::decode_extra_image({reinterpret_cast<const u8*>(hdr.data()), hdr.size()}, &why, &range);
        if (!image)
            std::cerr << "hdr: " << why << '\n';
        CHECK(image && image->size == (Vec2i{8, 2}));
        const auto value = [&](int x, int y, int c) {
            static const int top[3] = {0, 64, 32}, bottom[3] = {100, 50, 25};
            const int m = y ? bottom[c] : c == 0 ? 16 * x + 8 : c == 2 && x >= 4 ? 0 : top[c];
            return (m + 0.5f) / (y ? 128.0f : 64.0f);
        };
        CHECK(range.log && std::abs(std::exp2(range.bias[0]) - 8.5f / 64.0f) < 1e-4f && range.bias[3] == 0.0f &&
              range.scale[3] == 1.0f);
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 8; ++x) {
                const u8* p = &image->rgba[size_t(y * 8 + x) * 4];
                for (int c = 0; c < 3; ++c) {
                    const f32 read = std::exp2(range.bias[size_t(c)] + range.scale[size_t(c)] * p[c] / 255.0f);
                    CHECK(std::abs(std::log2(read / value(x, y, c))) <= range.scale[size_t(c)] / 510.0f + 1e-4f);
                }
                CHECK(p[3] == 255);
            }
        CHECK(!material_import::decode_extra_image({reinterpret_cast<const u8*>(hdr.data()), hdr.size() - 3}));
    }
    // Unreal's colour adjustments, in linear colour: red's value halved (sRGB 188), its saturation 0 (grey); a legacy
    // gamma's texel as sRGB's (32: 0.125^2.2 linear, sRGB 26); a data texture's in its values; alpha remapped.
    {
        Image red{Vec2i{1, 1}, {255, 0, 0, 255}};
        material_import::ImageAdjust half;
        half.brightness = 0.5f;
        material_import::adjust_image(red, half);
        CHECK(red.rgba[0] == 188 && red.rgba[1] == 0 && red.rgba[2] == 0 && red.rgba[3] == 255);
        material_import::ImageAdjust grey;
        grey.saturation = 0;
        grey.min_alpha = 0.5f;
        material_import::adjust_image(red, grey);
        CHECK(red.rgba[0] == 188 && red.rgba[1] == 188 && red.rgba[2] == 188 && red.rgba[3] == 255);
        Image legacy{Vec2i{1, 1}, {32, 32, 32, 0}};
        material_import::ImageAdjust gamma;
        gamma.legacy_gamma = true;
        CHECK(!gamma.identity());
        material_import::adjust_image(legacy, gamma);
        CHECK(std::abs(int(legacy.rgba[0]) - 26) <= 1 && legacy.rgba[3] == 0);
        Image data{Vec2i{1, 1}, {100, 50, 25, 255}};
        material_import::ImageAdjust linear;
        linear.srgb = false;
        linear.brightness = 0.5f;
        material_import::adjust_image(data, linear);
        CHECK(data.rgba[0] == 50 && data.rgba[1] == 25 && std::abs(int(data.rgba[2]) - 13) <= 1);
        material_import::ImageAdjust alpha;
        alpha.min_alpha = 0.5f;
        Image clear{Vec2i{1, 1}, {0, 0, 0, 0}};
        material_import::adjust_image(clear, alpha);
        CHECK(clear.rgba[3] == 128);
    }
    // A PSD of 2 x 2, RGB, raw: its composited picture.
    std::string psd = "8BPS";
    const auto u16be = [&](int v) { psd += char(v >> 8), psd += char(v & 255); };
    const auto u32be = [&](int v) { u16be(v >> 16), u16be(v & 0xffff); };
    u16be(1), psd += std::string(6, '\0'), u16be(3), u32be(2), u32be(2), u16be(8), u16be(3);
    u32be(0), u32be(0), u32be(0), u16be(0); // no colour data, resources, layers; raw
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < 4; ++i)
            psd += char(c * 80 + i * 10);
    const auto image = material_import::decode_extra_image({reinterpret_cast<const u8*>(psd.data()), psd.size()});
    CHECK(image && image->size == (Vec2i{2, 2}) && image->rgba[3 * 4 + 1] == 110 && image->rgba[3 * 4 + 3] == 255);
    CHECK(!material_import::decode_extra_image({reinterpret_cast<const u8*>("garbage!"), 8}));
}

void unity_corpus() {
    const char* project = std::getenv("KIN_TEST_UNITY_PROJECT");
    if (!project)
        return;
    int count = 0, failed = 0;
    for (const auto& entry : fs::recursive_directory_iterator(fs::path(project) / "Assets")) {
        if (entry.path().extension() != ".mat")
            continue;
        ++count;
        const auto r = import_unity_graph(
            entry.path(), {.project = project, .content = project, .out = fs::path(project) / "kin", .write = false});
        if (!r) {
            ++failed;
            std::cerr << r.diagnostics.front() << '\n';
        }
    }
    std::cout << "unity corpus: " << count - failed << " of " << count << " imported\n";
    CHECK(count > 0 && failed == 0);
}

// Source engines' parameter names as graph parameters' (Unreal allows spaces; built-in inputs and node ids are taken).
void safe_names() {
    material_import::GraphBuilder b;
    CHECK(b.safe_name("Albedo Controls") == "Albedo_Controls" && b.safe_name("uv") == "p_uv" &&
          b.safe_name("n3") == "p_n3" && b.safe_name("3D Tiling") == "p_3D_Tiling" && b.safe_name("name") == "name");
    b.params.push_back({"Tile_U", "float", {}, "", false, "Tile U"});
    CHECK(b.safe_name("Tile U") == "Tile_U" && b.safe_name("Tile_U") == "Tile_U_2");
}

// Unreal's materials as unreal_export.py exports them (tests/fixtures/unreal: what unreal_probe.py made in Unreal 5.8):
// a tinted, tiled base map with an ORM map and a DirectX normal map, and an instance changing the tint; one minus a
// gloss map as roughness; a two-sided cut-out by the base map's alpha; additive glow; unlit; an unreadable Lerp.
void unreal_materials() {
    Scratch scratch;
    const fs::path project = KIN_TEST_UNREAL, content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto load = [&](const char* name) {
        auto r = import_unreal_material(project / "Probe" / (std::string(name) + ".json"), options);
        if (!r) {
            for (const auto& d : r.diagnostics)
                std::cerr << d << '\n';
            CHECK(false);
        }
        return std::move(*r);
    };
    const auto orm = load("M_ORM");
    const auto& p = orm.asset.base.material;
    CHECK(orm.notes.empty());
    CHECK(p.color->r == 255 && p.color->g == 188 && p.color->b == 137); // the linear tint (1, 0.5, 0.25), as sRGB
    CHECK(*p.uv_scale == (Vec2f{2, 3}) && *p.metallic == 1.0f && *p.roughness == 1.0f);
    CHECK(p.metallic_roughness->asset == p.occlusion->asset && !p.metallic_roughness->asset.empty()); // the ORM map
    const Image source = load_image(project / "textures/Game/Probe/Textures/T_NormalDX.png");
    const Image normal = load_image(content / p.normal->asset);
    for (size_t i = 0; i < 16; ++i) // DirectX's green flipped
        CHECK(normal.rgba[i * 4 + 1] == 255 - source.rgba[i * 4 + 1] && normal.rgba[i * 4] == source.rgba[i * 4]);
    CHECK(load("MI_ORM_Green").asset.base.material.color->g == 255);

    const auto gloss = load("M_Gloss");
    const auto& g = gloss.asset.base.material;
    CHECK(std::abs(*g.metallic - 0.8f) < 1e-6f && *g.roughness == 1.0f && g.color->r == 124);
    const Image packed = load_image(content / g.metallic_roughness->asset);
    for (int x = 0; x < 4; ++x)
        CHECK(std::abs(int(packed.rgba[x * 4 + 1]) - (255 - 64 * x)) <= 1); // one minus the gloss map's alpha

    const auto cut = load("M_Cutout").asset.base.material;
    CHECK(*cut.blend == Blend3D::Mask && *cut.double_sided && std::abs(*cut.alpha_cutoff - 0.4f) < 1e-6f &&
          !cut.texture->asset.empty());
    const auto glow = load("M_Glow").asset.base.material;
    CHECK(*glow.blend == Blend3D::Additive && *glow.emissive == 1.0f && glow.emission_color->r == 5.0f &&
          glow.emission_color->g == 2.5f && glow.color->r == 0);
    const auto unlit = load("M_Unlit").asset.base.material;
    CHECK(*unlit.unlit && !unlit.texture->asset.empty());
    // A Lerp by a constant (a parameter's 0.5) of a map and a constant: (1 - a) map + a b, exactly; the offset (a b)
    // is said, as an offset to any base map.
    const auto lerp = load("M_Lerp");
    const auto& l = lerp.asset.base.material;
    CHECK(!l.texture->asset.empty() && l.color->r == 188 && has_note(lerp, "base colour: an offset added"));
    write(content / "bad.json", "{\"schema\": \"something else\"}");
    CHECK(!import_unreal_material(content / "bad.json", options).ok());
}

// Tier 2: Unreal's graphs (tests/fixtures/unreal's M_GraphMix, made by unreal_probe.py) as kin material graphs: a
// panned, tiled map lerped to a tint by a fresnel (by the material's normal, Unreal's Pixel Normal), times the vertex
// colour; one minus a clamped power of an ORM map's G; the world position's XY (in Unreal's axes) and a sine of time
// appended; a DirectX normal map flattened half way. An instance names the same graph with its own tint; a Custom node
// is noted and its output left to the Tier 1 import.
void unreal_graphs() {
    Scratch scratch;
    const fs::path project = KIN_TEST_UNREAL, content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto mix = import_unreal_graph(project / "Probe/M_GraphMix.json", options);
    if (!mix) {
        for (const auto& d : mix.diagnostics)
            std::cerr << d << '\n';
        CHECK(false);
    }
    CHECK(!mix->graph.empty() && fs::exists(mix->graph) && mix->graph.filename() == "M_GraphMix.kingraph");
    CHECK(mix->asset.base.material.graph == fs::path("kin/M_GraphMix.kingraph"));
    // Its TextureCoordinate tiles in the graph only (Tier 1 had made it the material's UV transform).
    CHECK(mix->asset.base.material.uv_scale == Vec2f(1, 1) && mix->asset.base.material.uv_offset == Vec2f(0, 0));
    std::ifstream in(mix->graph);
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    in.close();
    const auto g = compile_material_graph3d(text);
    for (const auto& e : g.errors)
        std::cerr << e.node << ": " << e.message << '\n';
    CHECK(g.ok() && g.parameters.size() == 4);
    const auto& s = g.surface;
    for (const char* expected :
         {"vec2(0.100000001, 0.0) * vec2(frame.time.x)", "(kin_uv() * vec2(4.0, 4.0))",
          "pow(1.0 - clamp(dot(normalize(n_n4), kin_view()), 0.0, 1.0), 3.0)", "clamp(", "0.100000001, 0.899999976)",
          "((kin_position()).xzy * vec3(100.0))", "* 6.28318531", "kin_graph_unpack_normal(", "* vec3(1.0, -1.0, 1.0)",
          "kin_graph_tangent_to_world(", "* (vColor).xyz)",
          "s.emission = ", "s.normal = ", "s.roughness = ", "s.base_color = "})
        if (!contains_text(s, expected)) {
            std::cerr << "missing: " << expected << '\n' << s << '\n';
            CHECK(false);
        }
    CHECK(has_note(*mix, "World Position") && !has_note(*mix, "BaseColor"));
    const auto& params = mix->asset.base.material.params;
    CHECK(graph_maps_repeat(mix->asset.base.material));
    CHECK(params.contains("Albedo") && params.at("Albedo").texture && params.contains("Tint") &&
          params.at("Tint").value[0] == 0.9f);
    const auto blue = import_unreal_graph(project / "Probe/MI_GraphMix_Blue.json", options);
    CHECK(blue && blue->graph == mix->graph && blue->asset.base.material.params.at("Tint").value[2] == 0.9f &&
          std::abs(blue->asset.base.material.params.at("Tint").value[0] - 0.1f) < 1e-6f);
    // A Custom node of one expression read as GLSL (`return float3(1, 0, 0);`), said.
    const auto custom = import_unreal_graph(project / "Probe/M_Custom.json", options);
    CHECK(custom && has_note(*custom, "MaterialExpressionCustom_0: a Custom node's HLSL read as GLSL") &&
          !has_note(*custom, "BaseColor:"));
    // A material function inlined (MF_Tint: Color x Amount, Amount left to its preview value 0.5) behind a static
    // switch that is off; an instance that turns it on gets a graph of its own (green), not its parent's.
    const auto surface_of = [](const fs::path& graph) {
        std::ifstream file(graph);
        const auto compiled = compile_material_graph3d(
            std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}});
        for (const auto& e : compiled.errors)
            std::cerr << e.node << ": " << e.message << '\n';
        CHECK(compiled.ok());
        return compiled.surface;
    };
    const auto function = import_unreal_graph(project / "Probe/M_Function.json", options);
    CHECK(function && function->graph.filename() == "M_Function.kingraph" && function->notes.empty());
    const std::string tinted = surface_of(function->graph);
    CHECK(contains_text(tinted, "((p_Tint).xyz * vec3(0.5))") && !contains_text(tinted, "vec3(0.0, 1.0, 0.0)"));
    const auto on = import_unreal_graph(project / "Probe/MI_Function_On.json", options);
    CHECK(on && on->graph.filename() == "M_Function__Green_on.kingraph" && on->notes.empty() &&
          on->asset.base.material.graph == fs::path("kin/M_Function__Green_on.kingraph"));
    CHECK(contains_text(surface_of(on->graph), "s.base_color = max(vec3(0.0, 1.0, 0.0)"));
    CHECK(surface_of(function->graph) == tinted); // (the instance left its parent's graph alone)
    // Every Tier 1 fixture imports as a graph too.
    for (const char* name : {"M_ORM", "M_Gloss", "M_Cutout", "M_Glow", "M_Unlit", "M_Lerp", "MI_ORM_Green"}) {
        const auto r = import_unreal_graph(project / "Probe" / (std::string(name) + ".json"), options);
        if (!r)
            std::cerr << name << ": " << r.diagnostics.front() << '\n';
        CHECK(r.ok() && !r->graph.empty());
    }
}

// A Unity Shader Graph (tests/fixtures/unity: tools/import_material/make_unity_fixture.py) with a sub-graph: properties
// by reference name, tiling, a dynamic slot's default cut to its connected input's width, a mask map through the
// sub-graph, a normal map, a keyword's branches, a Custom Function and a vertex block left out; the URP target's
// cut-out.
void unity_graphs() {
    Scratch scratch;
    const fs::path project = scratch.path / "unity", content = scratch.path;
    fs::copy(fs::path(KIN_TEST_UNITY), project, fs::copy_options::recursive);
    const fs::path textures = project / "Assets/Textures";
    const auto texture = [&](const char* name, const Image& image, const char* guid, bool srgb) {
        CHECK(save_image(image, textures / name));
        write(textures / (std::string(name) + ".meta"),
              std::string("fileFormatVersion: 2\nguid: ") + guid +
                  "\nTextureImporter:\n  mipmaps:\n    sRGBTexture: " + (srgb ? "1" : "0") + "\n");
    };
    texture("albedo.png", picture(10, 20, 30), "a0000000000000000000000000000001", true);
    texture("albedo2.png", picture(200, 20, 30), "a0000000000000000000000000000002", true);
    texture("normal.png", picture(128, 128, 255), "a0000000000000000000000000000004", false);
    texture("mask.png", picture(60, 0, 0, 100), "a0000000000000000000000000000005", false);
    const std::string shader = "{fileID: -6465566751694194690, guid: c0000000000000000000000000000002, type: 3}";
    write(project / "Assets/Glowing.mat",
          unity_mat("Glowing", shader, tex("_BaseMap", "a0000000000000000000000000000002"), "    - _Smoothness: 0.6\n",
                    "    - _BaseColor: {r: 1, g: 0.5, b: 0, a: 1}\n", "_GLOW"));
    write(project / "Assets/Plain.mat", unity_mat("Plain", shader, "", "", ""));
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto glowing = import_unity_graph(project / "Assets/Glowing.mat", options);
    if (!glowing) {
        for (const auto& d : glowing.diagnostics)
            std::cerr << d << '\n';
        CHECK(false);
        return;
    }
    CHECK(glowing->graph.filename() == "Lit__GLOW.kingraph" && fs::exists(glowing->graph));
    const auto& p = glowing->asset.base.material;
    CHECK(p.graph == fs::path("kin/Lit__GLOW.kingraph"));
    std::ifstream in(glowing->graph);
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    in.close();
    const auto g = compile_material_graph3d(text);
    for (const auto& e : g.errors)
        std::cerr << e.node << ": " << e.message << '\n';
    CHECK(g.ok());
    for (const char* expected :
         {"\"b\": [2, 3]", "\"b\": [0.5, 0]",                              // tiling and offset
          "\"a\": \"_Smoothness\", \"b\": 0.25",                           // the dynamic default cut to a float
          "\"type\": \"unpack_normal\"", "\"type\": \"tangent_to_world\"", //
          "{\"name\": \"Texture2D_8E1D2A\", \"type\": \"texture\", \"slot\": \"metallic_roughness\", \"color_space\": "
          "\"linear\"",
          "{\"name\": \"_NormalMap\", \"type\": \"texture\", \"slot\": \"normal\", \"color_space\": \"linear\"",
          "{\"name\": \"_BaseMap\", \"type\": \"texture\", \"slot\": \"base\", \"color_space\": \"srgb\"",
          "\"type\": \"sin\", \"inputs\": {\"x\": \"time\"}"}) // the keyword's On branch: sine time
        if (!contains_text(text, expected)) {
            std::cerr << "missing: " << expected << '\n' << text << '\n';
            CHECK(false);
        }
    // The sub-graph's one minus of the mask's red as metallic.
    CHECK(contains_text(text, "\"type\": \"one_minus\", \"inputs\": {\"x\": \"n") && contains_text(text, ".x\"}}"));
    CHECK(contains_text(text, "\"metallic\": \"n") && contains_text(text, "\"emission\": \"n"));
    CHECK(!contains_text(text, "\"occlusion\""));
    CHECK(has_note(*glowing, "Occlusion: Wobble (Custom Function): a CustomFunctionNode"));
    CHECK(has_note(*glowing, "Position: the vertex stage"));
    CHECK(p.blend == Blend3D::Mask && p.alpha_cutoff && std::abs(*p.alpha_cutoff - 0.4f) < 1e-6f &&
          p.double_sided == true && p.unlit == false);
    CHECK(p.params.at("_Smoothness").count == 1 && std::abs(p.params.at("_Smoothness").value[0] - 0.6f) < 1e-6f);
    CHECK(p.params.at("_BaseColor").value[0] == 1.0f && std::abs(p.params.at("_BaseColor").value[1] - 0.214f) < 1e-3f);
    CHECK(p.params.at("_BaseMap").texture && p.params.at("_BaseMap").texture->asset.filename() != "");
    CHECK(graph_maps_repeat(p));
    CHECK(p.params.at("Texture2D_8E1D2A").texture && p.params.at("_NormalMap").texture);
    // Without the keyword: its Off branch (0), another file.
    const auto plain = import_unity_graph(project / "Assets/Plain.mat", options);
    CHECK(plain && plain->graph.filename() == "Lit.kingraph");
    std::ifstream in2(plain->graph);
    const std::string text2{std::istreambuf_iterator<char>{in2}, std::istreambuf_iterator<char>{}};
    CHECK(!contains_text(text2, "\"type\": \"sin\"") && contains_text(text2, "\"emission\": [0, 0, 0]"));
    CHECK(!plain->asset.base.material.params.contains("_Smoothness"));
}

// Godot's visual shaders (tests/fixtures/godot_visual: what tools/import_material/godot_probe.gd made in Godot 4.7):
// a tinted, tiled texture parameter, metallic from its red, a roughness parameter, a fresnel glow, a panning normal
// map, occlusion from the time's sine; a second material of the same shader; an inline cut-out (unshaded, two
// sides); an Expression node.
void godot_graphs() {
    Scratch scratch;
    const fs::path project = KIN_TEST_GODOT_VISUAL, content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto read = [](const fs::path& file) {
        std::ifstream in(file);
        return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    };
    const auto mix = import_godot_graph(project / "M_VisualMix.tres", options);
    if (!mix) {
        for (const auto& d : mix.diagnostics)
            std::cerr << d << '\n';
        CHECK(false);
        return;
    }
    CHECK(mix->graph.filename() == "VS_Mix.kingraph" &&
          mix->asset.base.material.graph == fs::path("kin/VS_Mix.kingraph"));
    const std::string text = read(mix->graph);
    const auto g = compile_material_graph3d(text);
    for (const auto& e : g.errors)
        std::cerr << e.node << ": " << e.message << '\n';
    CHECK(g.ok() && g.parameters.size() == 4);
    for (const char* expected :
         {"\"type\": \"multiply\", \"inputs\": {\"a\": \"uv\", \"b\": [4, 4]}",             // the tiling
          "\"texture\": \"albedo_tex\"", "\"b\": \"tint\"", "\"a\": \"n1.x\", \"b\": 0.25", // tint, metallic
          "\"type\": \"fresnel\", \"inputs\": {\"power\": 3}", "[0, 0.5, 1]",               // the glow
          "\"a\": \"time\", \"b\": [0.100000001, 0]", "\"type\": \"unpack_normal\"",        // the panning map
          "\"type\": \"sin\", \"inputs\": {\"x\": \"time\"}", "\"roughness\": \"rough\"", "\"base_color\": \"n2.xyz\"",
          "{\"name\": \"texture_15\", \"type\": \"texture\", \"slot\": \"normal\""})
        if (!contains_text(text, expected)) {
            std::cerr << "missing: " << expected << '\n' << text << '\n';
            CHECK(false);
        }
    const auto& p = mix->asset.base.material;
    CHECK(p.blend == Blend3D::Opaque && p.double_sided == false && p.unlit == false && mix->notes.empty());
    CHECK(p.params.at("albedo_tex").texture && p.params.at("albedo_tex").texture->asset.filename() == "albedo.png");
    CHECK(graph_maps_repeat(p));
    CHECK(p.params.at("texture_15").texture); // the Texture node's own
    CHECK(p.params.at("tint").count == 4 && std::abs(p.params.at("tint").value[2] - srgb_to_linear(0.9f)) < 1e-5f);
    CHECK(!p.params.contains("rough")); // null in the material: the shader's default
    const auto plain = import_godot_graph(project / "M_VisualDefault.tres", options);
    CHECK(plain && plain->graph == mix->graph && !plain->asset.base.material.params.contains("tint"));
    const auto cut = import_godot_graph(project / "M_VisualCut.tres", options);
    CHECK(cut && cut->graph.filename() == "M_VisualCut.kingraph");
    const auto& c = cut->asset.base.material;
    CHECK(c.blend == Blend3D::Mask && c.alpha_cutoff && std::abs(*c.alpha_cutoff - 0.5f) < 1e-6f &&
          c.double_sided == true && c.unlit == true);
    CHECK(contains_text(read(cut->graph), "\"alpha\": \"n0.w\""));
    const auto expr = import_godot_graph(project / "M_VisualExpr.tres", options);
    CHECK(expr && has_note(*expr, "Expression 3: its expression as GLSL"));
    CHECK(contains_text(read(expr->graph), "\"glsl\": \"vec3(sin(t))\", \"result\": \"vec3\""));
    // A standard material through the same door; a text shader refused.
    write(content / "godot/Plain.tres", "[gd_resource type=\"StandardMaterial3D\" format=3]\n\n[resource]\n"
                                        "albedo_color = Color(1, 0, 0, 1)\n");
    const auto standard = import_godot_graph(
        content / "godot/Plain.tres", {.project = content / "godot", .content = content, .out = content / "kin"});
    CHECK(standard && standard->graph.empty());
    write(content / "godot/water.gdshader", "shader_type spatial;\n");
    write(content / "godot/Water.tres", "[gd_resource type=\"ShaderMaterial\" format=3]\n\n"
                                        "[ext_resource type=\"Shader\" path=\"res://water.gdshader\" id=\"1\"]\n\n"
                                        "[resource]\nshader = ExtResource(\"1\")\n");
    const auto water = import_godot_graph(content / "godot/Water.tres",
                                          {.project = content / "godot", .content = content, .out = content / "kin"});
    CHECK(!water && contains_text(water.diagnostics.front(), "a text shader (water.gdshader)"));
}

void godot_backlight() {
    Scratch scratch;
    const auto project = scratch.path / "project", out = scratch.path / "kin";
    MaterialImportOptions3D options{.project = project, .content = scratch.path, .out = out};
    const auto source = project / "leaf.tres";
    write(source, R"([gd_resource type="StandardMaterial3D" format=3]
[ext_resource type="Texture2D" path="res://leaf.png" id="1"]
[resource]
albedo_texture = ExtResource("1")
transparency = 2
backlight_enabled = true
backlight = Color(0.5, 0.25, 1, 0)
)");
    CHECK(save_image(picture(40, 100, 30), project / "leaf.png"));
    const auto leaf = import_godot_graph(source, options);
    CHECK(leaf && !has_note(*leaf, "backlight") && !leaf->graph.empty());
    const auto file = load_materials3d_asset(leaf->file);
    CHECK(file && file->base.material.graph == leaf->graph.lexically_relative(scratch.path));
    const auto& p = file->base.material;
    CHECK(p.blend == Blend3D::Mask && p.texture && p.texture->asset == "project/leaf.png");
    const auto g = compile_material_graph3d(material_import::read_file(leaf->graph));
    CHECK(g.ok() && g.parameters.size() == 1 && g.parameters[0].type == GraphType3D::Vec3);
    const auto& tint = p.params.at(g.parameters[0].name).value;
    CHECK(std::abs(tint[0] - 0.214041f) < 1e-5f && std::abs(tint[1] - 0.050876f) < 1e-5f && tint[2] == 1);
    CHECK(contains_text(g.surface, "s.backlight") && contains_text(g.surface, "s.base_color"));
    write(project / "red.tres", "[gd_resource type=\"StandardMaterial3D\" format=3]\n[resource]\n"
                                "backlight_enabled = true\nbacklight = Color(1, 0, 0, 1)\n");
    const auto red = import_godot_graph(project / "red.tres", options);
    CHECK(red && red->graph == leaf->graph);
    CHECK(red->asset.base.material.params.at(g.parameters[0].name).value[0] == 1);

    // A linear backlight map with the default black tint still transmits. The ORM map keeps its slot.
    write(project / "fabric.tres", R"([gd_resource type="ORMMaterial3D" format=3]
[ext_resource type="Texture2D" path="res://leaf.png" id="1"]
[ext_resource type="Texture2D" path="res://mask.png" id="2"]
[resource]
orm_texture = ExtResource("1")
backlight_enabled = true
backlight_texture = ExtResource("2")
)");
    CHECK(save_image(picture(0, 64, 32), project / "mask.png"));
    const auto fabric = import_godot_graph(project / "fabric.tres", options);
    CHECK(fabric && !fabric->graph.empty());
    const auto mapped = compile_material_graph3d(material_import::read_file(fabric->graph));
    CHECK(mapped.ok() && mapped.parameters.size() == 2);
    const auto& map = mapped.parameters[1];
    CHECK(map.type == GraphType3D::Texture && map.layered() && !map.srgb);
    const auto bound = load_materials3d_asset(fabric->file);
    CHECK(bound && bound->base.material.metallic_roughness &&
          bound->base.material.metallic_roughness->asset == "project/leaf.png");
    const auto& tex = bound->base.material.params.at(map.name).texture;
    CHECK(tex && tex->asset == "project/mask.png");

    // Port 18 is already linear. It takes the graph's Albedo, even when that replaces a white stock surface.
    write(project / "visual.tres", R"([gd_resource type="ShaderMaterial" format=3]
[sub_resource type="VisualShaderNodeVec3Constant" id="a"]
constant = Vector3(0.125, 0, 1)
[sub_resource type="VisualShaderNodeVec3Constant" id="b"]
constant = Vector3(0.75, 0.5, 0)
[sub_resource type="VisualShader" id="v"]
nodes/fragment/2/node = SubResource("a")
nodes/fragment/3/node = SubResource("b")
nodes/fragment/connections = PackedInt32Array(2, 0, 0, 0, 3, 0, 0, 18)
[resource]
shader = SubResource("v")
)");
    const auto visual = import_godot_graph(project / "visual.tres", options);
    CHECK(visual && !has_note(*visual, "Backlight"));
    const auto shader = compile_material_graph3d(material_import::read_file(visual->graph));
    CHECK(shader.ok() && contains_text(shader.surface, "s.backlight") && contains_text(shader.surface, "0.75"));

    options.write = false;
    for (const std::string settings : {"backlight_enabled = true", "backlight = Color(1, 0, 0, 1)",
                                       "shading_mode = 0\nbacklight_enabled = true\nbacklight = Color(1, 1, 1, 1)"}) {
        write(project / "off.tres",
              "[gd_resource type=\"StandardMaterial3D\" format=3]\n[resource]\n" + settings + "\n");
        const auto off = import_godot_graph(project / "off.tres", options);
        CHECK(off && off->graph.empty() && !off->asset.base.material.graph);
    }
}

void corpus() {
    const char* project = std::getenv("KIN_TEST_GODOT_PROJECT");
    if (!project)
        return;
    int count = 0, failed = 0;
    for (const auto& entry : fs::recursive_directory_iterator(project)) {
        if (entry.path().extension() != ".tres")
            continue;
        std::ifstream in(entry.path());
        std::string first;
        std::getline(in, first);
        in.close();
        if (first.find("StandardMaterial3D") == std::string::npos && first.find("ORMMaterial3D") == std::string::npos)
            continue;
        ++count;
        const auto r = import_godot_material(
            entry.path(), {.project = project, .content = project, .out = fs::path(project) / "kin", .write = false});
        if (!r) {
            ++failed;
            std::cerr << r.diagnostics.front() << '\n';
        }
    }
    std::cout << "corpus: " << count - failed << " of " << count << " imported\n";
    CHECK(count > 0 && failed == 0);
}

// Tier 2: what Unreal's graphs reach for beyond kin's own nodes, read as exactly as kin can: Bump Offset (the UVs moved
// along the view in the UVs' frame), Transforms (tangent, world, view), an If, masks of constants, a collection
// parameter's default; and approximated, each said: Depth Fade (its opacity), Scene Depth (nothing behind), a cube map
// (the environment), the object's position (the origin). A scalar's G is the scalar (as Unreal masks one). No output
// falls back; with glslc, every variant compiles.
void unreal_approximations() {
    Scratch scratch;
    const fs::path project = KIN_TEST_UNREAL, content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto link = [](const char* node, const char* out = "") {
        return std::string(R"({"node": ")") + node + R"(", "output": ")" + out + R"("})";
    };
    const std::string nodes = std::string(R"({
      "Uv": {"class": "MaterialExpressionTextureCoordinate", "props": {"coordinate_index": 0, "u_tiling": 2, "v_tiling": 2}, "inputs": {}},
      "Height": {"class": "MaterialExpressionTextureSample", "props": {"texture": "textures/Game/Probe/Textures/T_ORM.png", "sampler_type": "SAMPLERTYPE_LINEAR_COLOR"}, "inputs": {"UVs": )") +
                              link("Uv") + R"(}},
      "Bump": {"class": "MaterialExpressionBumpOffset", "props": {"height_ratio": 0.08, "reference_plane": 0.5}, "inputs": {"Coordinate": )" +
                              link("Uv") + R"(, "Height": )" + link("Height", "R") + R"(}},
      "Albedo": {"class": "MaterialExpressionTextureSampleParameter2D", "props": {"parameter_name": "Albedo", "texture": "textures/Game/Probe/Textures/T_Albedo.png", "sampler_type": "SAMPLERTYPE_COLOR"}, "inputs": {"UVs": )" +
                              link("Bump") + R"(}},
      "Reflect": {"class": "MaterialExpressionReflectionVectorWS", "props": {}, "inputs": {}},
      "Cube": {"class": "MaterialExpressionTextureSampleParameterCube", "props": {"parameter_name": "Sky"}, "inputs": {"UVs": )" +
                              link("Reflect") + R"(}},
      "Depth": {"class": "MaterialExpressionSceneDepth", "props": {}, "inputs": {}},
      "Far": {"class": "MaterialExpressionIf", "props": {"const_b": 5000}, "inputs": {"A": )" +
                              link("Depth") + R"(, "A > B": )" + link("One") + R"(, "A < B": )" + link("Zero") + R"(}},
      "One": {"class": "MaterialExpressionConstant", "props": {"r": 1}, "inputs": {}},
      "Zero": {"class": "MaterialExpressionConstant", "props": {"r": 0}, "inputs": {}},
      "Mix": {"class": "MaterialExpressionLinearInterpolate", "props": {}, "inputs": {"A": )" +
                              link("Albedo", "RGB") + R"(, "B": )" + link("Cube", "RGB") + R"(, "Alpha": )" +
                              link("Far") + R"(}},
      "Up": {"class": "MaterialExpressionVertexNormalWS", "props": {}, "inputs": {}},
      "ToTangent": {"class": "MaterialExpressionTransform", "props": {"transform_source_type": "TRANSFORMSOURCE_WORLD", "transform_type": "TRANSFORM_TANGENT"}, "inputs": {"None": )" +
                              link("Up") + R"(}},
      "Ahead": {"class": "MaterialExpressionConstant3Vector", "props": {"constant": [0, 0, 1, 0]}, "inputs": {}},
      "FromView": {"class": "MaterialExpressionTransform", "props": {"transform_source_type": "TRANSFORMSOURCE_VIEW", "transform_type": "TRANSFORM_WORLD"}, "inputs": {"None": )" +
                              link("Ahead") + R"(}},
      "Origin": {"class": "MaterialExpressionObjectPositionWS", "props": {}, "inputs": {}},
      "OriginX": {"class": "MaterialExpressionComponentMask", "props": {"r": true}, "inputs": {"None": )" +
                              link("Origin") + R"(}},
      "Glow": {"class": "MaterialExpressionMultiply", "props": {}, "inputs": {"A": )" +
                              link("FromView") + R"(, "B": )" + link("OriginX") + R"(}},
      "Wet": {"class": "MaterialExpressionCollectionParameter", "props": {"parameter_name": "Wetness", "collection_value": [0.25, 0, 0, 0]}, "inputs": {}},
      "WetR": {"class": "MaterialExpressionComponentMask", "props": {"r": true}, "inputs": {"None": )" +
                              link("Wet") + R"(}},
      "Fade": {"class": "MaterialExpressionDepthFade", "props": {"fade_distance_default": 25, "opacity_default": 1}, "inputs": {"Opacity": )" +
                              link("Half") + R"(}},
      "Half": {"class": "MaterialExpressionConstant", "props": {"r": 0.75}, "inputs": {}},
      "Clock": {"class": "MaterialExpressionTime", "props": {}, "inputs": {}},
      "Wave": {"class": "MaterialExpressionSine", "props": {}, "inputs": {"None": )" +
                              link("Clock") + R"(}},
      "WaveG": {"class": "MaterialExpressionComponentMask", "props": {"g": true}, "inputs": {"None": )" +
                              link("Wave") + R"(}},
      "Checker": {"class": "MaterialExpressionCustom", "props": {"code": "Mod( ((uint)(p.x) + 2 * (uint)(p.y)) , 5 ) / 5", "output_type": "CMOT_FLOAT1"}, "inputs": {"p": )" +
                              link("Uv") + R"(}}
    })";
    const std::string doc =
        R"({"schema": "kin.unreal-material/1", "name": "M_Approx", "blend_mode": "BLEND_TRANSLUCENT",
      "shading_model": "MSM_DEFAULTLIT", "parameters": {"scalar": {}, "vector": {}, "texture": {}, "switch": {}},
      "inputs": {}, "textures": {"textures/Game/Probe/Textures/T_Albedo.png": {"srgb": true},
                                 "textures/Game/Probe/Textures/T_ORM.png": {"srgb": false}},
      "graph": {"nodes": )" +
        nodes + R"(, "outputs": {"BaseColor": )" + link("Mix") + R"(, "Normal": )" + link("ToTangent") +
        R"(, "Roughness": )" + link("WetR") + R"(, "EmissiveColor": )" + link("Glow") + R"(, "Opacity": )" +
        link("Fade") + R"(, "Metallic": )" + link("Checker") + R"(, "AmbientOcclusion": )" + link("WaveG") + R"(}}})";
    write(content / "M_Approx.json", doc);
    const auto m = import_unreal_graph(content / "M_Approx.json", options);
    for (const auto& d : m.diagnostics)
        std::cerr << d << '\n';
    CHECK(m.ok() && !m->graph.empty());
    const auto said = [&](std::string_view what) {
        return std::any_of(m->notes.begin(), m->notes.end(),
                           [&](const std::string& n) { return n.find(what) != std::string::npos; });
    };
    for (const auto& n : m->notes)
        if (n.find("Tier 1 value kept") != std::string::npos || n.find("Tier 1 import only") != std::string::npos)
            std::cerr << "fell back: " << n << '\n';
    CHECK(!said("Tier 1 value kept") && !said("Tier 1 import only"));
    CHECK(said("Depth Fade") && said("Scene Depth") && said("a cube map") && said("view space") &&
          said("parameter collection's Wetness"));
    CHECK(!said("the object's position")); // (read as it is: a fragment has the copy's origin)
    // The graph gives the base colour and alpha: the material's colour (Tier 1's black, no input) white and opaque, as
    // the graph's vertex colour includes it.
    const auto c = m->asset.base.material.color;
    CHECK(c && c->r == 255 && c->g == 255 && c->b == 255 && c->a == 255);
    std::ifstream in(m->graph);
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    in.close();
    const auto g = compile_material_graph3d(text);
    for (const auto& e : g.errors)
        std::cerr << e.node << ": " << e.message << '\n';
    CHECK(g.ok());
    for (const char* expected :
         {"kin_graph_world_to_uv(kin_view(), kin_uv(), kin_graph_geometry_normal()).xy", "kin_graph_environment(",
          "1000000", "kin_graph_view_to_world(", "kin_graph_world_to_uv(v.xzy", "0.25", "0.75",
          "mod( (trunc(p.x) + 2.0 * trunc(p.y)) , 5.0 ) / 5.0"}) {
        if (g.surface.find(expected) == std::string::npos)
            std::cerr << "missing: " << expected << '\n' << g.surface << '\n';
        CHECK(g.surface.find(expected) != std::string::npos);
    }
    if (shader_compiler_available()) {
        std::string why;
        const auto cooked = cook_material_graph3d(text, &why);
        if (!cooked)
            std::cerr << why << '\n';
        CHECK(cooked.has_value());
    }
    // HLSL beyond one expression of known words (a loop, an engine global) is refused: the output falls back, said.
    for (const char* code : {"float a = 0; for (int i = 0; i < 4; i++) a += i; return a;", "View.RealTime * 2"}) {
        const std::string refused =
            R"({"schema": "kin.unreal-material/1", "name": "M_Refused", "blend_mode": "BLEND_OPAQUE",
          "shading_model": "MSM_DEFAULTLIT", "parameters": {}, "inputs": {}, "textures": {},
          "graph": {"nodes": {"C": {"class": "MaterialExpressionCustom", "props": {"code": ")" +
            std::string(code) + R"(", "output_type": "CMOT_FLOAT3"}, "inputs": {}}},
                    "outputs": {"BaseColor": {"node": "C", "output": ""}}}})";
        write(content / "M_Refused.json", refused);
        const auto r = import_unreal_graph(content / "M_Refused.json", options);
        CHECK(r && has_note(*r, "BaseColor: C: a Custom node's HLSL kin cannot read"));
    }
}

// Tier 2's limits: textures past kin's five slots go to the graph maps' layers; parameters past shader_params' 64
// floats are the material's values in a graph of its own (said; not parameters then); chains of nodes 1024 deep.
void unreal_layers_and_folding() {
    Scratch scratch;
    const fs::path project = KIN_TEST_UNREAL, content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto doc = [](const std::string& name, const std::string& nodes, const std::string& last) {
        return R"({"schema": "kin.unreal-material/1", "name": ")" + name +
               R"(", "blend_mode": "BLEND_OPAQUE", "shading_model": "MSM_DEFAULTLIT",
          "parameters": {"scalar": {"S3": 0.25}, "vector": {}, "texture": {}, "switch": {}}, "inputs": {},
          "textures": {"textures/Game/Probe/Textures/T_Albedo.png": {"srgb": true},
                       "textures/Game/Probe/Textures/T_ORM.png": {"srgb": false}},
          "graph": {"nodes": {)" +
               nodes + R"(}, "outputs": {"BaseColor": {"node": ")" + last + R"(", "output": ""}}}})";
    };
    // Seven maps summed.
    std::string nodes;
    for (int i = 0; i < 7; ++i) {
        nodes += std::string(i ? ", " : "") + R"("T)" + std::to_string(i) +
                 R"(": {"class": "MaterialExpressionTextureSampleParameter2D", "props": {"parameter_name": "Map)" +
                 std::to_string(i) + R"(", "texture": "textures/Game/Probe/Textures/)" +
                 (i % 2 ? "T_ORM" : "T_Albedo") + R"(.png", "sampler_type": "SAMPLERTYPE_COLOR"}, "inputs": {}})";
        if (i)
            nodes += R"(, "A)" + std::to_string(i) +
                     R"(": {"class": "MaterialExpressionAdd", "props": {}, "inputs": {"A": {"node": ")" +
                     (i == 1 ? std::string("T0") : "A" + std::to_string(i - 1)) +
                     R"(", "output": "RGB"}, "B": {"node": "T)" + std::to_string(i) + R"(", "output": "RGB"}}})";
    }
    write(content / "M_Seven.json", doc("M_Seven", nodes, "A6"));
    const auto seven = import_unreal_graph(content / "M_Seven.json", options);
    CHECK(seven && !seven->graph.empty() && !has_note(*seven, "its graph samples more"));
    std::ifstream in(seven->graph);
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    in.close();
    const auto g = compile_material_graph3d(text);
    CHECK(g.ok() && std::ranges::count_if(g.parameters, [](const auto& p) { return p.layered(); }) == 2);
    CHECK(seven->asset.base.material.params.size() == 7 && seven->asset.base.material.params.at("Map6").texture);
    // Seventy scalars summed: folded, this material's value (S3's 0.25, an instance's) in its own graph.
    nodes.clear();
    for (int i = 0; i < 70; ++i) {
        nodes += std::string(i ? ", " : "") + R"("S)" + std::to_string(i) +
                 R"(": {"class": "MaterialExpressionScalarParameter", "props": {"parameter_name": "S)" +
                 std::to_string(i) + R"(", "default_value": 1}, "inputs": {}})";
        if (i)
            nodes += R"(, "A)" + std::to_string(i) +
                     R"(": {"class": "MaterialExpressionAdd", "props": {}, "inputs": {"A": {"node": ")" +
                     (i == 1 ? std::string("S0") : "A" + std::to_string(i - 1)) +
                     R"(", "output": ""}, "B": {"node": "S)" + std::to_string(i) + R"(", "output": ""}}})";
    }
    write(content / "M_Many.json", doc("M_Many", nodes, "A69"));
    const auto many = import_unreal_graph(content / "M_Many.json", options);
    CHECK(many && !many->graph.empty() && has_note(*many, "its parameters fill more than"));
    CHECK(many->graph.filename().string().find("__M_Many") != std::string::npos &&
          many->asset.base.material.params.empty());
    std::ifstream many_in(many->graph);
    const std::string many_text{std::istreambuf_iterator<char>{many_in}, std::istreambuf_iterator<char>{}};
    const auto folded = compile_material_graph3d(many_text);
    CHECK(folded.ok() && folded.parameters.empty() && folded.surface.find("0.25") != std::string::npos);
    // A chain of a thousand nodes imports and compiles (on a stack of their own: a 1 MB main thread's, Windows',
    // overflowed in 70); a chain past 1024 is said, its output left as Tier 1 has it.
    for (const int n : {1000, 1100}) {
        nodes =
            R"("Uv": {"class": "MaterialExpressionTextureCoordinate", "props": {"coordinate_index": 0}, "inputs": {}},
                   "K": {"class": "MaterialExpressionConstant", "props": {"r": 0.001}, "inputs": {}})";
        for (int i = 0; i < n; ++i)
            nodes += R"(, "A)" + std::to_string(i) +
                     R"(": {"class": "MaterialExpressionAdd", "props": {}, "inputs": {"A": {"node": ")" +
                     (i ? "A" + std::to_string(i - 1) : std::string("Uv")) +
                     R"(", "output": ""}, "B": {"node": "K", "output": ""}}})";
        write(content / "M_Deep.json", doc("M_Deep", nodes, "A" + std::to_string(n - 1)));
        const auto deep = import_unreal_graph(content / "M_Deep.json", options);
        CHECK(deep);
        const bool said = std::ranges::any_of(deep->notes, [](const std::string& note) {
            return note.find("nodes chained more than 1024 deep") != std::string::npos;
        });
        if (said != (n > 1024))
            for (const auto& note : deep->notes)
                std::cerr << "M_Deep " << n << ": " << note << '\n';
        CHECK(said == (n > 1024));
        if (n <= 1024) {
            std::ifstream deep_in(deep->graph);
            const std::string deep_text{std::istreambuf_iterator<char>{deep_in}, std::istreambuf_iterator<char>{}};
            CHECK(compile_material_graph3d(deep_text).ok());
        }
    }
}

// A function call's output by its index (the editor's pin names are not always the outputs'): by the call's own
// list of outputs where the export has it, else by the function's outputs' sort priorities.
void unreal_function_outputs() {
    Scratch scratch;
    const fs::path project = KIN_TEST_UNREAL, content = scratch.path;
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    for (const bool listed : {true, false}) {
        const std::string doc =
            std::string(R"({"schema": "kin.unreal-material/1", "name": "M_Pins", "blend_mode": "BLEND_OPAQUE",
          "shading_model": "MSM_DEFAULTLIT", "parameters": {}, "inputs": {}, "textures": {},
          "functions": {"/Game/F": {"inputs": {}, "outputs": {"First": "O1", "Second": "O2"}, "nodes": {
            "O1": {"class": "MaterialExpressionFunctionOutput", "props": {"output_name": "First", "sort_priority": 0},
                   "inputs": {"None": {"node": "A", "output": ""}}},
            "O2": {"class": "MaterialExpressionFunctionOutput", "props": {"output_name": "Second", "sort_priority": 1},
                   "inputs": {"None": {"node": "B", "output": ""}}},
            "A": {"class": "MaterialExpressionConstant", "props": {"r": 0.125}, "inputs": {}},
            "B": {"class": "MaterialExpressionConstant", "props": {"r": 0.875}, "inputs": {}}}}},
          "graph": {"nodes": {"Call": {"class": "MaterialExpressionMaterialFunctionCall", "props": {"material_function": "/Game/F")") +
            (listed ? R"(, "function_outputs": ["First", "Second"])" : "") + R"(}, "inputs": {}}},
                    "outputs": {"Roughness": {"node": "Call", "output": "First", "output_index": 1}}}})";
        write(content / "M_Pins.json", doc);
        const auto m = import_unreal_graph(content / "M_Pins.json", options);
        CHECK(m && !m->graph.empty());
        std::ifstream in(m->graph);
        const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        const auto g = compile_material_graph3d(text);
        CHECK(g.ok() && g.surface.find("0.875") != std::string::npos && g.surface.find("0.125") == std::string::npos);
        // Its base colour not connected: black, as Unreal's (not the vertex colour, kin's surface's start), the
        // material's colour white (the graph's vertex colour the mesh's alone).
        CHECK(text.find("\"base_color\": [0, 0, 0]") != std::string::npos);
        const auto c = m->asset.base.material.color;
        CHECK(c && c->r == 255 && c->g == 255 && c->b == 255);
    }
}

// A cube map the export unwrapped (a Radiance HDR: its values past 1 read back by their range) sampled in kin's
// equirectangular layout by the direction (-y, z, x) of Unreal's; a cube map not exported: the environment. Rotate
// About Axis as a World Position Offset (in the vertex variants too); Per Instance Random 0 (a mesh not instanced).
void unreal_cubes_and_rotation() {
    Scratch scratch;
    const fs::path project = scratch.path / "export", content = scratch.path / "content";
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    fs::create_directories(project / "textures");
    std::string hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n";
    hdr += {char(200), char(100), char(50), char(130), char(10), char(20), char(30), char(128)};
    write(project / "textures" / "T_Sky.hdr", hdr);
    const std::string doc = R"({"schema": "kin.unreal-material/1", "name": "M_Cubes", "blend_mode": "BLEND_OPAQUE",
      "shading_model": "MSM_DEFAULTLIT", "material_domain": "MD_SURFACE",
      "parameters": {"scalar": {}, "vector": {}, "texture": {"Sky": "textures/T_Sky.hdr"}, "switch": {}},
      "inputs": {}, "textures": {"textures/T_Sky.hdr": {"srgb": false, "compression_settings": "TC_HDR"}},
      "graph": {"nodes": {
        "Reflect": {"class": "MaterialExpressionReflectionVectorWS", "props": {}, "inputs": {}},
        "Cube": {"class": "MaterialExpressionTextureSampleParameterCube", "props": {"parameter_name": "Sky", "texture": "textures/T_Sky.hdr"},
                 "inputs": {"UVs": {"node": "Reflect", "output": ""}}},
        "Gone": {"class": "MaterialExpressionTextureSampleCube", "props": {"texture": "textures/T_Missing.hdr"},
                 "inputs": {"UVs": {"node": "Reflect", "output": ""}}},
        "Up": {"class": "MaterialExpressionConstant3Vector", "props": {"constant": [0, 0, 1, 0]}, "inputs": {}},
        "Random": {"class": "MaterialExpressionPerInstanceRandom", "props": {}, "inputs": {}},
        "Angle": {"class": "MaterialExpressionTime", "props": {}, "inputs": {}},
        "Turn": {"class": "MaterialExpressionRotateAboutAxis", "props": {"period": 4},
                 "inputs": {"NormalizedRotationAxis": {"node": "Up", "output": ""}, "RotationAngle": {"node": "Angle", "output": ""}}}},
      "outputs": {"BaseColor": {"node": "Cube", "output": "RGB"}, "EmissiveColor": {"node": "Gone", "output": "RGB"},
                  "WorldPositionOffset": {"node": "Turn", "output": ""}, "Metallic": {"node": "Random", "output": ""}}}})";
    write(content / "M_Cubes.json", doc);
    const auto m = import_unreal_graph(content / "M_Cubes.json", options);
    for (const auto& d : m.diagnostics)
        std::cerr << d << '\n';
    CHECK(m && !m->graph.empty());
    CHECK(has_note(*m, "Cube: a cube map, as its export unwrapped to longitude and latitude") &&
          has_note(*m, "Gone: a cube map not exported") &&
          has_note(*m, "T_Sky.hdr: its light fitted into 8 bits by its logarithm") &&
          has_note(*m, "Random: Per Instance Random: 0"));
    CHECK(std::none_of(m->notes.begin(), m->notes.end(),
                       [](const std::string& n) { return n.find("Tier 1 value kept") != std::string::npos; }));
    std::ifstream in(m->graph);
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    in.close();
    const auto g = compile_material_graph3d(text);
    for (const auto& e : g.errors)
        std::cerr << e.node << ": " << e.message << '\n';
    CHECK(g.ok() && g.offset);
    for (const char* expected : {"kin_graph_sample_equirect(", "vec3(-d.y, d.z, d.x)", "vec4(exp2(v.xyz), v.w)",
                                 "kin_graph_environment(", "cross(a, p - o - a * dot(a, p - o)) * sin(t)", "1.570796"})
        if (g.surface.find(expected) == std::string::npos) {
            std::cerr << "missing: " << expected << '\n' << g.surface << '\n';
            CHECK(false);
        }
    if (shader_compiler_available()) {
        std::string why;
        const auto cooked = cook_material_graph3d(text, &why);
        if (!cooked)
            std::cerr << why << '\n';
        CHECK(cooked.has_value());
    }
    // A domain not a surface's is said.
    std::string post = doc;
    post.replace(post.find("MD_SURFACE"), 10, "MD_POSTPROCESS");
    write(content / "M_Cubes.json", post);
    const auto p = import_unreal_graph(content / "M_Cubes.json", options);
    CHECK(p && has_note(*p, "its domain is MD_POSTPROCESS"));
}

// The object's space: in the offset (a vertex's) as it is, the copy's placing: its position, a local point and
// direction in the world; beyond it (a fragment's), approximated and said. A node feeding both is read in each mode.
void unreal_object_space() {
    Scratch scratch;
    const fs::path project = scratch.path, content = scratch.path / "content";
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto link = [](const char* node) { return std::string(R"({"node": ")") + node + R"(", "output": ""})"; };
    const std::string doc = R"({"schema": "kin.unreal-material/1", "name": "M_Object", "blend_mode": "BLEND_OPAQUE",
      "shading_model": "MSM_DEFAULTLIT", "parameters": {}, "inputs": {}, "textures": {},
      "graph": {"nodes": {
        "Origin": {"class": "MaterialExpressionObjectPositionWS", "props": {}, "inputs": {}},
        "Up": {"class": "MaterialExpressionConstant3Vector", "props": {"constant": [0, 0, 10, 0]}, "inputs": {}},
        "Placed": {"class": "MaterialExpressionTransformPosition", "props": {"transform_source_type": "TRANSFORMPOSSOURCE_LOCAL", "transform_type": "TRANSFORMPOSSOURCE_WORLD"}, "inputs": {"Input": )" +
                            link("Up") + R"(}},
        "Turned": {"class": "MaterialExpressionTransform", "props": {"transform_source_type": "TRANSFORMSOURCE_LOCAL", "transform_type": "TRANSFORM_WORLD"}, "inputs": {"Input": )" +
                            link("Up") + R"(}},
        "Lift": {"class": "MaterialExpressionSubtract", "props": {}, "inputs": {"A": )" +
                            link("Placed") + R"(, "B": )" + link("Origin") + R"(}},
        "Move": {"class": "MaterialExpressionAdd", "props": {}, "inputs": {"A": )" +
                            link("Lift") + R"(, "B": )" + link("Turned") + R"(}}},
      "outputs": {"WorldPositionOffset": )" +
                            link("Move") + R"(, "BaseColor": )" + link("Origin") + R"(}}})";
    write(content / "M_Object.json", doc);
    const auto m = import_unreal_graph(content / "M_Object.json", options);
    for (const auto& d : m.diagnostics)
        std::cerr << d << '\n';
    CHECK(m && !m->graph.empty());
    CHECK(!has_note(*m, "Origin:")); // (a fragment has the copy's origin too)
    CHECK(!has_note(*m, "Placed:") && !has_note(*m, "Turned:"));
    std::ifstream in(m->graph);
    const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    in.close();
    const auto g = compile_material_graph3d(text);
    for (const auto& e : g.errors)
        std::cerr << e.node << ": " << e.message << '\n';
    CHECK(g.ok() && g.offset);
    const auto vertex = g.surface.substr(0, g.surface.find("#else"));
    for (const char* expected :
         {"(kin_object_position()).xzy * vec3(100.0)", "kin_graph_object_to_world(v.xzy * 0.01, 1.0)",
          "kin_graph_object_to_world(v.xzy, 0.0)"})
        if (!contains_text(vertex, expected)) {
            std::cerr << "missing: " << expected << '\n' << g.surface << '\n';
            CHECK(false);
        }
    CHECK(g.surface.find("kin_object_position", g.surface.find("#else")) != std::string::npos);
    if (shader_compiler_available()) {
        std::string why;
        const auto cooked = cook_material_graph3d(text, &why);
        if (!cooked)
            std::cerr << why << '\n';
        CHECK(cooked.has_value());
    }
}

// Two-sided foliage: its Subsurface Color as kin's backlight (white where not connected); another model's (skin's,
// subsurface's) not read as one.
void unreal_foliage() {
    Scratch scratch;
    const fs::path project = scratch.path, content = scratch.path / "content";
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto import = [&](const char* model, bool connected) {
        const std::string doc =
            std::string(R"({"schema": "kin.unreal-material/1", "name": "M_Leaf", "blend_mode": "BLEND_OPAQUE",
          "shading_model": ")") +
            model + R"(", "parameters": {}, "inputs": {}, "textures": {},
          "graph": {"nodes": {"Green": {"class": "MaterialExpressionConstant3Vector", "props": {"constant": [0.25, 0.5, 0.125, 1]}, "inputs": {}}},
                    "outputs": {"BaseColor": {"node": "Green", "output": ""})" +
            (connected ? R"(, "SubsurfaceColor": {"node": "Green", "output": ""})" : "") + "}}}";
        write(content / "M_Leaf.json", doc);
        auto m = import_unreal_graph(content / "M_Leaf.json", options);
        CHECK(m && !m->graph.empty());
        std::ifstream in(m->graph);
        const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        const auto g = compile_material_graph3d(text);
        for (const auto& e : g.errors)
            std::cerr << e.node << ": " << e.message << '\n';
        CHECK(g.ok());
        if (shader_compiler_available()) {
            std::string why;
            const auto cooked = cook_material_graph3d(text, &why);
            if (!cooked)
                std::cerr << why << '\n';
            CHECK(cooked.has_value());
        }
        return std::make_pair(std::move(m), g.surface);
    };
    const auto [leaf, surface] = import("MSM_TWO_SIDED_FOLIAGE", true);
    CHECK(contains_text(surface, "s.backlight = max(") && contains_text(surface, "0.5"));
    CHECK(has_note(*leaf, "two-sided foliage:") && !has_note(*leaf, "shading model "));
    const auto [white, white_surface] = import("MSM_TWO_SIDED_FOLIAGE", false);
    CHECK(contains_text(white_surface, "s.backlight = max(vec3(1.0, 1.0, 1.0)"));
    const auto [skin, skin_surface] = import("MSM_SUBSURFACE", true);
    CHECK(!contains_text(skin_surface, "backlight"));
}

// Clear coat: Clear Coat and Clear Coat Roughness as kin's clear coat (1 and 0.1 where not connected, as Unreal's);
// another model's custom data not read as one.
void unreal_clear_coat() {
    Scratch scratch;
    const fs::path project = scratch.path, content = scratch.path / "content";
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto import = [&](const char* model, bool connected) {
        const std::string doc =
            std::string(R"({"schema": "kin.unreal-material/1", "name": "M_Coat", "blend_mode": "BLEND_OPAQUE",
          "shading_model": ")") +
            model + R"(", "parameters": {}, "inputs": {}, "textures": {},
          "graph": {"nodes": {"Half": {"class": "MaterialExpressionConstant", "props": {"r": 0.625}, "inputs": {}}},
                    "outputs": {"Roughness": {"node": "Half", "output": ""})" +
            (connected
                 ? R"(, "ClearCoat": {"node": "Half", "output": ""}, "ClearCoatRoughness": {"node": "Half", "output": ""})"
                 : "") +
            "}}}";
        write(content / "M_Coat.json", doc);
        auto m = import_unreal_graph(content / "M_Coat.json", options);
        CHECK(m && !m->graph.empty());
        std::ifstream in(m->graph);
        const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        const auto g = compile_material_graph3d(text);
        for (const auto& e : g.errors)
            std::cerr << e.node << ": " << e.message << '\n';
        CHECK(g.ok());
        if (shader_compiler_available()) {
            std::string why;
            const auto cooked = cook_material_graph3d(text, &why);
            if (!cooked)
                std::cerr << why << '\n';
            CHECK(cooked.has_value());
        }
        return std::make_pair(std::move(m), g.surface);
    };
    const auto [coat, surface] = import("MSM_CLEAR_COAT", true);
    CHECK(contains_text(surface, "s.clearcoat = clamp(") && contains_text(surface, "s.clearcoat_roughness = clamp("));
    CHECK(has_note(*coat, "clear coat:") && !has_note(*coat, "shading model "));
    const auto [plain, plain_surface] = import("MSM_CLEAR_COAT", false);
    CHECK(contains_text(plain_surface, "s.clearcoat = clamp(1.0,") &&
          contains_text(plain_surface, "s.clearcoat_roughness = clamp(0.1,"));
    const auto [lit, lit_surface] = import("MSM_DEFAULT_LIT", true);
    CHECK(!contains_text(lit_surface, "clearcoat"));
}

// Subsurface Profile: kin's subsurface scattering, its radius Burley's d from the profile (mean free path x world unit
// scale / (0.6 x the perpendicular scaling factor of the albedo), in metres), its light through thin parts on, its
// Opacity the graph's subsurface output (the share that scatters); no profile: kin's skin, noted. Another model's
// Opacity is not a share.
void unreal_subsurface_profile() {
    Scratch scratch;
    const fs::path project = scratch.path, content = scratch.path / "content";
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto import = [&](const char* model, const char* profile) {
        const std::string doc =
            std::string(R"({"schema": "kin.unreal-material/1", "name": "M_Skin", "blend_mode": "BLEND_OPAQUE",
          "shading_model": ")") +
            model + R"(", )" + profile + R"("parameters": {}, "inputs": {}, "textures": {},
          "graph": {"nodes": {"Half": {"class": "MaterialExpressionConstant", "props": {"r": 0.625}, "inputs": {}}},
                    "outputs": {"Opacity": {"node": "Half", "output": ""}}}})";
        write(content / "M_Skin.json", doc);
        auto m = import_unreal_graph(content / "M_Skin.json", options);
        CHECK(m && !m->graph.empty());
        std::ifstream in(m->graph);
        const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        const auto g = compile_material_graph3d(text);
        for (const auto& e : g.errors)
            std::cerr << e.node << ": " << e.message << '\n';
        CHECK(g.ok());
        return std::make_pair(std::move(m), g);
    };
    const auto [skin, graph] = import("MSM_SUBSURFACE_PROFILE",
                                      R"("subsurface_profile": {"name": "SP_Test", "surface_albedo": [0.9, 0.5, 0.3, 1],
          "mean_free_path_color": [1, 0.5, 0.25, 1], "mean_free_path_distance": 2, "world_unit_scale": 0.5,
          "enable_burley": true, "enable_mean_free_path": true}, )");
    const auto& p = skin->asset.base.material;
    // d = 2 cm x (1, 0.5, 0.25) x 0.5 / (0.6 x (1.85 - a + 7 |a - 0.8|^3)), a = 0.9, 0.5, 0.3.
    CHECK(p.subsurface && *p.subsurface == 1.0f && p.subsurface_transmission && *p.subsurface_transmission);
    CHECK(p.subsurface_radius && std::abs(p.subsurface_radius->r - 0.0174155f) < 1e-5f &&
          std::abs(p.subsurface_radius->g - 0.0054148f) < 1e-5f &&
          std::abs(p.subsurface_radius->b - 0.0017182f) < 1e-5f);
    CHECK(contains_text(graph.surface, "s.subsurface = clamp(") && graph.traits.subsurface);
    CHECK(!contains_text(graph.surface, "s.alpha") && !has_note(*skin, "shading model ") &&
          !has_note(*skin, "Opacity"));
    const auto [unprofiled, unprofiled_graph] = import("MSM_SUBSURFACE_PROFILE", "");
    const auto& q = unprofiled->asset.base.material;
    CHECK(q.subsurface_radius && *q.subsurface_radius == subsurface_radius3d(SubsurfacePreset3D::Skin));
    CHECK(has_note(*unprofiled, "no subsurface profile"));
    const auto [lit, lit_graph] = import("MSM_DEFAULT_LIT", "");
    CHECK(!lit->asset.base.material.subsurface && !contains_text(lit_graph.surface, "subsurface"));
}

// Specular as kin's (0.08 times it a dielectric's reflectance); a translucency lit from Unreal's light volume: diffuse
// alone, wrapped (0.5 directional, 1 not), its Specular 0; a surface-lit one, or an opaque one, as it is.
void unreal_specular_and_volume_lighting() {
    Scratch scratch;
    const fs::path project = scratch.path, content = scratch.path / "content";
    const MaterialImportOptions3D options{.project = project, .content = content, .out = content / "kin"};
    const auto import = [&](const char* blend, const char* lighting) {
        const std::string doc =
            std::string(R"({"schema": "kin.unreal-material/1", "name": "M_Water", "blend_mode": ")") + blend +
            R"(", "shading_model": "MSM_DEFAULT_LIT", "translucency_lighting_mode": ")" + lighting +
            R"(", "parameters": {}, "inputs": {}, "textures": {},
          "graph": {"nodes": {"Shine": {"class": "MaterialExpressionConstant", "props": {"r": 0.375}, "inputs": {}}},
                    "outputs": {"Specular": {"node": "Shine", "output": ""}, "Opacity": {"node": "Shine", "output": ""}}}})";
        write(content / "M_Water.json", doc);
        auto m = import_unreal_graph(content / "M_Water.json", options);
        CHECK(m && !m->graph.empty());
        std::ifstream in(m->graph);
        const std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        const auto g = compile_material_graph3d(text);
        for (const auto& e : g.errors)
            std::cerr << e.node << ": " << e.message << '\n';
        CHECK(g.ok());
        if (shader_compiler_available()) {
            std::string why;
            const auto cooked = cook_material_graph3d(text, &why);
            if (!cooked)
                std::cerr << why << '\n';
            CHECK(cooked.has_value());
        }
        return std::make_pair(std::move(m), g.surface);
    };
    const auto [surface_lit, a] = import("BLEND_TRANSLUCENT", "TLM_SURFACE");
    CHECK(contains_text(a, "s.specular = clamp(0.375,") && !contains_text(a, "diffuse_wrap"));
    CHECK(!has_note(*surface_lit, "Specular"));
    const auto [directional, b] = import("BLEND_TRANSLUCENT", "TLM_VOLUMETRIC_PER_VERTEX_DIRECTIONAL");
    CHECK(contains_text(b, "s.specular = clamp(0.0,") && contains_text(b, "s.diffuse_wrap = clamp(0.5,"));
    CHECK(has_note(*directional, "translucency lit by TLM_VOLUMETRIC_PER_VERTEX_DIRECTIONAL"));
    const auto [flat, c] = import("BLEND_TRANSLUCENT", "TLM_VOLUMETRIC_NON_DIRECTIONAL");
    CHECK(contains_text(c, "s.diffuse_wrap = clamp(1.0,"));
    const auto [opaque, d] = import("BLEND_OPAQUE", "TLM_VOLUMETRIC_NON_DIRECTIONAL");
    CHECK(!contains_text(d, "diffuse_wrap"));
}

} // namespace

// Each test's name before it runs (std::cerr, unbuffered): a crash names the test it was in.
#define RUN(test) (std::cerr << "material import: " #test "\n", test())

int main() {
    RUN(standard_material);
    RUN(orm_and_refusals);
    RUN(writer_round_trip);
    RUN(godot_subsurface);
    RUN(unity_materials);
    RUN(unity_hdrp_subsurface);
    RUN(pictures);
    RUN(unreal_materials);
    RUN(safe_names);
    RUN(unreal_graphs);
    RUN(unreal_approximations);
    RUN(unreal_layers_and_folding);
    RUN(unreal_function_outputs);
    RUN(unreal_cubes_and_rotation);
    RUN(unreal_object_space);
    RUN(unreal_foliage);
    RUN(unreal_clear_coat);
    RUN(unreal_subsurface_profile);
    RUN(unreal_specular_and_volume_lighting);
    RUN(unity_graphs);
    RUN(godot_graphs);
    RUN(godot_backlight);
    RUN(corpus);
    RUN(unity_corpus);
    std::cout << "material import tests passed\n";
    return 0;
}
