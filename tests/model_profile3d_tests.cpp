#include "result3d_helpers.hpp"
#include "skin_fixtures.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <kin/ecs/scene3d.hpp>
#include <kin/platform/app.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/animation3d.hpp>
#include <kin/render3d/assets3d.hpp>
#include <kin/render3d/model_geometry3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <limits>
#include <stdexcept>

namespace {
using namespace kin;
void check(const auto& value, const char* why) {
    if (!value)
        throw std::runtime_error(why);
}
void replace(std::string& text, std::string_view from, std::string_view to) {
    const auto at = text.find(from);
    check(at != std::string::npos, "profile fixture changed");
    text.replace(at, from.size(), to);
}
std::string two_skins(bool distinct) {
    auto json = skin_fixtures::make_gltf().json;
    const auto start = json.find("\"skins\":[") + 9, end = json.find("}],", start) + 1;
    auto second = json.substr(start, end - start);
    if (distinct)
        replace(second, "[1,2]", "[2,1]");
    json.insert(end, "," + second);
    replace(json, "\"nodes\":[0,3]", "\"nodes\":[0,3,4]");
    replace(json, "],\"meshes\":[", ",{\"name\":\"second_strip\",\"mesh\":0,\"skin\":1}],\"meshes\":[");
    return json;
}
struct Scratch {
    std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("kin-model-profile-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() {
        std::filesystem::create_directories(root);
        std::filesystem::copy(KIN_TEST_MODELS, root,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing);
    }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    void write(std::string_view name, std::string_view bytes) const {
        const auto path = root / name;
        std::ofstream(path, std::ios::binary) << bytes;
        static int revision = 0;
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() +
                                                   std::chrono::seconds(++revision));
    }
};
void profile(Renderer3D& renderer, bool gpu) {
    Scratch source;
    Assets3D assets{renderer, source.root};
    std::string error;
    for (const auto* name : {"parts.glb", "pbr.glb", "shared-a.gltf"})
        check(bool(assets.load_model(name).value_or({})), "static glTF/GLB profile fixture rejected");
    for (const auto joints : {skin_fixtures::GltfOptions::Joints::U8, skin_fixtures::GltfOptions::Joints::U16})
        for (const auto weights : {skin_fixtures::GltfOptions::Weights::Float, skin_fixtures::GltfOptions::Weights::U8,
                                   skin_fixtures::GltfOptions::Weights::U16}) {
            skin_fixtures::GltfOptions options;
            options.joints = joints;
            options.weights = weights;
            source.write("attributes.gltf", skin_fixtures::make_gltf(options).json);
            assets.invalidate("attributes.gltf");
            auto model = assets.load_model("attributes.gltf").value_or({});
            error = kin::diagnostics3d_text(assets.diagnostics());
            check(model && model->skeletons.size() == 1 && model->find_clip("bend"), "skin attribute profile rejected");
        }
    source.write("equivalent.gltf", two_skins(false));
    auto equivalent = assets.load_model("equivalent.gltf").value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(equivalent && equivalent->parts.size() == 2 && equivalent->skeletons.size() == 1,
          "identical skin palettes did not share a whole-model pose");
    if (gpu) {
        Pose3D pose;
        sample_clip(*equivalent->find_clip("bend"), equivalent->skeletons[0], .5f, false, pose);
        std::vector<Mat4f> matrices;
        compute_joint_matrices(equivalent->skeletons[0], pose, matrices);
        Scene3D scene;
        check(scene.draw_skinned(*equivalent, matrices, Mat4f{}) && scene.draws().size() == 2,
              "a supported two-part character was only drawn partially");
    }
    const auto rejected = [&](std::string_view name, const std::string& json, std::string_view diagnostic) {
        source.write(name, json);
        auto model = assets.load_model(name).value_or({});
        error = kin::diagnostics3d_text(assets.diagnostics());
        check(!model && error.find(diagnostic) != std::string::npos && !assets.diagnostics().empty(),
              "unsupported asset accepted or missing actionable diagnostic");
        const auto inspected = read_model_data(json, source.root / name);
        check(bool(inspected) && !inspected->asset_diagnostics.empty(), "inspection lost profile diagnostics");
        for (const auto& issue : inspected->asset_diagnostics)
            check(issue.starts_with("model profile violation: ") &&
                      issue.find("model profile violation: ", 1) == std::string::npos,
                  "inconsistent or repeated model profile diagnostic prefix");
        if (gpu) {
            const auto direct = renderer.load_model(source.root / name, {}).value_or({});
            check(!direct && direct.parts.empty() &&
                      diagnostics3d_text(renderer.diagnostics()).find(diagnostic) != std::string::npos,
                  "direct loader retained drawable fragments of a rejected model");
        }
    };
    // Missing inverseBindMatrices means identity matrices in glTF, including
    // when equivalent skins are compared during profile validation.
    auto identity_binds = two_skins(false);
    std::size_t omitted_binds = 0;
    for (;;) {
        const auto bind_start = identity_binds.find("\"inverseBindMatrices\":");
        if (bind_start == std::string::npos)
            break;
        const auto end = identity_binds.find(',', bind_start);
        check(end != std::string::npos, "identity bind fixture changed");
        identity_binds.erase(bind_start, end - bind_start + 1);
        ++omitted_binds;
    }
    check(omitted_binds == 2, "equivalent-skin fixture changed");
    source.write("identity-binds.gltf", identity_binds);
    auto identity_model = assets.load_model("identity-binds.gltf").value_or({});
    check(identity_model && identity_model->parts.size() == 2 && identity_model->skeletons.size() == 1,
          "optional inverse binds did not preserve equivalent palettes");
    for (const auto& bind : identity_model->skeletons[0].inverse_bind)
        check(bind == Mat4f{}, "omitted inverse bind matrix is not identity");
    rejected("multi.gltf", two_skins(true), "multiple distinct skin palettes");
    ModelData3D inspected;
    check(
        kin::test::read_value3d(kin::read_model_data(two_skins(true), source.root / "multi.gltf"), inspected, error) &&
            inspected.skeletons.size() == 2 && !inspected.asset_diagnostics.empty(),
        "tooling parse lost unsupported-content diagnostics");
    skin_fixtures::GltfOptions options;
    options.joint_count = 257;
    rejected("large.gltf", skin_fixtures::make_gltf(options).json, "257 joints");
    auto lines = skin_fixtures::make_gltf({}).json;
    replace(lines, "\"attributes\":", "\"mode\":1,\"attributes\":");
    rejected("lines.gltf", lines, "only TRIANGLES");
    options = {};
    options.bad_index = true;
    rejected("index.gltf", skin_fixtures::make_gltf(options).json, "valid joint indices");
    options = {};
    options.morph_channel = true;
    {
        // Morph targets (a skinned strip's, its POSITION offsets) and an animation of the node's weights are read.
        const auto json = skin_fixtures::make_gltf(options).json;
        ModelData3D morphed;
        check(kin::test::read_value3d(read_model_data(json, source.root / "morph.gltf"), morphed, error) &&
                  morphed.asset_diagnostics.empty() && morphed.parts.size() == 1 &&
                  morphed.parts[0].mesh.morph_targets.size() == 1 &&
                  morphed.parts[0].mesh.morph_targets[0].positions.size() == morphed.parts[0].mesh.vertices.size() &&
                  morphed.parts[0].mesh.morph_weights == std::vector<f32>{0.0f},
              "morph target geometry not read");
        const auto clip = std::ranges::find(morphed.clips, std::string{"bend"}, &AnimClip3D::name);
        check(clip != morphed.clips.end() && clip->morphs.size() == 1 && clip->morphs[0].targets == 1 &&
                  clip->morphs[0].parts == std::vector<u32>{0} && clip->morphs[0].valid(),
              "morph weight channel not read");
        std::vector<f32> weights;
        sample_morph_channel(clip->morphs[0], 0.5f, weights);
        check(weights.size() == 1 && std::abs(weights[0] - 0.5f) < 1e-6f, "morph weights sampled wrong");
        if (gpu) {
            source.write("morph.gltf", json);
            auto model = assets.load_model("morph.gltf").value_or({});
            error = kin::diagnostics3d_text(assets.diagnostics());
            check(model && model->parts.size() == 1 && model->parts[0].mesh.morph_target_count() == 1 &&
                      model->parts[0].mesh.skinned(),
                  "skinned morph target model rejected");
            check(bool(apply_clip_morphs(renderer, *model, *model->find_clip("bend"), 1.0f, false)) &&
                      model->parts[0].mesh.morph_weights()[0] == 1.0f,
                  "a clip's morph weights not applied");
            // Through the ECS: the animator plays the clip, apply_morphs puts its weights on the entity's own copy.
            kin::EcsWorld world;
            WorldRenderState3D state{world};
            auto actor = world.raw()
                             .entity()
                             .set(Transform3D{})
                             .set(SkinnedMeshRenderer3D{.model = model.shared()})
                             .set(Animator3D{.clip = "bend", .loop = false})
                             .set(MorphWeights3D{});
            state.animate(0.5f);
            state.apply_morphs(renderer);
            const auto* own = actor.get<MorphWeights3D>();
            check(own->meshes.size() == 1 && own->meshes[0] &&
                      std::abs(own->meshes[0].morph_weights()[0] - 0.5f) < 1e-4f,
                  "the animator's morph weights did not reach the entity");
            actor.get_mut<MorphWeights3D>()->set("target0", -0.25f); // a named weight wins over the clip's
            state.apply_morphs(renderer);
            check(own->meshes[0].morph_weights()[0] == -0.25f, "a named morph weight did not override the clip");
        }
    }
    options = {};
    options.node_animation = true;
    rejected("mixed.gltf", skin_fixtures::make_gltf(options).json, "mixed skin and plain-node animation");
    std::ifstream input(source.root / "shared-a.gltf", std::ios::binary);
    const std::string quad{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{}};
    auto jpeg = quad;
    // Generated 2x2 white JPEG: embedded test data, no decoder/tool dependency in the test.
    replace(jpeg, "shared%20pixel.png",
            "data:image/jpeg;base64,/9j/4AAQSkZJRgABAQAAAQABAAD/"
            "2wBDAAgGBgcGBQgHBwcJCQgKDBQNDAsLDBkSEw8UHRofHh0aHBwgJC4nICIsIxwcKDcpLDAxNDQ0Hyc5PTgyPC4zNDL/"
            "2wBDAQkJCQwLDBgNDRgyIRwhMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjL/"
            "wAARCAACAAIDASIAAhEBAxEB/8QAFQABAQAAAAAAAAAAAAAAAAAAAAf/xAAUEAEAAAAAAAAAAAAAAAAAAAAA/"
            "8QAFAEBAAAAAAAAAAAAAAAAAAAAAP/EABQRAQAAAAAAAAAAAAAAAAAAAAD/2gAMAwEAAhEDEQA/AL+AD//Z");
    source.write("jpeg.gltf", jpeg);
    auto jpeg_model = assets.load_model("jpeg.gltf").value_or({});
    error = kin::diagnostics3d_text(assets.diagnostics());
    check(jpeg_model && (!gpu || bool(jpeg_model->parts[0].material.texture)), "JPEG material profile rejected");
    auto transformed = quad;
    const std::string placement =
        R"("index":0,"extensions":{"KHR_texture_transform":{"offset":[0.25,0.5],"scale":[2,3]}})";
    for (std::size_t at = 0; (at = transformed.find("\"index\": 0", at)) != std::string::npos; at += placement.size())
        transformed.replace(at, 10, placement);
    source.write("transformed.gltf", transformed);
    check(bool(assets.load_model("transformed.gltf").value_or({})), "shared texture placement rejected");
    auto different = quad;
    replace(different, "\"index\": 0", placement);
    source.write("independent.gltf", different);
    check(bool(assets.load_model("independent.gltf")), "independent texture placement rejected");
    const auto placed = read_model_data(different, source.root / "independent.gltf");
    check(placed && placed->parts.size() == 1, "no geometry for independent maps");
    for (const auto& v : placed->parts[0].mesh.vertices) {
        const auto map = [&](Vec2f delta) { return Vec2f{v.uv.x + delta.x, v.uv.y + delta.y}; };
        const auto mr = map(v.metallic_roughness_uv_delta);
        check(v.uv == Vec2f{2 * mr.x + .25f, 3 * mr.y + .5f} && map(v.normal_uv_delta) == mr &&
                  map(v.occlusion_uv_delta) == mr && std::abs(v.tangent.w) == 1 && v.tangent.x > .99f,
              "base transform leaked to another map or tangent frame");
    }
    {
        // Two independent UV sets, a transformed emission map and a tangent deliberately different from +U.
        auto json = std::string{
            R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],
            "nodes":[{"mesh":0},{"mesh":0,"scale":[-1,1,1]}],
            "meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TANGENT":2,
                "TEXCOORD_0":3,"TEXCOORD_1":4},"material":0}]}],
            "materials":[{"pbrMetallicRoughness":{"baseColorFactor":[0.0001,0.25,0.6,0.4999],
                "baseColorTexture":{"index":0}},"normalTexture":{"index":0,"texCoord":1},
                "emissiveTexture":{"index":0,"extensions":{"KHR_texture_transform":{"texCoord":1,
                    "rotation":1.57079632679,"offset":[1,0]}}}}],
            "textures":[{"source":0}],"images":[{"uri":"shared%20pixel.png"}],
            "buffers":[{"byteLength":168,"uri":"data:application/octet-stream;base64,)"
            "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAA"
            "gD8AAAAAAACAvwAAAAAAAIA/AAAAAAAAgL8AAAAAAACAPwAAAAAAAIC/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"
            "AACAPgAAAD8AAEA/AAAAPwAAgD4AAIA/"
            R"("}],"bufferViews":[{"buffer":0,"byteLength":168}],
            "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
                {"bufferView":0,"byteOffset":36,"componentType":5126,"count":3,"type":"VEC3"},
                {"bufferView":0,"byteOffset":72,"componentType":5126,"count":3,"type":"VEC4"},
                {"bufferView":0,"byteOffset":120,"componentType":5126,"count":3,"type":"VEC2"},
                {"bufferView":0,"byteOffset":144,"componentType":5126,"count":3,"type":"VEC2"}]})"};
        source.write("frames.gltf", json);
        const auto data = read_model_data(json, source.root / "frames.gltf");
        check(data && data->parts.size() == 2, "independent UV sets rejected");
        const auto& v = data->parts[0].mesh.vertices.front();
        check(v.tangent == Vec4f{0, 1, 0, -1} && data->parts[1].mesh.vertices.front().tangent.w == 1,
              "authored tangent or mirror handedness lost");
        check(v.uv == Vec2f{} && v.normal_uv_delta == Vec2f{.25f, .5f} &&
                  std::abs(v.emissive_uv_delta.x - .5f) < 1e-5f && std::abs(v.emissive_uv_delta.y - .25f) < 1e-5f,
              "per-map UV selection or rotation lost");
        auto model = assets.load_model("frames.gltf").value_or({});
        check(model && (!gpu || model->parts[0].material.base_color_linear() == LinearColor{.0001f, .25f, .6f, .4999f}),
              "base factor quantized at load");
        auto missing_set = json;
        replace(missing_set, R"("texCoord":1)", R"("texCoord":2)");
        rejected("uv-missing-normal.gltf", missing_set, "normal TEXCOORD_2");
        replace(json, R"("TANGENT":2)", R"("TANGENT":1)");
        rejected("bad-tangent.gltf", json, "TANGENT");
    }
    auto missing = quad;
    replace(missing, "\"TEXCOORD_0\": 1", "\"_UNUSED_UV\": 1");
    rejected("uv-missing.gltf", missing, "TEXCOORD");
    {
        // A buffer's file shorter than its declared byteLength (a half-copied file, a Git LFS pointer): refused before
        // an accessor, which is checked against the declared length, reads past it. Collision shares the reader.
        const std::string json =
            R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
                "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
                "buffers": [{"uri": "short.bin", "byteLength": 67108864}],
                "bufferViews": [{"buffer": 0, "byteOffset": 62914560, "byteLength": 36000}],
                "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3000, "type": "VEC3",
                               "min": [0, 0, 0], "max": [1, 1, 1]}]})";
        source.write("short.gltf", json);
        source.write("short.bin", std::string(36, '\0'));
        const auto data = read_model_data(json, source.root / "short.gltf");
        check(!data && diagnostics3d_text(data.diagnostics).find("too short") != std::string::npos,
              "a short external buffer was read");
        check(!read_model_geometry3d(source.root / "short.gltf"), "a short collision buffer was read");
    }
    {
        // A byteStride (or count) whose range wraps size_t: refused, not read far outside the buffer.
        const std::string zeros(80, 'A'); // 60 zero bytes
        for (const char* view : {R"({"buffer": 0, "byteLength": 60, "byteStride": 4611686018427387904})",
                                 R"({"buffer": 0, "byteLength": 60, "byteStride": 12})"}) {
            const bool wraps = std::string_view{view}.find("4611") != std::string_view::npos;
            const std::string count = wraps ? "5" : "4611686018427387905";
            const std::string json =
                R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
                    "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
                    "buffers": [{"byteLength": 60, "uri": "data:application/octet-stream;base64,)" +
                zeros + R"("}], "bufferViews": [)" + view + R"(],
                    "accessors": [{"bufferView": 0, "componentType": 5126, "count": )" +
                count + R"(, "type": "VEC3", "min": [0, 0, 0], "max": [0, 0, 0]}]})";
            check(!read_model_data(json, source.root / "wrapping.gltf"), "a wrapping accessor range was read");
        }
    }
    {
        // A node that mirrors: its part's transform does not, and its triangles still face out of the shape. Two nodes
        // placing one mesh share it on the GPU.
        const std::string json =
            R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1, 2]}],
                "nodes": [{"mesh": 0}, {"mesh": 0, "scale": [-1, 1, 1], "translation": [4, 0, 0]},
                          {"mesh": 0, "translation": [0, 3, 0]}],
                "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
                "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,)"
            "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"
            R"("}], "bufferViews": [{"buffer": 0, "byteLength": 36}],
                "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                               "min": [0, 0, 0], "max": [1, 1, 0]}]})";
        const auto data = read_model_data(json, source.root / "mirrored.gltf");
        check(bool(data) && data->parts.size() == 3, "mirrored model rejected");
        for (const auto& part : data->parts) {
            check(part.transform.determinant() > 0, "a mirrored node's part kept a mirroring transform");
            const auto corner = [&](std::size_t k) {
                const std::size_t i = part.mesh.indices.empty() ? k : part.mesh.indices[k];
                return part.transform.apply(part.mesh.vertices[i].position);
            };
            const Vec3f facing = cross(corner(1) - corner(0), corner(2) - corner(0));
            check(facing.z > 0 && part.mesh.vertices[0].normal.z > 0, "a mirrored node's triangles are turned over");
        }
        const auto& mirrored = data->parts[1];
        f32 left = 10;
        for (const auto& v : mirrored.mesh.vertices)
            left = std::min(left, mirrored.transform.apply(v.position).x);
        check(left == 3, "a mirrored node's part is not at its place");
        if (gpu) {
            source.write("mirrored.gltf", json);
            auto model = assets.load_model("mirrored.gltf").value_or({});
            check(model && model->parts.size() == 3 && model->parts[0].mesh == model->parts[2].mesh &&
                      !(model->parts[0].mesh == model->parts[1].mesh),
                  "two nodes placing one mesh made two");
        }
    }
    {
        // A mirrored node keeps the lightmap UVs its file gives (TEXCOORD_1), as the others do.
        const std::string json =
            R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1]}],
                "nodes": [{"mesh": 0}, {"mesh": 0, "scale": [-1, 1, 1], "translation": [4, 0, 0]}],
                "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_1": 1}}]}],
                "buffers": [{"byteLength": 60, "uri": "data:application/octet-stream;base64,)"
            "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAzczMPc3MzD1mZmY/zczMPc3MzD1mZmY/"
            R"("}], "bufferViews": [{"buffer": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 24}],
                "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                               "min": [0, 0, 0], "max": [1, 1, 0]},
                              {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2"}]})";
        const auto data = read_model_data(json, source.root / "mirrored_lightmap.gltf");
        check(bool(data) && data->parts.size() == 2, "mirrored lightmapped model rejected");
        for (const auto& part : data->parts)
            check(part.mesh.lightmapped() && part.mesh.lightmap_uv.size() == part.mesh.vertices.size() &&
                      part.mesh.lightmap_uv[1].x > 0.89f && part.mesh.lightmap_uv[1].x < 0.91f,
                  "a part lost the lightmap UVs its file gives");
    }
    {
        // Key times that are not numbers: the channel is refused, and a track made by hand stays inside its keys.
        MorphChannel3D keys;
        keys.targets = 1;
        keys.times = {0.0f, std::numeric_limits<f32>::quiet_NaN()};
        keys.values = {0.25f, 0.75f};
        std::vector<f32> sampled;
        sample_morph_channel(keys, 0.5f, sampled);
        check(sampled.size() == 1 && (sampled[0] == 0.25f || sampled[0] == 0.75f),
              "a key time that is not a number read past the keys");
    }
    // A failed lookup must be repairable without clearing a cached partial model.
    source.write("multi.gltf", skin_fixtures::make_gltf().json);
    check(bool(assets.load_model("multi.gltf").value_or({})), "repaired model remained rejected in cache");
    {
        const auto saved_logger = logger_config();
        std::vector<LogEvent> events;
        struct Restore {
            LoggerConfig saved;
            ~Restore() { set_logger_config(saved); }
        } restore{saved_logger};
        set_logger_config({.min_level = LogLevel::Warn, .sdl_sink = false, .memory_events = &events});
        source.write("failed-watch.gltf", two_skins(true));
        ModelFile3D failed{renderer, source.root / "failed-watch.gltf"};
        const auto first = failed.poll();
        check(!first.ok() && !events.empty(), "initial unsupported model did not fail/log");
        const auto warnings = events.size();
        for (int i = 0; i < 8; ++i) {
            const auto unchanged = failed.poll();
            check(!unchanged.ok() && unchanged.diagnostics == first.diagnostics && events.size() == warnings,
                  "unchanged failed source was loaded again");
        }
        source.write("failed-watch.gltf", skin_fixtures::make_gltf().json);
        const auto repaired = failed.poll();
        if (gpu) {
            check(repaired.ok() && *repaired && failed.model().valid(), "edited failed model did not retry");
            const auto unchanged = failed.poll();
            check(unchanged.ok() && !*unchanged, "successful unchanged model reported a reload");
        } else {
            check(!repaired.ok() && events.size() > warnings, "edited source did not retry on unavailable renderer");
            const auto retried = events.size();
            check(!failed.poll().ok() && events.size() == retried, "unavailable renderer retried unchanged source");
        }
    }
    if (gpu) {
        ModelFile3D file{renderer, source.root / "multi.gltf"};
        const auto initial = file.poll();
        check(initial.ok() && *initial && file.model().valid(), "good polling model rejected");
        source.write("multi.gltf", two_skins(true));
        const auto reloaded = file.poll();
        check(!reloaded.ok() && !reloaded.value && file.model().valid() && !reloaded.diagnostics.empty(),
              "unsupported model reload replaced the last good asset");
    }
}
} // namespace
int main(int argc, char** argv) {
    const bool gpu = argc > 1 && std::string_view(argv[1]) == "gpu";
    try {
        App app{{.mode = gpu ? AppMode::Windowed : AppMode::Headless}};
        auto& window = app.create_window({.title = "model-profile", .width = 160, .height = 120, .hidden = true});
        auto renderer = gpu ? std::make_unique<Renderer2D>(make_render_backend(window, false, true))
                            : std::make_unique<Renderer2D>(window);
        if (gpu && !renderer->capabilities().rendering_3d) {
            const auto* required = std::getenv("KIN_REQUIRE_GPU_TESTS");
            if (required && std::string_view(required) != "0")
                throw std::runtime_error("GPU required");
            return 77;
        }
        Renderer3D rendering{*renderer};
        profile(rendering, gpu);
        std::cout << "glTF asset profile passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
