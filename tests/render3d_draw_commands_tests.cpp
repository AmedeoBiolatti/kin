#include "gpu_shader_features.hpp"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <stdexcept>
#include <thread>

using namespace kin;

namespace {
constexpr Vec2i extent{160, 120};
constexpr Rectf rect{0, 0, 160, 120};
struct Capture {
    std::vector<u8> pixels;
    RenderDebugStats3D stats;
    u32 pick = 0;
};

void check(Renderer2D& renderer) {
    Renderer3D r{renderer};
    const auto box = r.create_mesh(meshes::box({.6f, .6f, .6f})).value_or({});
    auto skin = meshes::box({.6f, .6f, .6f});
    skin.skin.resize(skin.vertices.size());
    const auto skinned = r.create_mesh(skin).value_or({});
    auto view = r.create_view(extent, {.samples = 1, .background = colors::black, .pick = true}).value_or({});
    auto second = r.create_view(extent, {.samples = 4, .background = colors::black}).value_or({});
    auto third = r.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    auto hdr = r.create_view(extent, {.samples = 1, .background = colors::black, .hdr = true}).value_or({});
    assert(box && skinned && view && second && third && hdr);
    std::array<u8, 8 * 8 * 4> texels{};
    for (u32 i = 0; i < 64; ++i) {
        texels[4 * i] = 255;
        texels[4 * i + 1] = i % 2 ? 80 : 255;
        texels[4 * i + 2] = 255;
        texels[4 * i + 3] = i % 2 ? 0 : 255;
    }
    const auto texture = renderer.create_texture_from_rgba(texels.data(), {8, 8});
    assert(texture);
    std::array<Material3D, 4> materials;
    for (u32 i = 0; i < materials.size(); ++i) {
        auto& m = materials[i];
        m.texture = texture;
        m.color = Color::rgb(u8(230 - i * 45), u8(40 + i * 60), u8(70 + i * 30));
        m.metallic = i % 2 ? .75f : 0;
        m.roughness = .2f + i * .2f;
        if (i == 2) {
            m.blend = Blend3D::Mask;
            m.alpha_cutoff = .7f;
        }
        if (i == 3)
            m.set_emission({.15f, .7f, .3f}, .4f);
    }
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 1, 14}, {});
    scene.debug.shaders_without_unused = false; // (their pipelines land when they are made: check_features)
    scene.lights.ambient = {.3f, .3f, .3f};
    scene.lights.sun.direction = normalize(Vec3f{.5f, 1, .4f});
    scene.lights.cache_shadows = false;
    const auto populate = [&](bool edit) {
        scene.clear();
        for (u32 i = 0; i < 384; ++i) {
            auto m = materials[(i + u32(edit)) % materials.size()];
            // Texture/sampling and culling changes split consecutive runs.
            if (i % 91 == 0)
                m.double_sided = true;
            if (i % 71 == 0)
                m.texture_samplers[0] = TextureSampler3D{};
            assert(scene.draw(
                box, Mat4f::translation({f32(i % 24) * .65f - 7.5f, f32(i / 24) * .65f - 5.f, edit ? -.5f : 0}), m,
                colors::white, i + 1));
        }
        // Same mesh and textures, different scalar material values, equal depth:
        // the later source must still win, including inside a merged draw.
        assert(scene.draw(box, Mat4f::scaling({2, 2, 2}), materials[0], colors::white, 900));
        assert(scene.draw(box, Mat4f::scaling({2, 2, 2}), materials[1], colors::white, 901));
        assert(scene.draw(box, Mat4f::translation({0, 3, 1}), {.color = colors::white, .unlit = true}));
        const std::array pose{Mat4f::identity()};
        assert(scene.draw_skinned(skinned, pose, Mat4f::translation({-2, 2, 1}), materials[1]));
        assert(scene.draw(box, Mat4f::translation({0, 0, 2}),
                          {.color = Color::rgba(30, 90, 220, 90), .blend = Blend3D::Alpha}));
    };
    const auto read = [&](const View3D& target) {
        renderer.clear(colors::black);
        renderer.draw_texture(target.texture(), rect);
        Vec2i size;
        std::vector<u8> pixels;
        assert(renderer.read_rgba(rect, pixels, size) && size == extent);
        return pixels;
    };
    const auto shoot = [&](bool cached, View3D& target) {
        scene.debug.cache_draw_commands = cached;
        renderer.clear(colors::black);
        assert(r.render(target, scene));
        Capture result{{}, r.debug_stats()};
        result.pixels = read(target);
        if (&target == &view)
            for (u32 i = 0; i < result.pixels.size() / 4; ++i)
                if (result.pixels[4 * i] || result.pixels[4 * i + 1] || result.pixels[4 * i + 2]) {
                    const auto pick = r.pick(view, {i32(i % extent.x), i32(i / extent.x)});
                    assert(pick);
                    result.pick = pick->id;
                    break;
                }
        renderer.present();
        return result;
    };
    const auto compare = [&](View3D& target, bool merged = true) {
        shoot(true, target); // establish an unchanged command revision
        const auto before = shoot(false, target);
        const auto after = shoot(true, target);
        assert(before.pixels == after.pixels && before.pick == after.pick);
        assert(before.stats.instances == after.stats.instances && before.stats.triangles == after.stats.triangles &&
               before.stats.local_shadow_casters == after.stats.local_shadow_casters &&
               before.stats.local_shadow_triangles == after.stats.local_shadow_triangles &&
               before.stats.local_shadow_draws == after.stats.local_shadow_draws);
        assert(before.stats.draws == after.stats.draws + after.stats.main_merged_draws);
        if (merged)
            assert(after.stats.main_merged_draws > 200 && after.stats.main_batched_draws > 0);
        assert(after.stats.device_waits == 0 && after.stats.draw_material_gpu_bytes <= 4 * 1024 * 1024 &&
               after.stats.draw_plan_bytes <= 4 * 1024 * 1024);
        return after;
    };
    populate(false);
    assert(r.warm_up(view, scene));
    shoot(true, view);
    shoot(true, view);
    compare(view);
    auto warm = shoot(true, view);
    assert(warm.stats.draw_plan_hits == 1 && warm.stats.draw_plan_builds == 0 && warm.stats.draw_pipeline_misses == 0 &&
           warm.stats.draw_pipeline_hits > 0 && warm.stats.draw_material_upload_bytes == 0);
    compare(second); // different sample count, same retained source
    compare(hdr);    // different target format and output transform
    compare(view);
    scene.sky.enabled = true;
    compare(view);
    scene.fog.density = .025f;
    scene.fog.enabled = true;
    compare(view); // fog shader with a material table
    scene.lights.spots.push_back(
        {.position = {2, 4, 8}, .direction = normalize(Vec3f{-2, -4, -8}), .radius = 30, .shadow_enabled = true});
    scene.lights.max_shadowed_spots = 1;
    scene.lights.local_shadow_resolution = 128;
    assert(r.warm_up(view, scene));
    compare(view); // light+fog shader
    scene.fog.density = 0;
    scene.fog.enabled = false;
    compare(view); // light shader
    const std::array pose{Mat4f::translation({.5f, 0, 0})};
    assert(scene.update_joint_matrices(0, pose));
    compare(view);
    scene.ambient_occlusion.enabled = scene.contact_shadows.enabled = true;
    compare(view);
    scene.ambient_occlusion.enabled = scene.contact_shadows.enabled = false;
    // Changing a texture in place or changing its legacy sampler does not
    // change the source revision. Bindings must still observe it immediately.
    for (auto mode : {ScaleMode::Linear, ScaleMode::Mipmapped, ScaleMode::Nearest}) {
        renderer.set_scale_mode(texture, mode);
        compare(view);
    }
    for (u32 i = 0; i < 64; ++i)
        texels[4 * i + 3] = 255;
    assert(renderer.update_texture(texture, {}, {8, 8}, texels.data()));
    warm = shoot(true, view);
    assert(warm.stats.draw_plan_hits == 1 && warm.stats.draw_material_upload_bytes == 0);
    assert(warm.pixels == shoot(false, view).pixels);
    populate(true);
    shoot(true, view);
    compare(view);
    scene.debug.draw_command_budget = 1;
    auto fallback = compare(view, false);
    assert(fallback.stats.draw_plan_bytes == 0 && fallback.stats.draw_material_gpu_bytes == 0 &&
           fallback.stats.main_merged_draws == 0);
    scene.debug.draw_command_budget = 4 * 1024 * 1024;
    compare(view);
    scene.lod.enabled = true;
    assert(compare(view, false).stats.main_merged_draws == 0);
    scene.lod.enabled = false;
    compare(view);
    scene.taa.enabled = true;
    scene.debug.freeze_jitter = true;
    shoot(true, view);
    assert(shoot(true, view).stats.main_merged_draws == 0);
    scene.taa.enabled = false;
    scene.sky.enabled = false;
    auto exposed = scene.add_instances(box, 1, materials[1]).value_or({});
    assert(exposed.size() == 1);
    exposed[0] = {Mat4f::translation({0, 0, 3}), colors::white, 999};
    assert(compare(view, false).stats.main_merged_draws == 0);
    exposed[0].transform = Mat4f::translation({4, 0, 3});
    compare(view, false);
    populate(false);
    shoot(true, view);
    shoot(true, view);
    auto& overlay = scene.overlay();
    overlay.camera = scene.camera;
    for (u32 i = 0; i < 384; ++i)
        assert(overlay.draw(box, Mat4f::translation({f32(i % 24) * .6f - 7.f, f32(i / 24) * .6f - 4.f, 0}),
                            materials[i % materials.size()]));
    shoot(true, view);
    shoot(true, view);
    compare(view);
    overlay.clear();
    const auto held = scene.draw_lifetime().lock();
    Scene3D moved = std::move(scene);
    assert(held && *held == 0);
    scene = std::move(moved);
    shoot(true, view);
    shoot(true, view);
    compare(view);
    // A scene resubmitted every render stays on the immediate path, without
    // rebuilding a retained command plan that would never get a cache hit.
    for (u32 edit = 0; edit < 3; ++edit) {
        populate(edit % 2);
        const auto immediate = shoot(true, view);
        assert(immediate.stats.draw_plan_hits == 0 && immediate.stats.draw_plan_builds == 0 &&
               immediate.stats.main_merged_draws == 0 && immediate.stats.draw_material_upload_bytes == 0);
    }
    shoot(true, view);
    compare(view);
    // Cache disable/source edits in later views cannot change an earlier
    // recorded view, including when CPU cache payload is freed immediately.
    const auto reference = shoot(true, view);
    renderer.clear(colors::black);
    assert(r.render(view, scene));
    populate(true);
    scene.debug.cache_draw_commands = false;
    assert(r.render(second, scene));
    populate(false);
    scene.debug.cache_draw_commands = true;
    assert(r.render(third, scene));
    assert(read(view) == reference.pixels && read(third) == reference.pixels);
    renderer.present();
    // Rebuilding an interleaved stream each frame leaves the two meshes' visible rows noncontiguous.
    // A material change within a mesh must split its run. Compare with individual draws through motion.
    scene = Scene3D{};
    scene.debug.shaders_without_unused = false;
    scene.camera = Camera3D::look_at({0, 0, 8}, {});
    scene.lights.ambient = {.6f, .6f, .6f};
    const auto small = r.create_mesh(meshes::box({.4f, .4f, .4f})).value_or({});
    assert(small);
    for (bool temporal : {false, true}) {
        scene.taa.enabled = temporal;
        auto streamed = r.create_view(extent, {.samples = 1}).value_or({});
        auto individual = r.create_view(extent, {.samples = 1}).value_or({});
        assert(streamed && individual);
        for (u32 frame = 0; frame < 5; ++frame) {
            scene.clear();
            for (u32 i = 0; i < 80; ++i) {
                const auto x = i % 17 ? .8f * f32(i % 10) - 3.6f + .04f * frame : 100.f;
                const auto y = .8f * f32(i / 10) - 2.8f;
                assert(scene.draw(i % 2 ? box : small, Mat4f::translation({x, y, 0}),
                                  materials[i % 2 ? (i < 40 ? 0 : 1) : 2], colors::white, i + 1));
            }
            const auto batched = shoot(true, temporal ? streamed : view);
            const auto plain = shoot(false, temporal ? individual : view);
            assert(batched.pixels == plain.pixels && batched.pick == plain.pick);
            assert(batched.stats.triangles == plain.stats.triangles &&
                   batched.stats.instances == plain.stats.instances);
            if (frame) {
                assert(batched.stats.draws == 3 && batched.stats.main_batched_draws == 3);
                assert(batched.stats.main_merged_draws + batched.stats.draws == plain.stats.draws);
                assert(batched.stats.draw_index_upload_bytes == batched.stats.instances * sizeof(u32));
                assert(!batched.stats.draw_plan_builds && !batched.stats.draw_material_upload_bytes);
            }
        }
    }
    // Invisible incompatibilities are not batch barriers. Moving the camera
    // exposes those rows without changing the compiled source schedule; world
    // decal rounds and overlay transparency must preserve equal-depth winners.
    scene = Scene3D{};
    scene.debug.shaders_without_unused = false;
    scene.camera = Camera3D::look_at({0, 0, 13}, {});
    scene.lights.ambient = {.4f, .4f, .4f};
    auto& layers = scene.overlay();
    layers.camera = scene.camera;
    for (auto* source : {&scene, &layers}) {
        for (u32 i = 0; i < 144; ++i) {
            auto material = materials[i % materials.size()];
            material.receives_decals = i % 3 != 0;
            assert(source->draw(box, Mat4f::trs({source == &scene ? 0.f : 2.f, 0, 0}, Quatf::identity(), {2, 2, 2}),
                                material, colors::white, 2000 + i));
            material.texture_samplers[0] = TextureSampler3D{.wrap_u = Wrap3D::Clamp};
            assert(source->draw(box, Mat4f::translation({30, 0, 0}), material));
        }
        assert(source->draw(box, Mat4f::translation({0, 0, 2}),
                            {.color = Color::rgba(30, 90, 220, 90), .blend = Blend3D::Alpha}));
    }
    const auto bridged = compare(view, false);
    assert(bridged.stats.direct_retained_instances >= 576 && bridged.stats.main_merged_draws > 10);
    scene.camera = layers.camera = Camera3D::look_at({15, 0, 40}, {15, 0, 0});
    compare(view, false);
    scene.camera = layers.camera = Camera3D::look_at({0, 0, 13}, {});
    assert(scene.draw_decal({.transform = Mat4f::scaling({3, 3, 3}), .texture = texture}));
    const auto decal = compare(view, false);
    assert(decal.stats.decals_drawn > 0 && decal.stats.main_merged_draws > 20);
    // The discard-free opaque path must draw fractional/zero alpha as the general
    // one does (opaque: it means nothing) and leave signed floating textures and varying vertex alpha on the general
    // path.
    auto alpha_data = meshes::box({.6f, .6f, .6f});
    for (auto& vertex : alpha_data.vertices)
        vertex.color.a = 128;
    const auto constant_alpha = r.create_mesh(alpha_data).value_or({});
    for (u32 i = 0; i < alpha_data.vertices.size(); ++i)
        alpha_data.vertices[i].color.a = u8((i % 4) * 85);
    const auto varying_alpha = r.create_mesh(alpha_data).value_or({});
    const std::array<u16, 8> signed_texels{0x3c00, 0x3c00, 0x3c00, 0xbc00, 0x3c00, 0x3c00, 0x3c00, 0x3c00};
    const auto floating = renderer.create_texture({2, 1}, TextureFormat::Rgba16Float, signed_texels.data());
    assert(constant_alpha && varying_alpha && floating);
    const auto alpha_case = [&](const Mesh3D& geometry, const Texture& base, bool variants = false) {
        scene = Scene3D{};
        scene.debug.shaders_without_unused = false;
        scene.camera = Camera3D::look_at({0, 0, 13}, {});
        scene.lights.ambient = {.4f, .4f, .4f};
        for (u32 i = 0; i < 384; ++i)
            assert(scene.draw(
                geometry, Mat4f::translation({f32(i % 24) * .65f - 7.5f, f32(i / 24) * .65f - 5.f, .001f * (i % 7)}),
                {.color = Color::rgba(u8(100 + i % 90), 160, 200, i % 5 ? 120 : 0), .texture = base}, colors::white,
                i + 1));
        assert(scene.draw(box, Mat4f::translation({0, 0, -1}) * Mat4f::scaling({20, 20, 1}),
                          {.color = Color::rgb(0, 0, 255), .unlit = true}, colors::white, 900));
        compare(view);
        compare(second); // MSAA interpolation cannot assume varying vertex alpha stays nonnegative.
        compare(hdr);
        if (variants) {
            scene.fog.enabled = true;
            scene.fog.density = .025f;
            compare(view);
            scene.lights.spots.push_back({.position = {2, 4, 8},
                                          .direction = normalize(Vec3f{-2, -4, -8}),
                                          .radius = 30,
                                          .shadow_enabled = true});
            scene.lights.max_shadowed_spots = 1;
            scene.lights.local_shadow_resolution = 128;
            compare(view);
            scene.fog.enabled = false;
            compare(view);
        }
    };
    alpha_case(box, texture, true);
    alpha_case(constant_alpha, texture);
    alpha_case(varying_alpha, texture);
    alpha_case(box, floating); // Negative base alpha still discards before depth is written.
    // Instance retention can fit while the independent material budget cannot.
    // That source must still draw completely with per-draw uniforms.
    scene = Scene3D{};
    scene.debug.shaders_without_unused = false;
    scene.camera = Camera3D::look_at({0, 0, 13}, {});
    std::vector<MeshInstance3D> outside(4097, {Mat4f::translation({1000, 0, 0})});
    outside[0] = {Mat4f::identity(), colors::white, 1234};
    for (u32 i = 0; i < 32; ++i)
        assert(scene.draw_instanced(box, outside, materials[i % materials.size()]));
    shoot(true, view);
    shoot(true, view);
    fallback = compare(view, false);
    assert(fallback.stats.direct_retained_instances > 0 && fallback.stats.main_merged_draws == 0 &&
           fallback.stats.draw_material_gpu_bytes == 0 && fallback.pick == 1234);
    // Metadata can fit while its camera-index scratch would cross a reduced
    // CPU cap. Many distinct bindings put the plan near that boundary.
    scene = Scene3D{};
    scene.debug.shaders_without_unused = false;
    scene.cull = false;
    scene.camera = Camera3D::look_at({0, 0, 13}, {});
    const std::array<MeshInstance3D, 3> copies{{{Mat4f::identity(), colors::white, 7},
                                                {Mat4f::identity(), colors::white, 7},
                                                {Mat4f::identity(), colors::white, 7}}};
    for (u32 i = 0; i < 3073; ++i) {
        Material3D material;
        for (u32 map = 0; map < material.texture_samplers.size(); ++map) {
            const u32 bits = (i >> (3 * map)) & 7;
            TextureSampler3D sampler;
            sampler.min = bits & 1 ? TextureFilter3D::Nearest : TextureFilter3D::Linear;
            sampler.mag = bits & 2 ? TextureFilter3D::Nearest : TextureFilter3D::Linear;
            sampler.wrap_u = bits & 4 ? Wrap3D::Repeat : Wrap3D::Clamp;
            material.texture_samplers[map] = sampler;
        }
        assert(scene.draw_instanced(box, copies, material));
    }
    shoot(true, view);
    shoot(true, view);
    const auto boundary = shoot(true, view);
    assert(boundary.stats.main_batched_draws > 0 && boundary.stats.draw_plan_bytes > 0);
    scene.debug.draw_command_budget = static_cast<u32>(boundary.stats.draw_plan_bytes - 1);
    const auto capped = shoot(true, view);
    assert(capped.stats.draw_plan_bytes <= scene.debug.draw_command_budget && capped.stats.main_batched_draws == 0);
    assert(capped.pixels == shoot(false, view).pixels);
    // A stable plan with many small draws can fit the byte budget past 8192
    // refs. Shared storage/bindings must not change pixels or equal-depth order.
    scene = Scene3D{};
    scene.debug.shaders_without_unused = false;
    scene.camera = Camera3D::look_at({0, 0, 13}, {});
    for (u32 i = 0; i < 16000; ++i)
        assert(scene.draw(box, Mat4f::translation({f32(i % 128) * .6f - 38, f32(i / 128) * .6f - 37, 0}),
                          materials[i % materials.size()], colors::white, i + 1));
    assert(scene.draw(box, Mat4f::scaling({2, 2, 2}), materials[0], colors::white, 17000));
    assert(scene.draw(box, Mat4f::scaling({2, 2, 2}), materials[1], colors::white, 17001));
    shoot(true, view);
    shoot(true, view);
    const auto large = compare(view);
    assert(large.stats.prepared_draws > 8192 && large.stats.draw_plan_builds == 1 &&
           large.stats.main_merged_draws > 200);
    const auto large_warm = shoot(true, view);
    assert(large_warm.stats.draw_plan_hits == 1 && large_warm.stats.draw_pipeline_misses == 0 &&
           large_warm.stats.draw_material_upload_bytes == 0);
    // Reduced budgets still select the reference, and restoring one retries
    // the same source rather than leaving a failed plan cached indefinitely.
    scene.debug.draw_command_budget = 1;
    const auto large_capped = compare(view, false);
    assert(large_capped.stats.draw_plan_bytes == 0 && large_capped.stats.main_merged_draws == 0);
    scene.debug.draw_command_budget = 4 * 1024 * 1024;
    compare(view);
    std::cout << "draw commands: exact pixels/picks/order, heterogeneous materials, sampling/texture edits, "
                 "fog/lights/MSAA/AO, constant/varying/signed alpha, poses, overlays, source moves, raw spans, budgets "
                 "and same-frame views passed\n";
}

// A module's feature constants, found by their ids and turned off in place.
void check_feature_constants() {
    using namespace kin::gpu;
    constexpr u32 decorate = 71 | 4u << 16, on = 48 | 3u << 16, off = 49 | 3u << 16;
    std::vector<u32> words{0x07230203u, 0x10000, 0, 20, 0};
    const auto add = [&](std::initializer_list<u32> w) { words.insert(words.end(), w); };
    add({decorate, 7, 1, first_shader_feature_id + 1}); // the soft sun's
    add({decorate, 8, 1, 5});                           // another's constant
    add({decorate, 9, 1, first_shader_feature_id});     // the portals'
    const std::size_t constants = words.size();
    add({on, 2, 7});
    add({on, 2, 8});
    add({on, 2, 9});
    const auto bytes = [](const std::vector<u32>& w) {
        return std::span<const u8>{reinterpret_cast<const u8*>(w.data()), 4 * w.size()};
    };
    assert(shader_features(bytes(words)) == (ShaderSoftSun | ShaderPortals));
    auto expected = words;
    expected[constants + 6] = off;
    const auto want = bytes(expected);
    assert(shader_without(bytes(words), ShaderPortals | ShaderFill) == std::vector<u8>(want.begin(), want.end()));
    assert(shader_features(want) == ShaderSoftSun);
    words.back() = 0xFFFF0000u; // cut short: read no further
    assert(shader_features(bytes({words.begin(), words.end() - 1})) == ShaderSoftSun);
    const std::array<u8, 6> text{'n', 'o', 't', ' ', 'i', 't'};
    assert(shader_features(text) == 0 && shader_without(text, ~0u).size() == text.size());
}

// RenderDebugOptions3D::shaders_without_unused: pipelines without what the scene lacks draw what the whole shaders do,
// and a feature turned on is in the very next picture, before any pipeline of its own is made.
void check_features(Renderer2D& renderer) {
    Renderer3D r{renderer};
    const auto box = r.create_mesh(meshes::box({.6f, .6f, .6f})).value_or({});
    auto view = r.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    assert(box && view);
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 3, 12}, {});
    scene.lights.ambient = {.1f, .12f, .15f};
    scene.lights.sun.direction = normalize(Vec3f{.5f, 1, .4f});
    scene.lights.shadow_area = {{-12, -8, -12}, {12, 8, 12}};
    for (u32 i = 0; i < 384; ++i)
        assert(scene.draw(box,
                          Mat4f::translation({f32(i % 24) * .65f - 7.5f, f32(i / 24) * .65f - 5.f, f32(i % 5) * .3f}),
                          {.color = Color::rgb(u8(60 + i % 7 * 25), 150, u8(220 - i % 5 * 30)),
                           .metallic = i % 3 ? 0.f : 1.f,
                           .roughness = .15f + .2f * f32(i % 4)}));
    assert(scene.draw(box, Mat4f::translation({0, 0, 3}),
                      {.color = Color::rgba(30, 90, 220, 90), .blend = Blend3D::Alpha}));
    const auto shoot = [&](bool without) {
        scene.debug.shaders_without_unused = without;
        renderer.clear(colors::black);
        assert(r.render(view, scene));
        Capture result{{}, r.debug_stats()};
        renderer.clear(colors::black);
        renderer.draw_texture(view.texture(), rect);
        Vec2i size;
        assert(renderer.read_rgba(rect, result.pixels, size) && size == extent);
        renderer.present();
        return result;
    };
    // (Compilers may round what is left of a shader another way: a step at most.)
    const auto same = [](const Capture& a, const Capture& b) {
        for (std::size_t i = 0; i < a.pixels.size(); ++i)
            if (std::abs(i32(a.pixels[i]) - i32(b.pixels[i])) > 1)
                return false;
        return a.pixels.size() == b.pixels.size();
    };
    const auto settled = [&] {
        for (u32 i = 0; i < 4000; ++i) {
            const auto shot = shoot(true);
            if (shot.stats.shader_features_off && !shot.stats.pipelines_pending)
                return shot;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        throw std::runtime_error("pipelines without unused features were never made");
    };
    auto capture = r.create_reflection_capture().value_or({});
    assert(r.capture_reflection(capture, scene, {0, 0, 6}));
    struct Feature {
        const char* name;
        u32 bits; // no longer done without
        std::function<void()> on, off;
    };
    using namespace kin::gpu;
    auto& lights = scene.lights;
    const auto no_fill = lights.fill;
    const std::vector<Feature> features{
        {"lamps", ShaderLamps,
         [&] {
             lights.points.push_back({.position = {-3, 1, 4}, .color = {9, 3, 1}, .radius = 9});
             lights.spots.push_back({.position = {4, 5, 6},
                                     .direction = normalize(Vec3f{-.5f, -.7f, -.6f}),
                                     .color = {2, 9, 20},
                                     .radius = 16,
                                     .outer_angle = 60});
         },
         [&] { lights.points.clear(), lights.spots.clear(); }},
        {"soft sun", ShaderSoftSun, [&] { lights.sun_shadow_angle = 3; }, [&] { lights.sun_shadow_angle = 0; }},
        {"fill", ShaderFill, [&] { lights.fill = {.direction = {-1, .3f, 1}, .color = {.4f, .1f, .5f}}; },
         [&] { lights.fill = no_fill; }},
        {"portal", ShaderPortals,
         [&] { scene.portals.push_back({{{0, 0, 1.8f}, {}, {16, 16}}, {{40, 0, 0}, {}, {16, 16}}}); },
         [&] { scene.portals.clear(); }},
        {"reflection probe", ShaderReflectionProbes,
         [&] { lights.reflection_probes.push_back({.position = {0, 0, 6}, .extent = {9, 9, 9}, .capture = capture}); },
         [&] { lights.reflection_probes.clear(); }},
        {"screen reflections", ShaderScreenReflections, [&] { scene.ssr.enabled = true; },
         [&] { scene.ssr.enabled = false; }},
        {"overlay lamps", ShaderLightLists | ShaderLamps,
         [&] {
             lights.points.push_back({.position = {-1, 1, 6}, .color = {9, 3, 1}, .radius = 9});
             scene.overlay().camera = scene.camera;
             assert(scene.overlay().draw(box, Mat4f::translation({-1, 0, 5}), {.color = colors::white}));
         },
         [&] { lights.points.clear(), scene.overlay().clear(); }}};
    const auto whole = shoot(false);
    assert(whole.stats.shader_features_off == 0);
    const auto plain = settled();
    assert(same(whole, plain));
    const u32 all_off = plain.stats.shader_features_off;
    assert(all_off & ShaderLamps && all_off & ShaderLightLists && all_off & ShaderPortals);
    for (const auto& feature : features) {
        feature.on();
        const auto first = shoot(true);
        assert(first.stats.shader_features_off == 0); // the whole shaders, at once
        const auto reference = shoot(false);
        const bool history = scene.ssr.enabled; // (the trace reads the picture before)
        if (!history && !same(first, reference))
            throw std::runtime_error(std::string(feature.name) + ": not in the first picture");
        if (same(whole, reference))
            throw std::runtime_error(std::string(feature.name) + ": changes nothing here, so checks nothing");
        const auto made = settled();
        assert(!(made.stats.shader_features_off & feature.bits));
        for (u32 i = 0; history && i < 8; ++i)
            shoot(true);
        const auto without = shoot(true);
        for (u32 i = 0; history && i < 8; ++i)
            shoot(false);
        if (!same(without, shoot(false)))
            throw std::runtime_error(std::string(feature.name) + ": another picture without the other features");
        feature.off();
        shoot(true); // (the overlay's and the reflections' last)
        const auto back = shoot(true);
        if (!same(back, whole))
            throw std::runtime_error(std::string(feature.name) + ": still in the picture once off");
    }
    std::cout << "draw commands: shaders without unused features, seven turned on and off\n";
}
} // namespace

int main() {
    const char* required = std::getenv("KIN_REQUIRE_GPU_TESTS");
    bool ready = false;
    try {
        App app;
        auto& window =
            app.create_window({.title = "draw commands", .width = extent.x, .height = extent.y, .hidden = true});
        auto backend = make_render_backend(window, false, true);
        if (!backend || backend->name() != "SDL_GPU")
            throw std::runtime_error("SDL_GPU unavailable");
        Renderer2D renderer{std::move(backend)};
        ready = true;
        check_feature_constants();
        check(renderer);
        check_features(renderer);
        return 0;
    } catch (const std::exception& error) {
        const bool failed = ready || (required && required[0] && required[0] != '0');
        std::cerr << (failed ? "[FAIL] " : "[SKIP] ") << error.what() << '\n';
        return failed ? 1 : 77;
    }
}
