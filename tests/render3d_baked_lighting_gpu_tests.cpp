// Baked lighting drawn (Scene3D::baked_lighting; docs/rendering_3d.md, "Baked lighting"): a lightmapped copy shows its
// lightmap in place of the ambient light, a copy without one the probes', Baked lights are not drawn while Mixed and
// Realtime ones are, and the temporally anti-aliased variants read them too.
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/render3d/terrain3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/renderer/shader_compiler.hpp>

using namespace kin;

namespace {

constexpr Vec2i extent{160, 120};
constexpr Rectf rect{0, 0, 160, 120};

struct Rgb {
    int r, g, b;
};
std::ostream& operator<<(std::ostream& out, Rgb c) {
    return out << c.r << " " << c.g << " " << c.b;
}

// A floor of 4 x 4, its lightmap UVs its UVs inset.
MeshData3D floor_data() {
    MeshData3D data = meshes::plane({4, 4});
    for (const MeshVertex3D& v : data.vertices)
        data.lightmap_uv.push_back(
            {0.05f + 0.9f * std::clamp(v.uv.x, 0.0f, 1.0f), 0.05f + 0.9f * std::clamp(v.uv.y, 0.0f, 1.0f)});
    return data;
}

Lights3D dark() {
    Lights3D l;
    l.sun.color = {};
    l.fill.color = {};
    l.ambient = {};
    return l;
}

// The floor baked under a green sky, its probes round it.
BakedLightingData3D green_bake(const MeshData3D& floor) {
    const BakeSurface3D surfaces[] = {{.mesh = &floor}};
    BakeSky3D sky;
    sky.above = sky.below = {0.0f, 0.5f, 0.0f};
    LightBakeSettings3D settings;
    settings.texels_per_unit = 4;
    settings.samples = 16;
    settings.bounces = 1;
    settings.probe_area = {{-3, -1, -3}, {3, 3, 3}};
    settings.probe_samples = 64;
    auto baked = bake_lighting(surfaces, dark(), sky, settings);
    assert(baked.ok());
    return std::move(*baked);
}

Rgb shoot(Renderer2D& r, Renderer3D& r3d, View3D& view, const Scene3D& scene, Vec3f at) {
    r.clear(colors::black);
    assert(r3d.render(view, scene));
    r.draw_texture(view.texture(), rect);
    std::vector<u8> pixels;
    Vec2i size;
    assert(r.read_rgba(rect, pixels, size) && size == extent);
    r.present();
    const auto p = scene.camera.project(at, rect);
    assert(p);
    const u8* c = &pixels[(std::size_t(p->pos.y) * std::size_t(extent.x) + std::size_t(p->pos.x)) * 4];
    return Rgb{c[0], c[1], c[2]};
}

// Under a red ambient light: the lightmapped floor green from its lightmap, the same floor without a placement green
// from the probes, a sphere without lightmap UVs green from the probes; without the bake, all red.
void test_lightmap_and_probes(Renderer2D& r, Renderer3D& r3d, bool taa) {
    View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    const MeshData3D floor = floor_data();
    const Mesh3D floor_mesh = r3d.create_mesh(floor).value_or({});
    const Mesh3D ball = r3d.create_mesh(meshes::sphere(0.5f)).value_or({});
    assert(view && floor_mesh && ball);
    BakedLighting3D baked = r3d.create_baked_lighting(green_bake(floor)).value_or({});
    if (!baked) {
        std::cout << "baked lighting: not drawn on this device (skipped)\n";
        return;
    }
    assert(baked.placements() == 1 && baked.has_probes());
    const auto scene_with = [&](bool bake, u32 lightmap) {
        Scene3D scene;
        scene.lights = dark();
        scene.lights.ambient = {0.5f, 0.0f, 0.0f};
        scene.taa.enabled = taa;
        scene.camera = Camera3D::look_at({0, 5, 3}, {0, 0, 0}, 50);
        if (bake)
            scene.baked_lighting = baked;
        const MeshInstance3D copy{.transform = Mat4f::identity(), .lightmap = lightmap};
        assert(scene.draw_instanced(floor_mesh, std::span{&copy, 1}, {.color = colors::white, .roughness = 1.0f}));
        assert(scene.draw(ball, Mat4f::translation({1.2f, 0.6f, 0.8f}), {.color = colors::white, .roughness = 1.0f}));
        return scene;
    };
    const auto shots = [&](const Scene3D& scene) {
        Rgb a{}, b{};
        // With TAA, a few frames for the history to settle.
        for (int i = 0; i < (taa ? 8 : 1); ++i) {
            a = shoot(r, r3d, view, scene, {-1.0f, 0.0f, -1.0f});
            b = shoot(r, r3d, view, scene, {1.2f, 1.1f, 0.8f});
        }
        return std::pair{a, b};
    };
    const auto [lit_floor, lit_ball] = shots(scene_with(true, 1));
    const auto [probed_floor, probed_ball] = shots(scene_with(true, 0));
    const auto [plain_floor, plain_ball] = shots(scene_with(false, 1));
    std::cerr << (taa ? "taa " : "") << "floor lightmapped: " << lit_floor << " / by the probes: " << probed_floor
              << " / unbaked: " << plain_floor << "; ball: " << lit_ball << " / unbaked: " << plain_ball << "\n";
    assert(lit_floor.g > 100 && lit_floor.r < 30);
    assert(probed_floor.g > 100 && probed_floor.r < 30);
    assert(std::abs(lit_floor.g - probed_floor.g) < 40); // (the probes hold the same sky, from above)
    assert(lit_ball.g > 60 && lit_ball.r < 30);
    assert(plain_floor.r > 100 && plain_floor.g < 30);
    assert(plain_ball.r > 60 && plain_ball.g < 30);
    std::cout << "baked lighting: lightmap and probes" << (taa ? " (taa)" : "") << "\n";
}

// Temporal anti-aliasing over a retained table of lightmapped copies (the indexed velocity lightmap variant): frame
// after frame, with the camera moving, the picture the same copies streamed give.
void test_taa_retained_lightmaps(Renderer2D& r, Renderer3D& r3d) {
    if (!r3d.capabilities().temporal_aa)
        return;
    const MeshData3D floor = floor_data();
    const Mesh3D floor_mesh = r3d.create_mesh(floor).value_or({});
    BakedLighting3D baked = r3d.create_baked_lighting(green_bake(floor)).value_or({});
    if (!baked)
        return;
    View3D tabled = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    View3D streamed = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    assert(floor_mesh && tabled && streamed);
    Scene3D scene;
    scene.lights = dark();
    scene.lights.ambient = {0.3f, 0.0f, 0.0f};
    scene.taa.enabled = true;
    scene.baked_lighting = baked;
    // 40 draws of 7 copies (a colour each: 40 draws, 280 copies, enough for a table of the scene's).
    for (u32 d = 0; d < 40; ++d) {
        std::array<MeshInstance3D, 7> copies{};
        for (u32 i = 0; i < copies.size(); ++i)
            copies[i] = {.transform = Mat4f::translation({f32(i) * 4.2f - 12.6f, 0, f32(d) * -4.2f + 4}) *
                                      Mat4f::scaling({1, 1, 1}),
                         .lightmap = (d + i) % 3 == 0 ? 0u : 1u}; // (some lit by the probes instead)
        assert(scene.draw_instanced(floor_mesh, copies, {.color = Color::rgb(u8(150 + d), 255, 255), .roughness = 1}));
    }
    for (u32 frame = 0; frame < 8; ++frame) {
        scene.camera = Camera3D::look_at({0.3f * f32(frame), 6, 6}, {0, 0, -4}, 60);
        std::array<std::vector<u8>, 2> pixels;
        std::array<RenderDebugStats3D, 2> stats;
        for (u32 v = 0; v < 2; ++v) {
            scene.debug.retain_scene_instances = v == 0;
            r.clear(colors::black);
            assert(r3d.render(v == 0 ? tabled : streamed, scene));
            stats[v] = r3d.debug_stats();
            r.draw_texture((v == 0 ? tabled : streamed).texture(), rect);
            Vec2i size;
            assert(r.read_rgba(rect, pixels[v], size) && size == extent);
            r.present();
        }
        assert(pixels[0] == pixels[1]);
        assert(stats[1].direct_retained_instances == 0);
        if (frame >= 2)
            assert(stats[0].direct_retained_instances == 280);
    }
    std::cout << "baked lighting: retained lightmapped copies under temporal anti-aliasing\n";
}

// Merged draws with a bake (the materials' table): lightmapped floors and probe-lit boxes, a colour each, drawn as few
// draws give, frame after frame, the picture of the same draws drawn one by one; with and without temporal
// anti-aliasing (the main pass's velocity variants).
void test_merged_draws_with_bake(Renderer2D& r, Renderer3D& r3d) {
    const MeshData3D floor = floor_data();
    const Mesh3D floor_mesh = r3d.create_mesh(floor).value_or({});
    const Mesh3D box = r3d.create_mesh(meshes::box({0.6f, 0.6f, 0.6f})).value_or({});
    BakedLighting3D baked = r3d.create_baked_lighting(green_bake(floor)).value_or({});
    if (!baked)
        return;
    assert(floor_mesh && box);
    for (const bool taa : {false, true}) {
        if (taa && !r3d.capabilities().temporal_aa)
            continue;
        Scene3D scene;
        scene.lights = dark();
        scene.lights.ambient = {0.3f, 0.0f, 0.0f};
        scene.taa.enabled = taa;
        scene.baked_lighting = baked;
        for (u32 d = 0; d < 40; ++d) {
            std::array<MeshInstance3D, 7> copies{};
            for (u32 i = 0; i < copies.size(); ++i)
                copies[i] = {.transform = Mat4f::translation({f32(i) * 4.2f - 12.6f, 0, f32(d) * -4.2f + 4}),
                             .lightmap = (d + i) % 3 == 0 ? 0u : 1u};
            assert(
                scene.draw_instanced(floor_mesh, copies, {.color = Color::rgb(u8(150 + d), 255, 255), .roughness = 1}));
        }
        for (u32 b = 0; b < 60; ++b)
            assert(scene.draw(box, Mat4f::translation({f32(b % 10) * 2.5f - 11, 0.3f, f32(b / 10) * -3.0f}),
                              {.color = Color::rgb(255, u8(120 + 2 * b), 200), .roughness = 0.6f}));
        std::array<std::vector<std::vector<u8>>, 2> frames;
        std::array<u32, 2> merged{};
        for (u32 run = 0; run < 2; ++run) {
            scene.debug.cache_draw_commands = run == 0; // (off: no draw plan, each draw drawn apart)
            View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
            assert(view);
            for (u32 frame = 0; frame < 6; ++frame) {
                scene.camera = Camera3D::look_at({0.4f * f32(frame), 6, 6}, {0, 0, -4}, 60);
                r.clear(colors::black);
                assert(r3d.render(view, scene));
                merged[run] += r3d.debug_stats().main_merged_draws;
                r.draw_texture(view.texture(), rect);
                std::vector<u8> pixels;
                Vec2i size;
                assert(r.read_rgba(rect, pixels, size) && size == extent);
                r.present();
                frames[run].push_back(std::move(pixels));
            }
        }
        assert(merged[0] > 0 && merged[1] == 0);
        for (u32 frame = 0; frame < frames[0].size(); ++frame)
            assert(frames[0][frame] == frames[1][frame]);
    }
    std::cout << "baked lighting: merged draws as the draws one by one\n";
}

// Baked probes once a copy (Scene3D::baked_probes_per_copy): under a baked red lamp at one side, 280 small boxes take
// the probes' light at their middles; the picture is near the probes' at every pixel (not the same: no facing, no
// shift along the normal) and varies across the boxes; a retained table's copies (merged draws) and streamed copies
// find their own rows (the same picture to the bit); copies larger than a spacing take the probes at every pixel as
// before (the same picture as with none taken once a copy).
void test_probes_per_copy(Renderer2D& r, Renderer3D& r3d) {
    const MeshData3D floor = floor_data();
    const BakeSurface3D surfaces[] = {{.mesh = &floor}};
    Lights3D lights = dark();
    PointLightSource3D lamp{.position = {-2.5f, 1.0f, 0}, .color = {6, 0.5f, 0.3f}, .radius = 6};
    lamp.bake = LightBake3D::Baked;
    lights.points.push_back(lamp);
    LightBakeSettings3D settings;
    settings.texels_per_unit = 4;
    settings.samples = 16;
    settings.bounces = 1;
    settings.probe_area = {{-3, -1, -3}, {3, 3, 3}};
    settings.probe_samples = 64;
    BakeSky3D sky;
    sky.above = sky.below = {0.05f, 0.05f, 0.08f};
    auto data = bake_lighting(surfaces, lights, sky, settings);
    assert(data.ok());
    BakedLighting3D baked = r3d.create_baked_lighting(*data).value_or({});
    if (!baked)
        return;
    const Mesh3D small = r3d.create_mesh(meshes::box({0.4f, 0.4f, 0.4f})).value_or({});
    const Mesh3D large = r3d.create_mesh(meshes::box({2.6f, 0.4f, 2.6f})).value_or({});
    View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    assert(small && large && view);
    const auto scene_of = [&](bool big) {
        Scene3D scene;
        scene.lights = dark();
        scene.lights.points.push_back(lamp); // (Baked: in the bake, not drawn)
        scene.baked_lighting = baked;
        scene.camera = Camera3D::look_at({0, 6, 4.5f}, {0, 0, -0.3f}, 60);
        if (big) {
            assert(scene.draw(large, Mat4f::translation({-1.4f, 0.2f, 0}), {.color = colors::white, .roughness = 1}));
            assert(scene.draw(large, Mat4f::translation({1.4f, 0.2f, 0}), {.color = colors::white, .roughness = 1}));
            return scene;
        }
        for (u32 d = 0; d < 40; ++d) {
            std::array<MeshInstance3D, 7> copies{};
            for (u32 i = 0; i < copies.size(); ++i)
                copies[i] = {.transform = Mat4f::translation(
                                 {f32(i) * 0.8f - 2.4f, 0.2f, f32(d % 8) * 0.7f - 2.5f + 0.05f * f32(d / 8)})};
            assert(scene.draw_instanced(small, copies, {.color = Color::rgb(255, 255, u8(200 + d)), .roughness = 1}));
        }
        return scene;
    };
    const auto shoot = [&](Scene3D& scene) {
        std::vector<u8> pixels;
        for (u32 frame = 0; frame < 3; ++frame) { // (the third: the scene's table made and merged)
            r.clear(colors::black);
            assert(r3d.render(view, scene));
            r.draw_texture(view.texture(), rect);
            Vec2i size;
            assert(r.read_rgba(rect, pixels, size) && size == extent);
            r.present();
        }
        return pixels;
    };
    Scene3D boxes = scene_of(false);
    boxes.baked_probes_per_copy = 0;
    const std::vector<u8> per_pixel = shoot(boxes);
    boxes.baked_probes_per_copy = 1;
    const std::vector<u8> per_copy = shoot(boxes);
    const RenderDebugStats3D stats = r3d.debug_stats();
    assert(stats.direct_retained_instances == 280 && stats.main_merged_draws > 0);
    boxes.debug.retain_scene_instances = false;
    const std::vector<u8> streamed = shoot(boxes);
    assert(r3d.debug_stats().direct_retained_instances == 0 && r3d.debug_stats().probe_copy_rows >= 280);
    assert(streamed == per_copy);
    double difference = 0;
    u32 lit = 0, red_min = 255, red_max = 0;
    for (std::size_t i = 0; i < per_copy.size(); i += 4) {
        difference += std::abs(int(per_copy[i]) - int(per_pixel[i]));
        if (per_copy[i + 2] > 0) { // (a box: the background is black)
            ++lit;
            red_min = std::min<u32>(red_min, per_copy[i]);
            red_max = std::max<u32>(red_max, per_copy[i]);
        }
    }
    difference /= double(per_copy.size() / 4);
    std::cerr << "probes per copy: mean red difference " << difference << ", red " << red_min << " to " << red_max
              << " over " << lit << " pixels\n";
    assert(per_copy != per_pixel && difference < 6.0 && red_max - red_min > 60);
    Scene3D big = scene_of(true);
    big.baked_probes_per_copy = 0;
    const std::vector<u8> big_per_pixel = shoot(big);
    big.baked_probes_per_copy = 1;
    assert(shoot(big) == big_per_pixel);
    std::cout << "baked lighting: probes once a copy\n";
}

// A Baked lamp over the floor is not drawn with the bake (whose lightmap does not have it: the floor stays as baked);
// Mixed, it is drawn; without the bake, Baked or not, it is drawn. The sun alike.
void test_baked_lights_not_drawn(Renderer2D& r, Renderer3D& r3d) {
    View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    const MeshData3D floor = floor_data();
    const Mesh3D floor_mesh = r3d.create_mesh(floor).value_or({});
    BakedLighting3D baked = r3d.create_baked_lighting(green_bake(floor)).value_or({});
    if (!baked)
        return;
    const auto shot = [&](bool bake, LightBake3D lamp_mode, LightBake3D sun_mode, bool lamp, bool sun) {
        Scene3D scene;
        scene.lights = dark();
        if (lamp) {
            PointLightSource3D light;
            light.position = {0, 1, 0};
            light.color = {0, 0, 8};
            light.radius = 6;
            light.bake = lamp_mode;
            scene.lights.points.push_back(light);
        }
        if (sun) {
            scene.lights.sun.direction = {0, 1, 0};
            scene.lights.sun.color = {0, 0, 2};
            scene.lights.sun.bake = sun_mode;
        }
        scene.camera = Camera3D::look_at({0, 5, 3}, {0, 0, 0}, 50);
        if (bake)
            scene.baked_lighting = baked;
        const MeshInstance3D copy{.transform = Mat4f::identity(), .lightmap = 1};
        assert(scene.draw_instanced(floor_mesh, std::span{&copy, 1}, {.color = colors::white, .roughness = 1.0f}));
        return shoot(r, r3d, view, scene, {0, 0, 0});
    };
    const Rgb none = shot(true, LightBake3D::Baked, LightBake3D::Baked, false, false);
    const Rgb baked_lamp = shot(true, LightBake3D::Baked, LightBake3D::Baked, true, false);
    const Rgb mixed_lamp = shot(true, LightBake3D::Mixed, LightBake3D::Baked, true, false);
    const Rgb realtime_lamp = shot(true, LightBake3D::Realtime, LightBake3D::Baked, true, false);
    const Rgb unbaked_lamp = shot(false, LightBake3D::Baked, LightBake3D::Baked, true, false);
    const Rgb baked_sun = shot(true, LightBake3D::Baked, LightBake3D::Baked, false, true);
    const Rgb mixed_sun = shot(true, LightBake3D::Baked, LightBake3D::Mixed, false, true);
    std::cerr << "lamp: none " << none << " / baked " << baked_lamp << " / mixed " << mixed_lamp << " / realtime "
              << realtime_lamp << " / unbaked " << unbaked_lamp << "; sun: baked " << baked_sun << " / mixed "
              << mixed_sun << "\n";
    assert(std::abs(baked_lamp.b - none.b) < 4 && std::abs(baked_lamp.g - none.g) < 4);
    assert(mixed_lamp.b > none.b + 60 && realtime_lamp.b > none.b + 60 && unbaked_lamp.b > 60);
    assert(std::abs(baked_sun.b - none.b) < 4);
    assert(mixed_sun.b > none.b + 60);
    std::cout << "baked lighting: Baked lights not drawn, Mixed and Realtime drawn\n";
}

// A bake made by hand: its page red on the left half, blue on the right, its probes green. The lightmapped floor shows
// the page where its lightmap UVs fall (one side red, the other blue), the same floor without a placement the probes'
// green; the second of two pages (another layer) is read for a placement on it.
void test_lightmap_texels(Renderer2D& r, Renderer3D& r3d) {
    View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    const Mesh3D floor_mesh = r3d.create_mesh(floor_data()).value_or({});
    BakedLightingData3D data;
    for (int p = 0; p < 2; ++p) {
        LightmapPage3D page;
        page.size = {16, p == 0 ? 16 : 8};
        for (int y = 0; y < page.size.y; ++y)
            for (int x = 0; x < page.size.x; ++x) {
                const bool left = x < page.size.x / 2;
                const LinearRgb c = p == 1 ? LinearRgb{0.5f, 0.5f, 0.5f}
                                    : left ? LinearRgb{0.5f, 0, 0}
                                           : LinearRgb{0, 0, 0.5f};
                page.rgb.insert(page.rgb.end(), {c.r, c.g, c.b});
            }
        data.pages.push_back(std::move(page));
    }
    data.placements.push_back({0, {1, 1, 0, 0}});
    data.placements.push_back({1, {1, 1, 0, 0}});
    data.probes.area = {{-3, -1, -3}, {3, 3, 3}};
    data.probes.count = {2, 2, 2};
    for (int i = 0; i < 8; ++i)
        data.probes.sh.insert(data.probes.sh.end(), {0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0});
    BakedLighting3D baked = r3d.create_baked_lighting(data).value_or({});
    if (!baked)
        return;
    // A surface shader that changes nothing (Material3D::surface): its own baked variants read the same.
    const std::filesystem::path source = std::filesystem::temp_directory_path() / "kin_baked_surface.surface.glsl";
    {
        std::ofstream out(source);
        out << "void kin_surface(inout KinSurface s) {}\n";
    }
    const SurfaceShader3D surface = r3d.compile_surface_shader(source).value_or({});
    std::filesystem::remove(source);
    Material3D material{.color = colors::white, .roughness = 1.0f};
    const auto shot = [&](u32 lightmap, Vec3f at) {
        Scene3D scene;
        scene.lights = dark();
        scene.camera = Camera3D::look_at({0, 6, 0.01f}, {0, 0, 0}, 50);
        scene.baked_lighting = baked;
        const MeshInstance3D copy{.transform = Mat4f::identity(), .lightmap = lightmap};
        assert(scene.draw_instanced(floor_mesh, std::span{&copy, 1}, material));
        return shoot(r, r3d, view, scene, at);
    };
    const Rgb a = shot(1, {-1.5f, 0, 0}), b = shot(1, {1.5f, 0, 0});
    const Rgb probes = shot(0, {0, 0, 0}), grey = shot(2, {1.5f, 0, 0});
    std::cerr << "page halves: " << a << " / " << b << "; probes: " << probes << "; second page: " << grey << "\n";
    const auto red = [](Rgb c) { return c.r > 120 && c.g < 20 && c.b < 20; };
    const auto blue = [](Rgb c) { return c.b > 120 && c.g < 20 && c.r < 20; };
    assert((red(a) && blue(b)) || (blue(a) && red(b)));
    assert(probes.g > 120 && probes.r < 20 && probes.b < 20);
    assert(grey.r > 120 && std::abs(grey.r - grey.g) < 8 && std::abs(grey.g - grey.b) < 8);
    std::cout << "baked lighting: the page's texels where the lightmap UVs fall\n";
    if (!surface) {
        std::cout << "baked lighting: surface shaders skipped (no glslc)\n";
        return;
    }
    material.surface = surface;
    const Rgb sa = shot(1, {-1.5f, 0, 0}), sb = shot(1, {1.5f, 0, 0}), sp = shot(0, {0, 0, 0});
    std::cerr << "surface: page halves " << sa << " / " << sb << "; probes " << sp << "\n";
    assert(sa.r == a.r && sa.b == a.b && sb.r == b.r && sb.b == b.b && sp.g == probes.g);
    std::cout << "baked lighting: surface shaders read the bake\n";

    // Custom shaders made to read it (KIN_BAKED_LIGHT): kin_lit's diffuse light is the bake's, kin_baked_light gives
    // it; their own extra inputs start at 14.
    const auto custom = [&](const char* body) {
        const std::filesystem::path file = std::filesystem::temp_directory_path() / "kin_baked_custom.frag.glsl";
        {
            std::ofstream out(file);
            out << "#version 450 core\n#define KIN_BAKED_LIGHT\n#include \"kin_material.inc.glsl\"\n" << body;
        }
        auto made = r3d.compile_material_shader(file);
        std::filesystem::remove(file);
        assert(made.ok());
        return *made;
    };
    material.surface = {};
    material.shader = custom("void main() { vec4 b = kin_base_color();\n"
                             "FragColor = kin_output(kin_lit(b.rgb, kin_normal(), 0.0, 1.0, 1.0), b.a); }\n");
    const Rgb ca = shot(1, {-1.5f, 0, 0}), cb = shot(1, {1.5f, 0, 0}), cp = shot(0, {0, 0, 0});
    material.shader = custom("void main() { vec3 light; float share;\n"
                             "kin_baked_light(kin_normal(), light, share); FragColor = kin_output(light, 1.0); }\n");
    const Rgb da = shot(1, {-1.5f, 0, 0}), dp = shot(0, {0, 0, 0});
    // With an input of its own at 14: a half-grey picture times the bake.
    material.shader = custom("layout(set = 2, binding = 14) uniform sampler2D tint;\n"
                             "void main() { vec3 light; float share; kin_baked_light(kin_normal(), light, share);\n"
                             "FragColor = kin_output(light * texture(tint, vec2(0.5)).rgb, 1.0); }\n");
    const u8 half_grey[4] = {128, 128, 128, 255};
    const Texture tint = r.create_texture_from_rgba(half_grey, 1, 1);
    const std::array textures{tint};
    auto inputs = r3d.create_material_inputs(material.shader, textures, {});
    assert(inputs.ok());
    material.inputs = *inputs;
    const Rgb ea = shot(1, {-1.5f, 0, 0});
    std::cerr << "custom: kin_lit " << ca << " / " << cb << " / probes " << cp << "; kin_baked_light " << da << " / "
              << dp << "; with an input " << ea << "\n";
    assert(std::abs(ca.r - a.r) <= 2 && ca.b == a.b && std::abs(cb.b - b.b) <= 2 && cb.r == b.r && cp.g > 150);
    assert(std::abs(da.r - std::max(a.r, a.b)) < 12 || std::abs(da.b - std::max(a.r, a.b)) < 12);
    assert(dp.g > 150 && dp.r < 10);
    assert((ea.r > 60 && ea.r < da.r - 30) || (ea.b > 60 && ea.b < da.b - 30));
    std::cout << "baked lighting: custom shaders read the bake\n";
}

// The probes' visibility on the GPU: a closed dark room under a white sky, the probe grid straddling its walls (the
// walls baked, not drawn). A floor inside, lit by the probes, stays dark by the wall; with the probes' visibility left
// out it is lit through it.
void test_probes_through_walls(Renderer2D& r, Renderer3D& r3d) {
    View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    const Mesh3D floor_mesh = r3d.create_mesh(meshes::plane({3.6f, 3.6f})).value_or({});
    std::vector<MeshData3D> walls;
    std::vector<BakeSurface3D> surfaces;
    const Vec3f normals[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const Vec3f& n : normals) {
        MeshData3D wall = meshes::plane({4, 4});
        // The plane faces +y: turned to face -n (into the room), moved out along n.
        const Vec3f in = -n;
        const Vec3f axis = std::fabs(in.y) > 0.9f ? Vec3f{1, 0, 0} : normalize(cross({0, 1, 0}, in));
        const f32 angle = std::fabs(in.y) > 0.9f ? (in.y > 0 ? 0.0f : 180.0f)
                                                 : std::acos(std::clamp(in.y, -1.0f, 1.0f)) * 180.0f / 3.14159265f;
        walls.push_back(wall);
        surfaces.push_back({.transform = Mat4f::translation(n * 2.0f) * Mat4f::rotation(Quatf::axis_angle(axis, angle)),
                            .albedo = {0, 0, 0},
                            .lightmapped = false,
                            .double_sided = true});
    }
    for (std::size_t i = 0; i < 6; ++i)
        surfaces[i].mesh = &walls[i];
    BakeSky3D sky;
    sky.above = sky.below = {1, 1, 1};
    LightBakeSettings3D settings;
    settings.probe_area = {{-3.5f, -3.5f, -3.5f}, {3.5f, 3.5f, 3.5f}};
    settings.probe_spacing = 1.0f;
    settings.probe_samples = 512;
    auto data = bake_lighting(surfaces, dark(), sky, settings);
    assert(data.ok());
    const auto shot = [&](const BakedLightingData3D& bake) {
        BakedLighting3D baked = r3d.create_baked_lighting(bake).value_or({});
        assert(baked);
        Scene3D scene;
        scene.lights = dark();
        scene.camera = Camera3D::look_at({-1.0f, 1.9f, 0.3f}, {-1.7f, 0.0f, 0.3f}, 60);
        scene.baked_lighting = baked;
        assert(scene.draw(floor_mesh, Mat4f::translation({0, 0.3f, 0}), {.color = colors::white, .roughness = 1.0f}));
        return shoot(r, r3d, view, scene, {-1.7f, 0.3f, 0.3f});
    };
    const Rgb seen = shot(*data);
    BakedLightingData3D blind = *data;
    blind.probes.visibility.clear();
    const Rgb leaked = shot(blind);
    std::cerr << "by the wall: " << seen << " / without the probes' visibility: " << leaked << "\n";
    assert(seen.r < 40 && leaked.r > seen.r + 40);
    std::cout << "baked lighting: no probe light through walls\n";
}

// Refusals: a placement on a page the bake has not, a probe grid whose values do not match.
// Terrain (kin's terrain surface, its vertices moved by the height map) under a bake whose probes are green and a
// Baked sun: lit by the probes, the sun not drawn on it; without the bake, the sun's.
void test_terrain(Renderer2D& r, Renderer3D& r3d) {
    if (!shader_compiler_available()) {
        std::cout << "baked lighting: terrain skipped (no glslc)\n";
        return;
    }
    const SurfaceShader3D surface = compile_terrain_surface(r3d).value_or({});
    assert(surface);
    const TerrainDesc3D desc{.samples = {33, 33}, .spacing = 0.5f, .min_height = 0.0f, .max_height = 4.0f};
    const std::vector<u16> heights(33 * 33, u16(65535 / 4)); // flat, at 1
    Terrain3D terrain = Terrain3D::create(r3d, surface, desc, heights).value_or({});
    assert(terrain.valid());
    terrain.set_look({.color = {1, 1, 1}, .roughness = 1.0f});
    BakedLightingData3D data;
    data.probes.area = {{0, 0, 0}, {16, 4, 16}};
    data.probes.count = {2, 2, 2};
    for (int i = 0; i < 8; ++i)
        data.probes.sh.insert(data.probes.sh.end(), {0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0});
    BakedLighting3D baked = r3d.create_baked_lighting(data).value_or({});
    assert(baked);
    View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    const auto shot = [&](bool bake) {
        Scene3D scene;
        scene.lights = dark();
        scene.lights.sun.direction = {0, 1, 0};
        scene.lights.sun.color = {0, 0, 2};
        scene.lights.sun.bake = LightBake3D::Baked;
        scene.camera = Camera3D::look_at({8, 6, 8.01f}, {8, 1, 8}, 50);
        if (bake)
            scene.baked_lighting = baked;
        assert(terrain.draw(scene));
        return shoot(r, r3d, view, scene, {8, 1, 8});
    };
    const Rgb with = shot(true), without = shot(false);
    std::cerr << "terrain: baked " << with << " / unbaked " << without << "\n";
    assert(with.g > 100 && with.r < 20 && with.b < 20);
    assert(without.b > 100 && without.g < 20);
    std::cout << "baked lighting: terrain reads the probes\n";
}

void test_refusals(Renderer3D& r3d) {
    BakedLightingData3D bad;
    bad.placements.push_back({3, {0.5f, 0.5f, 0, 0}});
    assert(!r3d.create_baked_lighting(bad).ok());
    BakedLightingData3D probes;
    probes.probes.count = {2, 2, 2};
    probes.probes.sh.resize(5);
    assert(!r3d.create_baked_lighting(probes).ok());
    std::cout << "baked lighting: refusals\n";
}

} // namespace

// Decals on a baked floor take the bake's light (a Baked lamp's is nowhere else); warm_up makes the pipelines a baked
// scene's first frame draws with; a bake leaves nothing for the GI to do; light through a thick thing is not a Baked
// sun's.
void test_bake_meets(Renderer2D& r, Renderer3D& r3d) {
    MeshData3D data = floor_data();
    const BakedLightingData3D baked = green_bake(data);
    const Mesh3D floor = r3d.create_mesh(data).value_or({});
    const Mesh3D ball = r3d.create_mesh(meshes::sphere(0.5f, 24, 12)).value_or({});
    const BakedLighting3D bake = r3d.create_baked_lighting(baked).value_or({});
    std::vector<u8> white(16 * 4, 255);
    const Texture paper = r.create_texture_from_rgba(white.data(), {4, 4});
    assert(floor && ball && bake && paper);
    const auto scene_of = [&](bool decal) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 4, 3}, {0, 0, 0}, 60);
        scene.lights = dark();
        scene.baked_lighting = bake;
        const MeshInstance3D copy{.lightmap = 1};
        assert(scene.draw_instanced(floor, std::span(&copy, 1), {.color = Color::rgb(90, 90, 90)}));
        assert(scene.draw(ball, Mat4f::translation({1, 0.5f, 0}), {.color = Color::rgb(200, 200, 200)}));
        if (decal)
            assert(scene.draw_decal({.transform = Mat4f::trs({-0.5f, 0, 0.5f}, {}, {1, 1, 1}), .texture = paper}));
        return scene;
    };
    const bool decals = r3d.capabilities().decals;
    for (const bool taa : {false, true}) {
        if (taa && !r3d.capabilities().temporal_aa)
            continue;
        View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
        Scene3D scene = scene_of(decals);
        scene.taa.enabled = taa;
        assert(r3d.warm_up(view, scene));
        const Rgb on = shoot(r, r3d, view, scene, {-0.5f, 0, 0.5f});
        const u32 made = r3d.debug_stats().pipelines_made;
        const Rgb beside = shoot(r, r3d, view, scene, {-1.5f, 0, 0.5f});
        std::cerr << "baked lighting (taa " << taa << "): a white decal " << on << ", the floor beside it " << beside
                  << "; " << made << " pipelines made by the first frame after warm_up\n";
        assert(!decals || (on.g > beside.g + 15 && on.r < 30));
        assert(made == 0);
    }
    if (r3d.capabilities().global_illumination) {
        View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
        Scene3D scene = scene_of(false);
        scene.global_illumination.enabled = true;
        scene.global_illumination.area = {{-4, -2, -4}, {4, 4, 4}};
        (void)shoot(r, r3d, view, scene, {0, 0, 0});
        const u32 with_bake = r3d.debug_stats().gi_dispatches;
        scene.baked_lighting = {};
        (void)shoot(r, r3d, view, scene, {0, 0, 0});
        std::cerr << "baked lighting: GI dispatches " << with_bake << " with a bake, "
                  << r3d.debug_stats().gi_dispatches << " without\n";
        assert(with_bake == 0 && r3d.debug_stats().gi_dispatches > 0);
    }
    if (r3d.capabilities().subsurface) {
        View3D view = r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = true}).value_or({});
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 0.5f, 3}, {0, 0.5f, 0}, 60);
        scene.lights = dark();
        scene.lights.sun.direction = {0, 0, -1}; // behind the ball
        scene.lights.sun.color = {4, 4, 4};
        scene.lights.sun.bake = LightBake3D::Baked;
        scene.baked_lighting = bake;
        assert(scene.draw(ball, Mat4f::translation({0, 0.5f, 0}),
                          {.color = colors::white,
                           .subsurface = 1,
                           .subsurface_radius = {0.3f, 0.02f, 0.02f},
                           .subsurface_transmission = true,
                           .subsurface_thickness = 0.005f}));
        const Rgb through = shoot(r, r3d, view, scene, {0, 0.5f, 0.5f});
        std::cerr << "baked lighting: a Baked sun through a thin thing " << through << '\n';
        assert(through.r < 25);
    }
    std::cout << "baked lighting: decals, warm_up, GI and transmission\n";
}

int main() {
    App app;
    auto& window = app.create_window({.title = "baked lighting", .width = 160, .height = 120, .hidden = true});
    Renderer2D r{make_render_backend(window, false, true)};
    Renderer3D r3d{r};
    const bool require = std::getenv("KIN_REQUIRE_GPU_TESTS") != nullptr;
    if (!r3d.available())
        return require ? 1 : 77;
    test_refusals(r3d);
    test_lightmap_texels(r, r3d);
    test_lightmap_and_probes(r, r3d, false);
    test_lightmap_and_probes(r, r3d, true);
    test_baked_lights_not_drawn(r, r3d);
    test_probes_through_walls(r, r3d);
    test_terrain(r, r3d);
    test_bake_meets(r, r3d);
    test_taa_retained_lightmaps(r, r3d);
    test_merged_draws_with_bake(r, r3d);
    test_probes_per_copy(r, r3d);
}
