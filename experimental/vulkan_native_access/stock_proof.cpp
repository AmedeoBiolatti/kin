#include "bridge.h"
#include "gpu_renderer2d_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/renderer/shader_compiler.hpp>
#include <limits>

using namespace kin;
using namespace kin::gpu;
namespace {
void check(bool value, const std::string& message) {
    if (!value)
        throw std::runtime_error(message + ": " + SDL_GetError());
}
struct Fixture {
    Window& window;
    std::unique_ptr<IRenderer2DBackend> initial;
    GpuRenderer2DBackend* gpu;
    Renderer2D renderer;
    Renderer3D raster;
    Mesh3D receiver, blocker;
    Scene3D scene;
    Material3D material;
    const Mat4f face = Mat4f::rotation_x(90);
    Fixture(App& app, bool native)
        : window(app.create_window({.title = "stock ray shadows", .width = 160, .height = 96, .hidden = true})),
          initial(make_render_backend(window, false, true, native)),
          gpu(dynamic_cast<GpuRenderer2DBackend*>(initial.get())), renderer(std::move(initial)), raster(renderer) {
        check(gpu, "stock proof GPU renderer");
        receiver = raster.create_mesh(meshes::plane({6, 3})).value_or({});
        blocker = raster.create_mesh(meshes::plane({1.2f, .8f})).value_or({});
        check(receiver && blocker, "stock meshes");
        scene.camera = Camera3D::look_at({0, 0, 6}, {}, 40);
        scene.camera.z_far = 30;
        scene.lights.sun = {.direction = {2, 0, 1}, .color = {.7f, 0, 0}};
        scene.lights.fill = {.direction = {0, 0, 1}, .color = {0, .2f, 0}};
        scene.lights.ambient = {.05f, .05f, .05f};
        scene.lights.shadow_area = {{-4, -3, -1}, {6, 3, 4}};
        scene.lights.shadow_resolution = 256;
        scene.lights.ray_query_shadow.enabled = true;
        material.double_sided = true;
        material.roughness = 1;
        material.set_emission({0, 0, .12f});
        populate();
    }
    void populate(Blend3D blend = Blend3D::Opaque) {
        scene.clear();
        check(bool(scene.draw(receiver, face, material)), "stock receiver submission");
        auto caster = material;
        caster.blend = blend;
        check(bool(scene.draw(blocker, Mat4f::translation({4, .6f, 2}) * face, caster)), "stock caster submission");
    }
    std::vector<u8> picture(View3D& view) {
        check(bool(raster.render(view, scene)), "stock render");
        return pixels(view);
    }
    std::vector<u8> pixels(View3D& view) {
        auto target = renderer.create_render_target(view.size());
        std::vector<u8> pixels;
        {
            auto scope = renderer.scoped_render_target(target);
            renderer.clear(colors::black);
            renderer.draw_texture(view.texture(), {0, 0, float(view.size().x), float(view.size().y)});
            Vec2i actual;
            check(renderer.read_rgba({0, 0, float(view.size().x), float(view.size().y)}, pixels, actual) &&
                      actual == view.size(),
                  "stock pixels");
        }
        renderer.present();
        return pixels;
    }
};
void check_reflections(Fixture& f, bool native) {
    // The camera looks straight at a polished wall. The lamp is entirely behind the eye.
    f.scene.lights.ray_query_shadow.enabled = false;
    f.scene.camera = Camera3D::look_at({0, 0, 6}, {}, 40);
    f.scene.taa.enabled = false;
    f.scene.lights.sun.color = f.scene.lights.fill.color = f.scene.lights.ambient = {0, 0, 0};
    f.scene.ssr.enabled = true;
    auto view = f.raster.create_view({160, 96}, {.samples = 1}).value_or({});
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    mirror.double_sided = true;
    Material3D lamp;
    lamp.double_sided = true;
    lamp.native_emission_group = Material3D::EmissionGroup::A;
    lamp.set_emission({1, 0, 0});
    const auto submit = [&](float x = 0) {
        f.scene.clear();
        check(bool(f.scene.draw(f.receiver, f.face, mirror)), "mirror receiver");
        check(bool(f.scene.draw(f.blocker, Mat4f::translation({x, 0, 8}) * f.face, lamp)), "offscreen lamp");
    };
    const auto center = [&](const auto& pixels, int c) {
        return pixels[(view.size().y / 2 * view.size().x + view.size().x / 2) * 4 + c];
    };
    submit();
    const auto ordinary = f.picture(view);
    check(center(ordinary, 0) < 8, "SSR cannot see behind the eye");
    f.scene.ssr.native_ray_query = true;
    const auto reflected = f.picture(view);
    const auto& stats = f.raster.debug_stats();
    if (!native) {
        check(!stats.ray_reflections_active && !stats.ray_reflections_fallback.empty() && stats.ssr_traces == 1 &&
                  reflected == ordinary, "unavailable device keeps SSR");
        return;
    }
    check(stats.ray_reflections_active && !stats.ray_reflections_shared && stats.ssr_traces == 0,
          "native reflections selected: " + stats.ray_reflections_fallback);
    check(center(reflected, 0) > 160 && center(reflected, 1) < 8, "mirror sees offscreen emission");
    lamp.set_emission({0, 1, 0});
    submit();
    auto green = f.picture(view);
    check(center(green, 1) > 160 && center(green, 0) < 8 && stats.ray_reflections_blas_builds == 2 &&
              stats.ray_reflections_tlas_builds == 1, "current emission without rebuilding geometry");
    f.scene.ssr.max_distance = 4;
    check(center(f.picture(view), 1) < 8 && stats.ray_reflections_active, "distance-limited miss");
    f.scene.ssr.max_distance = 40;
    submit(3);
    check(center(f.picture(view), 1) < 8, "moved lamp leaves the center");
    submit();
    check(bool(f.raster.resize(view, {161, 97})), "resize mirror view");
    check(center(f.picture(view), 1) > 160 && stats.ray_reflections_active, "first frame after odd-sized resize");
    lamp.receives_shadow = false;
    submit();
    const auto fallback = f.picture(view);
    check(!stats.ray_reflections_active && stats.ssr_traces == 1 && !stats.ray_reflections_fallback.empty(),
          "unsupported material uses warm SSR");
    f.scene.ssr.native_ray_query = false;
    check(f.picture(view) == fallback, "ordinary SSR matches fallback");
    lamp.receives_shadow = true;
    submit();
    f.scene.ssr.native_ray_query = true;
    f.scene.ssr.max_native_bytes = 1;
    check(f.picture(view) == fallback && !stats.ray_reflections_active && !stats.ray_reflections_fallback.empty(),
          "exhausted native budget keeps SSR");

    // A crowd out of the mirror's sight: past the smallest arena's 2,048 copies a larger one takes over, past 16,384 the
    // view keeps SSR, and a small scene comes back.
    f.scene.ssr.max_native_bytes = 128ull << 20;
    const auto crowd = [&](u32 count) {
        submit();
        auto copies = f.scene.add_instances(f.blocker, count, lamp).value_or({});
        check(copies.size() == count, "crowd");
        for (u32 i = 0; i < count; ++i)
            copies[i].transform = Mat4f::translation({40.f + float(i % 128), float(i / 128), 8}) * f.face;
        return f.picture(view);
    };
    u64 small_bytes = 0;
    for (const u32 count : {2046u, 2047u, 6000u, 16382u}) {
        check(center(crowd(count), 1) > 160 && stats.ray_reflections_active,
              "mirror with a crowd of " + std::to_string(count) + ": " + stats.ray_reflections_fallback);
        if (count == 2046)
            small_bytes = stats.ray_reflections_native_bytes;
        else
            check(stats.ray_reflections_native_bytes > small_bytes, "a crowd needs a larger arena");
    }
    check(crowd(16383) == fallback && !stats.ray_reflections_active && !stats.ray_reflections_fallback.empty(),
          "a crowd past the limit keeps SSR");
    submit();
    check(center(f.picture(view), 1) > 160 && stats.ray_reflections_active, "a small scene after a crowd");

    // Queue three cameras before submission. The first two share the pending TLAS but have different
    // material uploads. Moving the lamp for the third needs a new TLAS over the same pending meshes.
    {
        f.scene.ssr.max_native_bytes = 32ull << 20;
        auto first = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
        auto second = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
        auto third = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
        check(bool(f.raster.render(first, f.scene)) && stats.ray_reflections_active, "first reflection camera");
        lamp.set_emission({1, 0, 0});
        submit();
        check(bool(f.raster.render(second, f.scene)) && stats.ray_reflections_active, "second reflection camera");
        submit(3);
        check(center(f.picture(third), 0) < 8 && stats.ray_reflections_active, "third camera sees moved lamp");
        const auto first_pixels = f.pixels(first);
        const auto second_pixels = f.pixels(second);
        check(center(first_pixels, 1) > 160 && center(first_pixels, 0) < 8 && center(second_pixels, 0) > 160 &&
                  center(second_pixels, 1) < 8,
              "shared reflection geometry preserves per-camera material uploads");
        check(center(f.picture(first), 0) < 8 && stats.ray_reflections_active && !stats.ray_reflections_shared &&
                  stats.ray_reflections_blas_builds == 2 && stats.ray_reflections_tlas_builds == 2,
              "three views build two meshes once and two distinct instance lists");
        // More in-flight cameras than one arena can hold must still get independent native dispatches.
        std::vector<View3D> cameras;
        for (int i = 0; i < 10; ++i) {
            cameras.push_back(f.raster.create_view({64, 48}, {.samples = 1}).value_or({}));
            check(bool(f.raster.render(cameras.back(), f.scene)) && stats.ray_reflections_active,
                  "reflection recording capacity across cameras");
        }
        f.scene.ssr.max_native_bytes = 1;
        f.picture(view);
        check(!stats.ray_reflections_active && stats.ssr_traces == 1, "another camera cannot bypass its budget");
        lamp.set_emission({0, 1, 0});
        submit();
    }

    // A native gather and reflection dispatch can consume the same build before the frame is submitted.
    auto& gi = f.scene.global_illumination;
    gi.enabled = true;
    gi.area = {{-3, -2, -1}, {3, 2, 9}};
    gi.cell = .5f;
    gi.levels = 1;
    gi.side = gi.height = 32;
    gi.emitters = GiEmitters3D::Probes;
    gi.probes.rays = 16;
    gi.probes.per_render = 128;
    gi.probes.native_ray_query = gi.probes.native_adaptive_history = true;
    check(center(f.picture(view), 1) > 160 && stats.ray_reflections_shared && stats.ray_gi_active,
          "native GI and reflections share a first build: " + stats.ray_reflections_fallback);
    lamp.emissive = 0;
    submit();
    check(center(f.picture(view), 1) < 8 && stats.ray_reflections_shared && stats.ray_gi_tlas_builds == 1 &&
              stats.ray_reflections_native_bytes == stats.ray_gi_native_bytes,
          "mirror reflects the current lamp while GI keeps a reference");
    f.scene.ssr.max_native_bytes = 32ull << 20;
    f.scene.taa.enabled = true;
    lamp.set_emission({1, 0, 0});
    submit();
    // The lender's last native scene still has the lamp switched off. Borrow only its diffuse lighting.
    {
        auto glossy = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
        f.scene.ssr.native_glossy = true;
        check(bool(f.raster.render(glossy, f.scene, view)) && stats.gi_resolved && !stats.ray_gi_active &&
                  !stats.ray_reflections_shared && stats.ray_glossy_active && center(f.pixels(glossy), 0) > 160,
              "borrowed native GI preserves the reflection camera's current emission");
        f.scene.ssr.native_glossy = false;
    }
    gi.enabled = false;
    for (int i = 0; i < 3; ++i) {
        const auto jittered = f.picture(view);
        check(stats.ray_reflections_active && !stats.ray_reflections_shared && stats.taa_dispatches &&
                  center(jittered, 0) > 160, "mirror uses jittered depth and velocity prepass normals");
    }
    f.scene.ssr.native_glossy = true;
    view.reset_history();
    const auto sharp = f.picture(view);
    check(stats.ray_glossy_active && !stats.ray_glossy_history && center(sharp, 0) > 160,
          "glossy path retains a sharp mirror");
    // Sample all four corners of a quad on each rotation, including on an odd-sized view.
    const auto check_patch = [&](const auto& pixels, int minimum) {
        for (u32 y = view.size().y / 2 - 1; y <= view.size().y / 2 + 1; ++y)
            for (u32 x = view.size().x / 2 - 1; x <= view.size().x / 2 + 1; ++x)
                check(pixels[(y * view.size().x + x) * 4] > minimum, "missing reflected light within a quad");
    };
    for (int i = 0; i < 4; ++i)
        check_patch(f.picture(view), 160);
    // A broad source fills the lobe. Untraced pixels must not count as misses
    // or the reflection will dim when the ray density drops after the reset.
    for (const float roughness : {.26f, .4f}) {
        mirror.roughness = roughness;
        f.scene.clear();
        check(bool(f.scene.draw(f.receiver, f.face, mirror)), "glossy receiver");
        check(bool(f.scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * f.face * Mat4f::scaling({80, 1, 80}), lamp)),
              "broad reflected source");
        view.reset_history();
        const auto first = f.picture(view);
        check(!stats.ray_glossy_history && center(first, 0) > 160, "cold reflection of a broad source");
        for (int i = 0; i < 8; ++i) {
            check_patch(f.picture(view), center(first, 0) - 25);
            check(stats.ray_glossy_history, "warm reflection of a broad source");
        }
    }
    // Under a still camera a pixel keeps its own history, as TAA's jitter moves: its steps rounded to whole pixels
    // would drag a nearly sharp reflection. The wall keeps every ray a hit, and so the history long.
    {
        Material3D wall = lamp;
        wall.set_emission({0, 0, 0});
        const auto row = [&](float roughness) {
            mirror.roughness = roughness;
            submit();
            check(bool(f.scene.draw(f.blocker, Mat4f::translation({0, 0, 12}) * f.face * Mat4f::scaling({80, 1, 80}), wall)),
                  "wall behind the lamp");
            view.reset_history();
            for (int i = 0; i < 63; ++i)
                (void)f.picture(view);
            const auto pixels = f.picture(view);
            std::vector<int> red;
            for (u32 x = 0; x < view.size().x; ++x)
                red.push_back(pixels[(view.size().y / 2 * view.size().x + x) * 4]);
            return red;
        };
        const bool frozen = std::exchange(f.scene.debug.freeze_jitter, false);
        const auto crisp = row(0), nearly = row(.07f);
        f.scene.debug.freeze_jitter = frozen;
        int smear = 0;
        for (std::size_t x = 0; x < crisp.size(); ++x)
            smear += std::abs(nearly[x] - crisp[x]);
        check(stats.ray_glossy_history && nearly[nearly.size() / 2] > 220 && smear < 900,
              "a nearly sharp reflection stays in place, smear " + std::to_string(smear));
    }
    mirror.roughness = .32f;
    submit();
    view.reset_history();
    for (int i = 0; i < 24; ++i) {
        const auto blurred = f.picture(view);
        check(stats.ray_glossy_active && stats.ray_glossy_history == (i > 0),
              "glossy history after a camera cut");
        if (i == 23) {
            // The small light behind the camera should spread into its dark surroundings.
            const auto red = [&](const auto& pixels, int x) {
                return pixels[(view.size().y / 2 * view.size().x + view.size().x / 2 + x) * 4];
            };
            check(red(blurred, 0) > 10 && red(blurred, 0) + 35 < red(sharp, 0) &&
                      red(blurred, 12) > red(sharp, 12) + 5, "roughness spreads reflected light");
        }
    }
    lamp.set_emission({0, 0, 0});
    submit();
    check(center(f.picture(view), 0) < 8 && stats.ray_glossy_active && !stats.ray_glossy_history,
          "an offscreen lamp switching off leaves no reflected trail");
    lamp.set_emission({1, 0, 0});
    submit();
    (void)f.picture(view);
    check(!stats.ray_glossy_history, "lamp switch-on resets the reflection history");
    check(bool(f.raster.resize(view, {157, 93})), "resize glossy view");
    (void)f.picture(view);
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "resize invalidates glossy history");
    f.scene.ssr.max_distance = 1;
    view.reset_history();
    check(center(f.picture(view), 0) < 8 && !stats.ray_glossy_history, "glossy miss after reset");
    f.scene.ssr.max_distance = 40;
    lamp.receives_shadow = false;
    submit();
    (void)f.picture(view);
    check(!stats.ray_glossy_active && stats.ssr_traces == 1, "glossy fallback retains SSR history");
    lamp.receives_shadow = true;
    mirror.roughness = 0;
    submit();
    (void)f.picture(view);
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "no stale history after fallback");
    f.scene.taa.enabled = false;
    check(center(f.picture(view), 0) > 160 && !stats.ray_glossy_active && stats.ray_reflections_active,
          "without TAA keep deterministic mirror rays");
    std::cout << "PASS visible GGX reflection spread, temporal history, cut, resize and fallback\n";
    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(f.gpu->native_device().handle()), "kin.vulkan.rt.maps", false)) {
        f.scene.taa.enabled = false;
        const u8 texels[] = {0, 0, 255, 255, 0, 0, 255, 0};
        auto tex = f.renderer.create_texture_from_rgba(texels, {2, 1});
        f.renderer.set_scale_mode(tex, ScaleMode::Nearest);
        lamp = {.emissive = 1, .texture = tex};
        lamp.double_sided = true;
        lamp.blend = Blend3D::Mask;
        lamp.uv_scale = {0, 0};
        lamp.uv_offset = {.25f, .5f};
        submit();
        check(center(f.picture(view), 2) > 160 && stats.ray_reflections_active, "mapped offscreen reflection");
        lamp.uv_offset.x = .75f;
        submit();
        check(center(f.picture(view), 2) < 8 && stats.ray_reflections_active, "transparent cutout rejects mirror hit");
    }
    std::cout << "PASS native reflections, offscreen hits, misses, resize, SSR fallback and shared GI geometry\n";
}
void check_reflection_lighting(Fixture& f) {
    auto& scene = f.scene;
    scene.clear();
    scene.global_illumination = {};
    scene.fog = {};
    scene.taa.enabled = false;
    scene.portals.clear();
    scene.ssr = {.enabled = true, .native_ray_query = true};
    scene.camera = Camera3D::look_at({0, 0, 6}, {}, 40);
    scene.lights.sun.color = scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    const auto center = [&](const auto& pixels, int c) {
        check(stats.ray_reflections_active, stats.ray_reflections_fallback);
        return pixels[(view.size().y / 2 * view.size().x + view.size().x / 2) * 4 + c];
    };
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    Material3D wall{.color = colors::white, .roughness = 1};
    mirror.double_sided = wall.double_sided = true;
    const auto submit = [&](float z) {
        scene.clear();
        check(bool(scene.draw(f.receiver, f.face, mirror)) &&
                  bool(scene.draw(f.blocker, Mat4f::translation({0, 0, z}) * f.face, wall)),
              "mirror and diffuse wall behind eye");
    };
    submit(10);
    check(center(f.picture(view), 0) < 8, "unlit reflected wall");
    // Neither the lamp nor its influence sphere reaches the camera frustum.
    scene.lights.points.push_back({.position = {1, 0, 9}, .color = {4, 0, 0}, .radius = 2.2f, .shadow_enabled = true});
    const auto shade = [&](float x) {
        const auto place = Mat4f::translation({x, 0, 10 - x}) * f.face * Mat4f::scaling({.4f, 1, .4f});
        check(bool(scene.draw(f.blocker, place, wall)), "off-axis shadow caster");
    };
    shade(1.5f);
    check(center(f.picture(view), 0) > 160, "point shadow stops at lamp");
    shade(.5f);
    check(center(f.picture(view), 0) < 8, "caster between lamp and reflected wall");
    scene.lights.points[0].shadow_enabled = false;
    check(center(f.picture(view), 0) > 160, "unshadowed point light");
    scene.lights.points[0].radius = 1;
    check(center(f.picture(view), 0) < 8, "point light outside reach");
    scene.lights.spots.push_back({.position = {1, 0, 9}, .direction = {-1, 0, 1}, .color = {0, 4, 0}, .radius = 2.2f});
    check(center(f.picture(view), 1) > 160, "spot inside cone");
    scene.lights.spots[0].direction = {1, 0, 0};
    check(center(f.picture(view), 1) < 8, "spot outside cone");
    scene.lights.fill = {.direction = {0, 0, -1}, .color = {0, 0, 1}};
    check(center(f.picture(view), 2) > 160, "directional fill on reflected wall");
    scene.lights.fill.color = {0, 0, 0};

    // Only the lender sees green sky. With a black borrower sky, a green hit must come from the probe field.
    submit(8);
    auto lender = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
    auto& gi = scene.global_illumination;
    gi.enabled = true;
    gi.area = {{-3, -2, -1}, {3, 2, 9}};
    gi.cell = .5f;
    gi.levels = 1;
    gi.side = gi.height = 32;
    gi.emitters = GiEmitters3D::Probes;
    gi.probes.rays = 64;
    gi.probes.native_ray_query = true;
    scene.lights.ambient = {0, 1, 0};
    for (int i = 0; i < 4; ++i)
        f.picture(lender);
    check(stats.ray_gi_active && stats.ray_reflections_shared, "lender gathers and reflects");
    scene.lights.ambient = {0, 0, 0};
    const auto borrowed = [&] {
        check(bool(f.raster.render(view, scene, lender)) && stats.gi_resolved && !stats.ray_reflections_shared,
              "borrow reflected illumination without borrowing geometry");
        return center(f.pixels(view), 1);
    };
    check(borrowed() > 80, "reflected hit reads borrowed GI");
    gi.probes.intensity = 0;
    check(borrowed() < 8, "borrower controls probe intensity");
    std::cout << "PASS reflected point, spot, shadow range, fill and borrowed indirect light\n";
}
void check_reflection_portal_lamps(Fixture& f) {
    auto& scene = f.scene;
    scene.lights = {};
    scene.lights.sun.color = scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    scene.lights.local_shadow_resolution = 256;
    scene.global_illumination = {};
    scene.ssr = {.enabled = true, .native_ray_query = true};
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    Material3D wall{.color = colors::white, .roughness = 1};
    mirror.double_sided = wall.double_sided = true;
    // The wall at (0,0,10) sees the image at (2,0,8). The actual lamp is a quarter turn away.
    const PortalPose3D entry{{1, 0, 9}, {}, {.8f, 1}};
    const PortalPose3D exit{{10, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {.8f, 1}};
    const Vec3f source{11, 0, 1};
    const Vec3f image = portal_point(exit, entry, source);
    enum class Path {
        Open,
        Reference,
        Intercepted,
        Beyond,
        Narrow,
        Near,
        Far,
        Second,
        Chain,
        MiddleBlocker,
        FinalBlocker,
        Short,
        NoShadow,
        Reach,
        Turned,
        Full
    };
    const auto sample = [&](bool spot, Path path, bool reflected = true) {
        scene.clear();
        view.reset_history();
        scene.camera = Camera3D::look_at({0, 0, reflected ? 6.f : -6.f}, {}, 40);
        scene.ssr.enabled = reflected;
        if (reflected)
            check(bool(scene.draw(f.receiver, f.face, mirror)), "portal lamp mirror");
        check(bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 10}) * Mat4f::rotation_x(-90), wall)),
              "portal lamp receiver");
        if (path != Path::Reference) {
            scene.portals.push_back({entry, exit});
            if (path == Path::Beyond)
                scene.portals.back().entry.position = {3, 0, 7};
            if (path == Path::Narrow) {
                scene.portals.back().entry.position.x += .5f;
                scene.portals.back().exit.size.x = .2f;
            }
            scene.portals.push_back({exit, entry});
        }
        if (path == Path::Second)
            scene.portals.push_back({{{10.5f, 0, .5f}, {}, {1, 1}}, {{50, 0, 0}, {}, {1, 1}}});
        if (path == Path::Near || path == Path::Far || path == Path::NoShadow || path == Path::Reach) {
            const Vec3f pos = path == Path::Near ? Vec3f{.5f, 0, 9.5f} : Vec3f{10.5f, 0, .5f};
            check(bool(scene.draw(f.blocker, Mat4f::translation(pos) * f.face * Mat4f::scaling({.35f, 1, .35f}), wall)),
                  "portal lamp blocker");
        }
        const bool chain = path == Path::Chain || path == Path::MiddleBlocker || path == Path::FinalBlocker;
        if (chain) {
            scene.portals.push_back({{{10.5f, 0, .5f}, Quatf::axis_angle({0, 1, 0}, 180), {1, 1}},
                                     {{50, 0, 0}, {}, {1, 1}}});
            if (path != Path::Chain) {
                const auto at = path == Path::MiddleBlocker ? Vec3f{10.25f, 0, .25f} : Vec3f{50.25f, 0, .25f};
                check(bool(scene.draw(f.blocker, Mat4f::translation(at) * f.face, wall)), "chain blocker");
            }
        }
        const bool straight = path == Path::Reference || path == Path::Intercepted || path == Path::Beyond;
        const Vec3f pos = chain ? Vec3f{50.5f, 0, .5f} : straight ? image : source;
        const Vec3f axis = straight ? Vec3f{-1, 0, 1} : Vec3f{-1, 0, -1};
        const float radius = path == Path::Short ? 2.2f : 4.5f;
        const LinearRgb colour{6, 0, 0};
        const bool shadow = path != Path::NoShadow;
        const float reach = path == Path::Reach ? 2.f : 0.f;
        if (spot)
            scene.add_spot_light({.position = pos,
                                  .direction = path == Path::Turned ? Vec3f{-1, 0, 0} : axis,
                                  .color = colour,
                                  .radius = radius,
                                  .shadow_enabled = shadow,
                                  .shadow_distance = reach});
        else
            scene.add_point_light({.position = pos,
                                   .color = colour,
                                   .radius = radius,
                                   .shadow_enabled = shadow,
                                   .shadow_distance = reach});
        if (path == Path::Full)
            for (int i = 0; i < 31; ++i)
                scene.add_point_light({.position = {0, 0, -10}, .radius = 1});
        const auto pixels = f.picture(view);
        check(!reflected || stats.ray_reflections_active, "portal lamp " + stats.ray_reflections_fallback);
        return int(pixels[(view.size().y / 2 * view.size().x + view.size().x / 2) * 4]);
    };
    for (bool spot : {false, true}) {
        const int direct = sample(spot, Path::Open, false);
        const int linked = sample(spot, Path::Open);
        const int reference = sample(spot, Path::Reference);
        std::cout << "portal lamp spot=" << spot << " direct=" << direct << " reflected=" << linked
                  << " unfolded=" << reference << '\n';
        check(linked > 90 && linked < 245 && std::abs(direct - linked) <= 10 && std::abs(reference - linked) <= 3,
              "reflected portal lamp matches the main view and the unfolded path");
        check(sample(spot, Path::Intercepted) < 8, "opening intercepts the straight path");
        check(sample(spot, Path::Beyond) > 90, "opening beyond the lamp leaves the straight path intact");
        check(sample(spot, Path::Narrow) < 8, "smaller exit bounds the light");
        check(sample(spot, Path::Near) < 8, "receiver-side blocker");
        check(sample(spot, Path::Far) < 8, "source-side blocker");
        check(sample(spot, Path::Second) < 8, "a second portal blocks the source segment");
        check(std::abs(sample(spot, Path::Chain) - reference) <= 3, "two-link lamp matches unfolded radiance");
        check(sample(spot, Path::MiddleBlocker) < 8 && sample(spot, Path::FinalBlocker) < 8,
              "two-link lamp sees middle and final blockers");
        check(sample(spot, Path::Short) < 8, "radius applies to the whole path");
        check(sample(spot, Path::Full) < 8, "ordinary lamps take priority over portal images");
        check(sample(spot, Path::NoShadow) > 90, "unshadowed portal lamp");
        check(sample(spot, Path::Reach) > 90, "shadow reach applies to the whole path");
    }
    check(sample(true, Path::Turned) < 8, "spot cone turns through the opening");
    std::cout << "PASS reflected portal lamps, finite paths, both shadow segments and light budget\n";
}
void check_reflection_portal_sun(Fixture& f) {
    auto& scene = f.scene;
    scene.lights = {};
    scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    scene.lights.shadow_area = {{-4, -3, -5}, {20, 4, 14}};
    scene.lights.shadow_resolution = 512;
    scene.global_illumination = {};
    scene.ssr = {.enabled = true, .native_ray_query = true};
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    Material3D wall{.color = colors::white, .roughness = 1};
    mirror.double_sided = wall.double_sided = true;

    // The sun faces the back of the wall at z=10. Its image through the entry faces the front.
    const PortalPose3D entry{{1, 0, 9}, {}, {.8f, 1}};
    const PortalPose3D exit{{10, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {.8f, 1}};
    const Vec3f sun{1, 0, 1}, unfolded{1, 0, -1};
    enum class Path { Open, Unlinked, Reference, Intercepted, Narrow, Turned, Before, After, Chain, Far, Baked };
    const auto sample = [&](Path path, bool reflected = true, Vec3f blocker = {}, float strength = 1.f) {
        scene.clear();
        view.reset_history();
        scene.camera = Camera3D::look_at({0, 0, reflected ? 6.f : -6.f}, {}, 40);
        scene.ssr.enabled = reflected;
        scene.ssr.max_distance = 11;
        scene.lights.sun = {.direction = path == Path::Reference || path == Path::Intercepted ? unfolded : sun,
                            .color = {.8f, .8f, .8f},
                            .bake = path == Path::Baked ? LightBake3D::Baked : LightBake3D::Realtime};
        scene.lights.sun_shadow_strength = strength;
        if (reflected)
            check(bool(scene.draw(f.receiver, f.face, mirror)), "portal sun mirror");
        check(bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 10}) * Mat4f::rotation_x(-90), wall)),
              "portal sun receiver");
        if (path != Path::Reference && path != Path::Unlinked) {
            PortalLink3D link{entry, exit};
            if (path == Path::Narrow) {
                link.entry.position.x += .25f;
                link.exit.size.x = .2f;
            }
            if (path == Path::Turned)
                link.exit.rotation = Quatf::axis_angle({0, 1, 0}, -90);
            if (path == Path::Far)
                link.entry.position = {9, 0, 1};
            scene.portals.push_back(link);
            scene.portals.push_back({link.exit, link.entry});
        }
        if (path == Path::Chain)
            scene.portals.push_back({{{10.5f, 0, .5f}, Quatf::axis_angle({0, 1, 0}, 180), {1, 1}},
                                     {{50, 0, 0}, {}, {1, 1}}});
        if (path == Path::Before || path == Path::After) {
            const Vec3f pos = path == Path::Before ? Vec3f{.5f, 0, 9.5f} : Vec3f{10.5f, 0, .5f};
            scene.portals.push_back({{pos, {}, {.5f, 1}}, {{50, 0, 0}, Quatf::axis_angle({0, 1, 0}, -90), {1, 1}}});
        }
        if (length_squared(blocker) > 0)
            check(
                bool(scene.draw(f.blocker, Mat4f::translation(blocker) * f.face * Mat4f::scaling({.4f, 1, .4f}), wall)),
                "portal sun blocker");
        const auto pixels = f.picture(view);
        check(!reflected || stats.ray_reflections_active, "portal sun " + stats.ray_reflections_fallback);
        return int(pixels[(view.size().y / 2 * view.size().x + view.size().x / 2) * 4]);
    };
    const int direct = sample(Path::Open, false);
    const int linked = sample(Path::Open);
    const int reference = sample(Path::Reference);
    const Vec3f receiver{.5f, 0, 9.5f}, source{10.5f, 0, .5f};
    const int near = sample(Path::Open, true, receiver);
    const int far = sample(Path::Open, true, source);
    const int half = sample(Path::Open, true, source, .5f);
    std::cout << "portal sun direct=" << direct << " reflected=" << linked << " unfolded=" << reference
              << " receiver=" << near << " source=" << far << " half=" << half << '\n';
    check(linked > 90 && linked < 245 && std::abs(direct - linked) <= 10 && std::abs(reference - linked) <= 3,
          "portal sun matches the main view and the unfolded direction");
    check(near < 8 && far < 8, "block sunlight on either segment");
    check(half > 40 && half < linked - 15 && std::abs(sample(Path::Open, true, source, 0) - linked) <= 3,
          "portal sun shadow strength");
    check(sample(Path::Unlinked) < 8 && sample(Path::Intercepted) < 8, "opening intercepts straight sunlight");
    check(sample(Path::Narrow) < 8 && sample(Path::Turned) < 8, "exit size and orientation bound the sun");
    check(sample(Path::Before) < 8 && sample(Path::After) < 8, "a second opening stops sunlight");
    check(std::abs(sample(Path::Chain) - linked) <= 3, "two-link sunlight matches unfolded path");
    check(std::abs(sample(Path::Chain, false) - linked) <= 10, "two-link raster and ray sunlight agree");
    check(sample(Path::Chain, true, {10.25f, 0, .25f}) < 8 && sample(Path::Chain, true, {51, 0, 1}) < 8,
          "two-link sunlight sees middle and final blockers");
    for (Vec3f behind : {Vec3f{1.5f, 0, 8.5f}, Vec3f{9.5f, 0, -.5f}})
        check(std::abs(sample(Path::Open, true, behind) - linked) <= 3, "ignore casters behind the openings");
    check(std::abs(sample(Path::Far) - linked) <= 3, "portal sunlight beyond shadow reach");
    check(std::abs(sample(Path::Open, true, {17.5f, 0, 7.5f}) - linked) <= 3, "both segments share shadow reach");
    check(std::abs(sample(Path::Baked) - linked) <= 3, "sun stays live without a bake");
    BakedLightingData3D black;
    black.pages.push_back({{1, 1}, {0, 0, 0}});
    scene.baked_lighting = f.raster.create_baked_lighting(black).value_or({});
    check(scene.baked_lighting && sample(Path::Baked) < 8, "skip baked sun through portals");
    check(std::abs(sample(Path::Open) - linked) <= 3, "realtime sun still crosses with baked lighting");
    scene.baked_lighting = {};
    std::cout << "PASS reflected portal sunlight, aperture, direction, shadows and range\n";
}
void check_reflection_area_lights(Fixture& f) {
    auto& scene = f.scene;
    scene.clear();
    scene.lights = {};
    scene.lights.sun.color = scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    scene.ssr = {.enabled = true, .native_ray_query = true};
    auto& gi = scene.global_illumination;
    gi = {};
    gi.enabled = true;
    gi.area = {{-4, -4, -1}, {4, 4, 11}};
    gi.cell = .25f;
    gi.levels = 1;
    gi.side = 64;
    gi.height = 32;
    gi.area_lights.interleave = 1;
    gi.probes.rays = 32;
    gi.probes.hysteresis = 0;
    gi.probes.per_render = 0;
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    const auto quad = f.raster.create_mesh(meshes::plane({1, 1})).value_or({});
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    Material3D wall{.color = colors::white, .roughness = .85f};
    Material3D lamp{.color = colors::white, .emissive = 6};
    Material3D shade{.color = colors::black};
    mirror.double_sided = wall.double_sided = shade.double_sided = true;
    // Keep indirect bounces out of the comparison. Direct lighting must survive full occlusion.
    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(f.gpu->native_device().handle()), "kin.vulkan.rt.maps",
                               false)) {
        const u8 black[] = {0, 0, 0, 255};
        wall.occlusion = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, black);
    }
    const auto shoot = [&](bool reflected, float blocked, float turn = 90.f) {
        scene.clear();
        view.reset_history();
        scene.camera = Camera3D::look_at({0, 0, reflected ? 6.f : -6.f}, {}, 40);
        scene.ssr.enabled = reflected;
        if (reflected)
            check(bool(scene.draw(f.receiver, f.face, mirror)), "area mirror");
        check(bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * Mat4f::rotation_x(-90), wall)) &&
                  bool(scene.draw(quad, Mat4f::translation({1.5f, 0, 6.5f}) * Mat4f::rotation_x(turn), lamp)),
              "offscreen receiver and area emitter");
        // Halfway to the light. Move the lower edge across the centre to cover exactly half the panel.
        if (blocked > 0) {
            const auto pose = Mat4f::translation({.75f, 1.f - blocked, 7.25f}) * f.face * Mat4f::scaling({.8f, 1, 1});
            check(bool(scene.draw(quad, pose, shade)), "area blocker");
        }
        const auto pixels = f.picture(view);
        check(stats.gi_resolved == gi.enabled && (!reflected || stats.ray_reflections_active),
              "area hit " + stats.ray_reflections_fallback);
        return int(pixels[(view.size().y / 2 * view.size().x + view.size().x / 2) * 4]);
    };
    const auto compare = [&](float blocked, float turn = 90.f) {
        const auto direct = shoot(false, blocked, turn);
        const auto ray = shoot(true, blocked, turn);
        std::cout << "area direct=" << direct << " reflected=" << ray << " blocked=" << blocked << '\n';
        check(std::abs(direct - ray) <= 10, "area lighting matches direct view");
        return ray;
    };
    const auto full = compare(0);
    const auto half = compare(.5f);
    const auto dark = compare(1);
    check(full > 85 && half > 45 && half < full - 15 && dark < 12, "area emitter visibility");
    lamp.emissive = 1.5f;
    check(compare(0) < full - 25, "current area strength");
    check(compare(0, -90) < 12, "back of one-sided panel");
    lamp.double_sided = true;
    check(compare(0, -90) > 40, "two-sided panel");
    wall.metallic = 1;
    wall.roughness = .55f;
    lamp.emissive = 12;
    check(compare(0) > 40, "area highlight on metal");
    const auto centre = (view.size().y / 2 * view.size().x + view.size().x / 2) * 4;
    if (wall.occlusion) {
        auto lender = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
        f.picture(lender);
        check(bool(f.raster.render(view, scene, lender)) && stats.gi_resolved && stats.ray_reflections_active,
              "borrowed area scene");
        check(f.pixels(view)[centre] < 12, "borrowed probes leave out the lender's direct area light");
    }
    // A linked mirror sees the same target in the exit room. Nothing lies on the straight path.
    scene.clear();
    scene.portals = {{{{0, 0, 7}, Quatf::axis_angle({0, 1, 0}, 180), {1, 1}}, {{-3, 0, 6}, {}, {1, 1}}}};
    check(bool(scene.draw(f.receiver, f.face, mirror)) &&
              bool(scene.draw(f.blocker, Mat4f::translation({-3, 0, 8}) * Mat4f::rotation_x(-90), wall)) &&
              bool(scene.draw(quad, Mat4f::translation({-1.5f, 0, 6.5f}) * f.face, lamp)),
          "area after portal");
    const auto linked = f.picture(view);
    check(stats.ray_reflections_active && linked[centre] > 40, "area lighting at portal exit");
    gi.probes.intensity = 0;
    check(shoot(true, 0) < 12, "area intensity follows the probe setting");
    gi.enabled = false;
    gi.probes.intensity = 1;
    check(shoot(true, 0) < 12, "no stale area emitters");
    gi.enabled = true;
    scene.taa.enabled = scene.ssr.native_glossy = true;
    f.picture(view);
    f.picture(view);
    check(stats.ray_glossy_history, "steady area lighting keeps history");
    gi.emitters = GiEmitters3D::Probes;
    f.picture(view);
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "changing emitter mode resets glossy history");
    scene.taa.enabled = scene.ssr.native_glossy = false;
    if (wall.occlusion)
        check(shoot(true, 0) < 12, "probe-only emission is not counted twice");
    std::cout << "PASS reflected area lighting, visibility, facing, strength and metallic highlights\n";
}

void check_reflection_materials(Fixture& f) {
    auto& scene = f.scene;
    scene.clear();
    scene.global_illumination = {};
    scene.lights.sun = {.direction = {0, 0, -1}, .color = {.15f, .15f, .15f}};
    scene.lights.sun_shadow_strength = 0;
    scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    scene.ssr = {.enabled = true, .native_ray_query = true};
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    Material3D wall{.color = {255, 0, 0, 255}, .metallic = 1, .roughness = .35f};
    Mesh3D sample = f.blocker;
    mirror.double_sided = wall.double_sided = true;
    const auto submit = [&] {
        scene.clear();
        check(bool(scene.draw(f.receiver, f.face, mirror)) &&
                  bool(scene.draw(sample, Mat4f::translation({0, 0, 8}) * f.face, wall)),
              "reflection material fixture");
    };
    const auto read = [&] {
        const auto pixels = f.picture(view);
        if (scene.ssr.enabled)
            check(stats.ray_reflections_active, stats.ray_reflections_fallback);
        const auto i = (view.size().y / 2 * view.size().x + view.size().x / 2) * 4;
        return std::array<int, 3>{pixels[i], pixels[i + 1], pixels[i + 2]};
    };
    const auto reflected = [&] {
        submit();
        return read();
    };
    const auto polished = reflected();
    wall.metallic = 0;
    const auto plastic = reflected();
    check(polished[0] > 160 && polished[1] < 8 && plastic[1] > 20, "metal tints the reflected highlight");
    wall.metallic = wall.roughness = 1;
    const auto rough = reflected();
    check(rough[0] + 60 < polished[0], "roughness lowers the reflected specular peak");
    check(stats.ray_reflections_blas_builds == 2 && stats.ray_reflections_tlas_builds == 1,
          "material changes keep ray geometry");

    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(f.gpu->native_device().handle()), "kin.vulkan.rt.maps",
                               false)) {
        const u8 packed[] = {0, 128, 192, 255};
        wall.metallic_roughness = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, packed);
        const auto mapped = reflected();
        wall.metallic_roughness = {};
        wall.roughness = 128.f / 255;
        wall.metallic = 192.f / 255;
        const auto scalar = reflected();
        check(std::abs(mapped[0] - scalar[0]) < 3 && std::abs(mapped[1] - scalar[1]) < 3 && mapped[0] > rough[0] + 20,
              "metallic and roughness use linear blue and green channels");

        // On the back of the plane +U points toward -X. Blue zero exercises two-channel normal reconstruction.
        scene.lights.sun = {.direction = {-1, 0, -.2f}, .color = {1, 1, 1}};
        wall.metallic = 0;
        wall.roughness = 1;
        const auto flat = reflected();
        const u8 slope[] = {230, 128, 0, 255};
        wall.normal = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, slope);
        const auto bent = reflected();
        wall.uv_scale.x = -1;
        check(bent[0] > flat[0] + 40 && reflected()[0] < 8, "normal map follows back face and mirrored UVs");
        wall.uv_scale.x = 0;
        check(reflected() == flat, "degenerate UVs keep the mesh normal");
        wall.uv_scale.x = 1;
        wall.normal_scale = 0;
        check(reflected() == flat, "zero normal scale keeps the mesh normal");

        // A neutral map must not switch a smooth highlight from flat to interpolated normals.
        auto bent_plane = meshes::plane({1.2f, .8f});
        for (auto& vertex : bent_plane.vertices)
            vertex.normal = normalize(Vec3f{.85f + vertex.uv.x * .3f, 1, 0});
        sample = f.raster.create_mesh(bent_plane).value_or({});
        auto slope_map = wall.normal;
        wall.normal = {};
        const auto smooth = reflected();
        wall.normal = slope_map;
        check(smooth[0] > flat[0] + 40 && reflected() == smooth, "smooth lighting with and without a map");
        sample = f.blocker;

        // A normal-only material needs attributes even when the shared probe shader reads no maps.
        auto& gi = scene.global_illumination;
        gi.enabled = true;
        gi.area = {{-3, -2, -1}, {3, 2, 9}};
        gi.cell = .5f;
        gi.levels = 1;
        gi.side = gi.height = 32;
        gi.emitters = GiEmitters3D::Probes;
        gi.probes.rays = 16;
        gi.probes.intensity = 0;
        gi.probes.native_ray_query = true;
        wall.normal_scale = 1;
        check(reflected() == bent && stats.ray_reflections_shared && stats.ray_gi_active,
              "shared GI geometry keeps reflection-only normal maps");
        wall.normal_scale = 0;
        check(reflected() == flat && stats.ray_reflections_shared, "shared geometry uses current material factors");

        const auto compare = [&] {
            const auto camera = scene.camera;
            scene.clear();
            scene.ssr.enabled = false;
            scene.camera = Camera3D::look_at({0, 0, -6}, {}, 40);
            check(bool(scene.draw(sample, Mat4f::translation({0, 0, 8}) * f.face, wall)), "direct material");
            const auto direct = read();
            scene.camera = camera;
            scene.ssr.enabled = true;
            const auto ray = reflected();
            for (int c = 0; c < 3; ++c)
                check(std::abs(direct[c] - ray[c]) <= 4, "reflected material matches direct raster lighting");
            return ray;
        };
        const auto stock = wall;

        if (shader_compiler_available()) {
            const auto path = std::filesystem::path{KIN_TEST_MATERIAL_SHADERS} / "reflection_finish.kingraph";
            const auto graph = f.raster.compile_material_graph(path);
            check(bool(graph), diagnostics3d_text(graph.diagnostics));
            wall.surface = graph->surface;
            wall.normal = {};
            wall.roughness = .35f;
            wall.shader_params[0] = .1f;
            wall.shader_params[1] = wall.shader_params[6] = wall.shader_params[8] = 1;
            wall.shader_params[2] = .5f;
            scene.lights.sun = {.direction = {0, 0, -1}, .color = {.15f, .15f, .15f}};

            // Bake GI at time .25 (roughness .35), then ask for reflections when the graph would be rough.
            scene.ssr.native_ray_query = false;
            scene.time = .25f;
            submit();
            f.picture(view);
            check(stats.gi_built && !stats.ray_reflections_active, "GI-only stand-in");
            gi.enabled = false;
            scene.ssr.native_ray_query = true;
            scene.time = .9f;
            const auto matches = [](auto a, auto b) {
                return std::abs(a[0] - b[0]) <= 2 && std::abs(a[1] - b[1]) <= 2 && std::abs(a[2] - b[2]) <= 2;
            };
            check(matches(reflected(), polished) && stats.ray_reflection_proxies == 1,
                  "graph metallic and roughness use original GI bake time");

            // Leave room for the graph's base colour alone. Later stock maps still have priority.
            submit();
            for (int i = 0; i < KIN_VK_PROBE_MAPS - 1; ++i) {
                Material3D extra;
                extra.texture = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, packed);
                check(extra.texture && scene.draw(sample, Mat4f::translation({40.f + i, 0, 8}) * f.face, extra),
                      "fill reflection map table");
            }
            check(matches(read(), plastic) && stats.ray_reflection_instances == KIN_VK_PROBE_MAPS + 1,
                  "full reflection map table keeps scalar shading and native rays");
            scene.time = 0;
            wall.shader_params[0] = 1;
            check(matches(reflected(), rough), "changed graph parameters rebake roughness");
            scene.lights.sun = {.direction = {-1, 0, -.2f}, .color = {1, 1, 1}};
            wall.shader_params[1] = 0;
            wall.shader_params[4] = .8f;
            wall.shader_params[6] = .6f;
            check(matches(reflected(), bent), "graph-generated normal follows the reflected face");
            wall.uv_scale.x = -1;
            check(reflected()[0] < 8, "graph normal includes mirrored UVs once");
            wall.uv_scale.x = 1;
            wall.shader_params[4] = 0;
            wall.shader_params[5] = .8f;
            scene.lights.sun.direction = {0, -1, -.2f};
            check(matches(reflected(), bent), "graph normal preserves the bitangent sign on a rotated face");

            wall.shader_params[5] = 0;
            wall.shader_params[6] = 1;
            scene.lights.sun = {.direction = {0, 0, -1}, .color = {.15f, .15f, .15f}};
            wall.shader_params[0] = .35f;
            wall.shader_params[2] = 0;
            const auto dull = compare();
            wall.shader_params[2] = 1;
            check(compare()[1] > dull[1] + 30, "dielectric specular changes the reflected highlight");
            wall.shader_params[0] = 1;
            wall.shader_params[2] = .5f;
            const auto bare = compare();
            wall.shader_params[9] = 1;
            wall.shader_params[10] = .25f;
            const auto coated = compare();
            wall.shader_params[10] = .65f;
            const auto matte = compare();
            check(coated[1] > bare[1] + 40 && matte[1] < coated[1] - 30, "coat highlight and roughness");
            scene.lights.sun.color = {0, 0, 0};
            scene.lights.ambient = {.6f, .6f, .6f};
            check(compare()[0] > 120, "lit graph under coat");
            wall.shader_params[8] = 0;
            const auto hidden = compare();
            check(hidden[0] < 8 && hidden[1] < 8, "graph occlusion attenuates both layers");
            wall = stock;
            scene.lights.ambient = {0, 0, 0};
            scene.lights.sun = {.direction = {-1, 0, -.2f}, .color = {1, 1, 1}};
            std::cout << "PASS reflected graph channels, cached GI upgrade and full map table\n";
        }

        gi.enabled = true;
        const u8 occluded[] = {0, 255, 255, 255};
        wall.normal = {};
        wall.occlusion = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, occluded);
        wall.set_emission({0, .2f, 0});
        const auto lit = reflected();
        check(lit[0] == flat[0] && lit[1] > 45 && stats.ray_reflections_shared,
              "occlusion leaves direct light and emission intact on shared geometry");
        gi.enabled = false;
        wall.emissive = 0;
        scene.lights.sun.color = {0, 0, 0};
        scene.lights.ambient = {.6f, .6f, .6f};
        const auto dark = compare();
        wall.occlusion_strength = .5f;
        const auto half = compare();
        wall.occlusion_strength = 0;
        const auto clear = compare();
        check(dark[0] < 8 && half[0] > 90 && clear[0] > half[0] + 30, "linear occlusion and strength");
        wall.occlusion_strength = 1;
        const u8 orm[] = {128, 128, 192, 255};
        wall.occlusion = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, orm);
        wall.metallic_roughness = wall.occlusion;
        wall.metallic = 1;
        check(compare()[0] > 90, "one linear occlusion, roughness and metallic texture");
        wall.metallic_roughness = {};
        scene.taa.enabled = scene.ssr.native_glossy = true;
        reflected();
        reflected();
        check(stats.ray_glossy_history, "static occlusion keeps history");
        wall.occlusion_strength = .25f;
        reflected();
        check(stats.ray_glossy_active && !stats.ray_glossy_history, "occlusion strength resets glossy history");
        wall = stock;
        scene.lights.sun.color = {1, 1, 1};
        scene.lights.ambient = {0, 0, 0};
    }
    scene.global_illumination.enabled = false;
    scene.taa.enabled = scene.ssr.native_glossy = true;
    reflected();
    reflected();
    check(stats.ray_glossy_history, "unchanged finish retains glossy samples");
    wall.roughness = .4f;
    reflected();
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "distant finish change resets glossy history");
    std::cout << "PASS reflected metal, roughness, material maps and glossy history\n";
}
void check_reflection_environment(Fixture& f) {
    // A red patch at -Z, green at +X and blue at -X. Only a polished metal sees the narrow red patch sharply.
    constexpr Vec2i size{128, 64};
    std::vector<float> panorama(size.x * size.y * 3);
    for (int y = 0; y < size.y; ++y) {
        for (int x = 0; x < size.x; ++x) {
            auto* rgb = panorama.data() + (y * size.x + x) * 3;
            if (std::abs(x - 32) < 5 && std::abs(y - 32) < 5)
                rgb[0] = .8f;
            if (std::abs(x - 64) < 12)
                rgb[1] = .8f;
            if (x < 12 || x >= 116)
                rgb[2] = .8f;
        }
    }
    auto& scene = f.scene;
    scene.clear();
    scene.taa.enabled = false;
    scene.global_illumination = {};
    scene.lights = {};
    auto& lights = scene.lights;
    lights.sun.color = lights.fill.color = {0, 0, 0};
    lights.ambient = {1, 0, 1};
    lights.environment = f.raster.create_environment(size, panorama).value_or({});
    check(bool(lights.environment), "reflection environment");
    scene.ssr = {.enabled = true, .native_ray_query = true};
    const auto& stats = f.raster.debug_stats();
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    mirror.double_sided = true;
    auto wall = mirror;
    Mesh3D sample = f.blocker;
    const auto center = [&](const std::vector<u8>& pixels) {
        const auto i = (view.size().y / 2 * view.size().x + view.size().x / 2) * 4;
        return std::array<int, 3>{pixels[i], pixels[i + 1], pixels[i + 2]};
    };
    const auto shoot = [&](bool reflected) {
        scene.clear();
        view.reset_history();
        scene.camera = Camera3D::look_at({0, 0, reflected ? 6.f : -6.f}, {}, 40);
        scene.ssr.enabled = reflected;
        if (reflected)
            check(bool(scene.draw(f.receiver, f.face, mirror)), "environment mirror");
        check(bool(scene.draw(sample, Mat4f::translation({0, 0, 8}) * f.face, wall)), "environment wall");
        auto rgb = center(f.picture(view));
        if (reflected)
            check(stats.ray_reflections_active && stats.ray_reflections_hybrid && !stats.ssr_traces,
                  "environment needs an offscreen ray hit: " + stats.ray_reflections_fallback);
        return rgb;
    };
    const auto compare = [&] {
        const auto direct = shoot(false);
        const auto reflected = shoot(true);
        for (int c = 0; c < 3; ++c)
            check(std::abs(direct[c] - reflected[c]) <= 4, "reflected environment matches direct raster lighting");
        return reflected;
    };
    const auto sharp = compare();
    check(sharp[0] > 200 && sharp[2] < 8 && !stats.environment_prefilters, "sharp hit uses prefiltered environment");
    lights.environment_rotation = 90;
    const auto turned = compare();
    check(turned[1] > 200 && turned[0] < 8, "environment rotates about Y");
    lights.environment_intensity = .25f;
    check(compare()[1] < turned[1] - 60, "environment intensity scales incident light");
    lights.environment_intensity = 1;
    lights.environment_rotation = 0;
    // A polished surface whose normals turn across a pixel needs a wider mip even at zero roughness.
    auto curved = meshes::plane({1.2f, .8f});
    for (auto& vertex : curved.vertices)
        vertex.normal = normalize(Vec3f{1.2f * (vertex.uv.x - .5f), 1, .8f * (vertex.uv.y - .5f)});
    sample = f.raster.create_mesh(curved).value_or({});
    check(compare()[0] + 20 < sharp[0], "curved hit filters the pixel footprint");
    sample = f.blocker;
    wall.roughness = .9f;
    check(compare()[0] < sharp[0] - 60, "rough reflection reads a wider GGX mip");
    wall.metallic = 0;
    check(compare()[1] > 20, "reflected diffuse receives irradiance");

    // The portal turns the last segment toward +X. The wall there reflects -X, across the panorama seam.
    wall = mirror;
    scene.portals = {{{{0, 0, 7}, Quatf::axis_angle({0, 1, 0}, 180), {2, 2}},
                      {{10, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 2}}}};
    check(bool(scene.draw(f.blocker, Mat4f::translation({12, 0, 0}) * Mat4f::rotation_y(90) * f.face, wall)),
          "exit wall");
    view.reset_history();
    const auto exit = center(f.picture(view));
    check(stats.ray_reflections_active && exit[2] > 200 && exit[0] < 8, "environment follows the final portal ray");
    scene.portals.clear();

    // A dark GI field borrowed from another view must keep the red sky out of this room.
    shoot(true);
    const auto environment = lights.environment;
    lights.environment = {};
    lights.ambient = {0, 0, 0};
    scene.ssr.enabled = false;
    auto& gi = scene.global_illumination;
    gi.enabled = true;
    gi.area = {{-4, -4, -2}, {4, 4, 12}};
    gi.cell = .5f;
    gi.levels = 1;
    gi.side = gi.height = 32;
    gi.emitters = GiEmitters3D::Probes;
    gi.probes.rays = 16;
    auto lender = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
    for (int i = 0; i < 4; ++i)
        f.picture(lender);
    scene.ssr.enabled = true;
    lights.environment = environment;
    view.reset_history();
    check(f.raster.render(view, scene, lender) && stats.ray_reflections_active && stats.gi_resolved &&
              center(f.pixels(view))[0] < 8,
          "borrowed probe visibility attenuates polished environment light");
    std::cout << "PASS reflected environment, roughness, intensity, rotation, portal direction and GI visibility\n";
}
void check_reflection_probes(Fixture& f) {
    // Two small rooms behind the eye. One blue, one red with a green panel at -Z.
    const auto box = f.raster.create_mesh(meshes::box({8, 8, 8})).value_or({});
    const auto capture = [&](bool panel) {
        auto result = f.raster.create_reflection_capture(32).value_or({});
        Scene3D room;
        room.lights.sun.color = room.lights.fill.color = room.lights.ambient = {0, 0, 0};
        Material3D lamp;
        lamp.double_sided = true;
        lamp.set_emission(panel ? LinearRgb{.8f, 0, 0} : LinearRgb{0, 0, .8f});
        check(bool(room.draw(box, Mat4f::identity(), lamp)), "local capture room");
        if (panel) {
            lamp.set_emission({0, .8f, 0});
            check(bool(room.draw(f.blocker, Mat4f::translation({0, 0, -1}) * f.face, lamp)), "local capture panel");
        }
        check(result && f.raster.capture_reflection(result, room, {}), "local capture");
        return result;
    };
    const ReflectionProbeSource3D blue{.position = {0, 0, 8}, .extent = {.7f, .7f, .7f}, .capture = capture(false)};
    auto panel = blue;
    panel.capture = capture(true);
    panel.priority = 1;
    std::vector<ReflectionProbeSource3D> probes{blue};
    auto& scene = f.scene;
    scene.global_illumination = {};
    scene.lights = {};
    scene.lights.sun.color = scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    scene.ssr = {.enabled = true, .native_ray_query = true};
    scene.taa.enabled = false;
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    mirror.double_sided = true;
    auto wall = mirror;
    const auto shoot = [&](bool reflected, bool portal = false) {
        scene.clear();
        scene.lights.reflection_probes = probes;
        scene.camera = Camera3D::look_at({0, 0, reflected ? 6.f : -6.f}, {}, 40);
        scene.ssr.enabled = reflected;
        if (reflected)
            check(bool(scene.draw(f.receiver, f.face, mirror)), "probe mirror");
        check(bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * f.face, wall)), "probe wall");
        if (portal) {
            scene.portals = {{{{0, 0, 7}, Quatf::axis_angle({0, 1, 0}, 180), {2, 2}},
                              {{10, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 2}}}};
            check(bool(scene.draw(f.blocker, Mat4f::translation({12, 0, 0}) * Mat4f::rotation_y(90) * f.face, wall)),
                  "probe exit wall");
        }
        const auto pixels = f.picture(view);
        if (reflected)
            check(stats.ray_reflections_active && !stats.ssr_traces,
                  "offscreen probe hit " + stats.ray_reflections_fallback);
        const auto i = (view.size().y / 2 * view.size().x + view.size().x / 2) * 4;
        return std::array<int, 3>{pixels[i], pixels[i + 1], pixels[i + 2]};
    };
    const auto compare = [&] {
        const auto direct = shoot(false);
        const auto reflected = shoot(true);
        for (int c = 0; c < 3; ++c)
            check(std::abs(direct[c] - reflected[c]) <= 4, "local probe matches direct view");
        return reflected;
    };
    check(shoot(true)[2] > 200 && stats.reflection_filters == 1, "offscreen box lights a polished hit");
    check(compare()[2] > 200 && !stats.reflection_filters, "raster and ray share filtered capture");
    wall.metallic = 0;
    wall.roughness = 1;
    check(compare()[2] > 180, "local diffuse irradiance");
    probes.front().diffuse = false;
    check(compare()[2] < 80, "specular only box");
    wall = mirror;
    panel.position.x = -1;
    panel.box_offset.x = 1;
    panel.parallax_extent = {1.5f, 1.5f, .7f};
    probes = {blue, panel};
    check(compare()[0] > 200, "offset capture projects past the green panel");
    probes.back().parallax = false;
    check(compare()[1] > 200, "priority box without projection");
    probes.back().box_offset.x += .45f;
    const auto mix = compare();
    check(mix[1] > 130 && std::abs(mix[1] - mix[2]) < 8, "overlap blends both boxes");

    probes.front().position = {12, 0, 0};
    check(shoot(true, true)[2] > 200, "probe follows the portal exit hit");

    auto visible = blue;
    visible.position.z = 2;
    probes.assign(max_reflection_probes3d, visible);
    probes.push_back(panel);
    check(shoot(true)[0] < 8 && stats.reflection_probes == max_reflection_probes3d, "visible probes keep their slots");
    probes.erase(probes.begin());
    check(shoot(true)[0] > 200, "offscreen box uses a spare slot");
    scene.taa.enabled = scene.ssr.native_glossy = true;
    shoot(true);
    shoot(true);
    check(stats.ray_glossy_history, "static probes retain glossy history");
    auto& local = probes.back();
    Scene3D room;
    check(f.raster.capture_reflection(local.capture, room, local.position, {.faces = 3, .publish = false}) &&
              f.raster.capture_reflection(local.capture, room, local.position, {.faces = 60}),
          "publish a rolling probe");
    shoot(true);
    check(stats.ray_glossy_history && stats.reflection_filters == 1, "rolling probe refilters without a view reset");
    check(bool(f.raster.capture_reflection(local.capture, room, local.position)), "recapture the whole probe");
    shoot(true);
    check(stats.ray_glossy_active && !stats.ray_glossy_history && stats.reflection_filters == 1,
          "whole probe recapture resets glossy history");
    shoot(true);
    check(stats.ray_glossy_history, "history resumes after recapture");
    probes.back().intensity = .25f;
    shoot(true);
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "changed local light resets glossy history");
    std::cout << "PASS reflected local probes, diffuse, parallax, blend, portal, budget and glossy history\n";
}
// A shelf over the floor, far nearer than a probe spacing. The probes light the floor at its edge as they do the open
// floor; short rays find what hides the sky there.
void check_near_light(Fixture& f, bool native) {
    auto& scene = f.scene;
    scene.clear();
    scene.lights = {};
    scene.lights.sun.color = scene.lights.fill.color = {0, 0, 0};
    scene.lights.ambient = {.4f, .4f, .4f};
    scene.ssr = {};
    scene.taa.enabled = true;
    auto& gi = scene.global_illumination;
    gi = {};
    gi.enabled = true;
    gi.area = {{-4, -1, -4}, {4, 5, 6}};
    gi.cell = .25f;
    gi.levels = 1;
    gi.side = 64;
    gi.height = 32;
    gi.probes.per_render = 0;
    auto& reach = gi.probes.native_near_reach;
    const auto floor = f.raster.create_mesh(meshes::plane({12, 12})).value_or({});
    const auto shelf = f.raster.create_mesh(meshes::plane({2, 2})).value_or({});
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    check(floor && shelf && view, "near light setup");
    const auto& stats = f.raster.debug_stats();
    Material3D grey{.color = Color::rgb(188, 188, 188), .roughness = 1}; // half the light
    auto top = grey;
    const auto shoot = [&](float z, int frames) {
        std::vector<u8> pixels;
        for (int i = 0; i < frames; ++i) {
            scene.clear();
            scene.camera = Camera3D::look_at({0, 2, z + 2}, {0, 0, z}, 40);
            // The shelf is single-sided: its back must block light as well.
            check(bool(scene.draw(floor, Mat4f::identity(), grey)) &&
                      bool(scene.draw(shelf, Mat4f::translation({0, .3f, 0}), top)),
                  "near light scene");
            pixels = f.picture(view);
        }
        return pixels;
    };
    const auto centre = [&](const std::vector<u8>& pixels) {
        int sum = 0;
        for (int y = -2; y <= 2; ++y)
            for (int x = -2; x <= 2; ++x)
                sum += pixels[((view.size().y / 2 + y) * view.size().x + view.size().x / 2 + x) * 4];
        return sum / 25.f;
    };
    const auto settled = [&](float z, float distance) {
        reach = distance;
        view.reset_history();
        return centre(shoot(z, 48));
    };
    const auto edge = settled(1.1f, 0), open = settled(3.5f, 0);
    check(!stats.ray_near_active && stats.ray_near_fallback.empty(), "near light is off by default");
    const auto near_edge = settled(1.1f, 1.2f);
    check(stats.ray_near_active == native && stats.ray_near_history == native &&
              stats.ray_near_fallback.empty() == native,
          "near light " + stats.ray_near_fallback);
    if (!native) {
        check(near_edge == edge, "without ray queries the picture stays");
    } else {
        // Two frames in a row, once settled: one ray a receiver must not show as grain.
        const auto before = shoot(1.1f, 1), after = shoot(1.1f, 1);
        double moved = 0;
        for (std::size_t i = 0; i < before.size(); ++i)
            moved += std::abs(int(before[i]) - int(after[i]));
        moved /= double(before.size());
        const auto near_open = settled(3.5f, 1.2f);
        std::cout << "near light: shelf's edge " << edge << " -> " << near_edge << ", open floor " << open << " -> "
                  << near_open << ", frame to frame " << moved << '\n';
        // Path traced, the edge is 105.8 and the open floor 123.5.
        check(std::abs(near_edge - 105.8f) < std::abs(edge - 105.8f) / 2, "near light under a shelf's edge");
        check(std::abs(near_open - open) <= 3, "near light leaves open ground alone");
        check(moved < 1, "near light holds still");
        view.reset_history();
        shoot(1.1f, 1);
        check(stats.ray_near_active && !stats.ray_near_history, "a cut starts near light again");
        scene.taa.enabled = false;
        shoot(1.1f, 1);
        check(!stats.ray_near_active && !stats.ray_near_fallback.empty(), "near light needs temporal anti-aliasing");
        scene.taa.enabled = true;
        // An exact emitter lights the floor as an area light. A ray that meets it must not count it again.
        scene.lights.ambient = {.02f, .02f, .02f};
        top.double_sided = true;
        top.set_emission({2, 2, 2});
        settled(1.1f, 0); // the probes let go of the brighter sky first
        const auto lamp = settled(1.1f, 0), near_lamp = settled(1.1f, 1.2f);
        std::cout << "near light: below a lamp " << lamp << " -> " << near_lamp << '\n';
        check(stats.ray_near_active && lamp > 60 && std::abs(near_lamp - lamp) <= 4, "near light and an exact emitter");
        // With reflections as well, both ray passes record into the same frame and scene.
        scene.ssr = {.enabled = true, .native_ray_query = true};
        shoot(1.1f, 3);
        check(stats.ray_near_active && stats.ray_reflections_active,
              "near light with ray reflections " + stats.ray_near_fallback + stats.ray_reflections_fallback);
        std::cout << "PASS near light: occlusion, open ground, stillness, history, emitters and shared rays\n";
    }
    gi = {};
    scene.ssr = {};
    scene.taa.enabled = false;
}
void check_second_bounce(Fixture& f) {
    // The mirror at z=0 sees a polished panel behind the eye. The panel turns +Z into +X toward a green lamp.
    auto& scene = f.scene;
    scene.clear();
    scene.global_illumination = {};
    scene.taa.enabled = false;
    scene.camera = Camera3D::look_at({0, 0, 6}, {}, 40);
    scene.lights = {};
    scene.lights.sun.color = scene.lights.fill.color = {0, 0, 0};
    scene.lights.ambient = {0, 0, .6f};
    scene.ssr = {.enabled = true, .native_ray_query = true};
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    const auto& stats = f.raster.debug_stats();
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    mirror.double_sided = true;
    auto panel = mirror;
    panel.set_emission({.08f, 0, 0});
    Material3D lamp{.color = colors::black, .metallic = 1, .roughness = 1};
    lamp.double_sided = true;
    const auto submit = [&](bool target = true) {
        scene.clear();
        check(bool(scene.draw(f.receiver, f.face, mirror)) &&
                  bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * Mat4f::rotation_y(-45) * f.face, panel)),
              "two mirrors");
        lamp.set_emission({0, .8f, 0});
        if (target)
            check(bool(scene.draw(f.blocker, Mat4f::translation({3, 0, 8}) * Mat4f::rotation_y(90) * f.face, lamp)),
                  "second bounce lamp");
    };
    const auto read = [&] {
        const auto pixels = f.picture(view);
        check(stats.ray_reflections_active && !stats.ssr_traces,
              "offscreen ray path " + stats.ray_reflections_fallback);
        const auto i = (view.size().y / 2 * view.size().x + view.size().x / 2) * 4;
        return std::array<int, 3>{pixels[i], pixels[i + 1], pixels[i + 2]};
    };
    submit();
    const auto single = read();
    check(single[0] > 45 && single[1] < 8 && single[2] > 160, "one bounce keeps ambient and panel emission");
    scene.ssr.native_second_bounce = true;
    const auto twice = read();
    check(twice[0] == single[0] && twice[1] > 190 && twice[2] < 8 && stats.ray_reflections_tlas_builds == 1,
          "second bounce replaces only specular light without rebuilding");
    scene.ssr.max_distance = 10;
    check(read() == single, "both bounces consume the distance budget");
    scene.ssr.max_distance = 12;
    check(read() == twice, "both bounces fit within the distance budget");
    submit(false);
    check(read() == single, "missing second hit retains the first");
    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(f.gpu->native_device().handle()), "kin.vulkan.rt.maps",
                               false)) {
        const u8 black[] = {0, 0, 0, 255};
        panel.occlusion = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, black);
        panel.occlusion_strength = .75f;
        submit();
        const auto dim = read();
        check(dim[0] == single[0] && dim[1] > 50 && dim[1] < twice[1] - 50, "occluded second bounce");
        submit(false);
        const auto miss = read();
        scene.ssr.native_second_bounce = false;
        check(read() == miss && miss[2] < single[2] - 40, "occluded miss restores the weighted fallback");
        scene.ssr.native_second_bounce = true;
        panel.occlusion = {};
    }
    panel.roughness = .12f;
    submit();
    const auto faded = read();
    check(faded[1] > 90 && faded[1] < twice[1] - 20 && faded[2] > 90, "roughness fades to the capture");
    panel.roughness = .4f;
    submit();
    check(read()[1] < 8, "rough hit stops the path");
    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(f.gpu->native_device().handle()), "kin.vulkan.rt.maps",
                               false)) {
        const u8 smooth[] = {0, 0, 255, 255};
        panel.metallic_roughness = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, smooth);
        submit();
        check(read() == twice, "mapped finish determines eligibility");
        panel.metallic_roughness = {};
    }
    panel.roughness = 0;
    submit();
    scene.fog = {.enabled = true, .density = 1, .start = 9, .colour = {0, 0, 0}};
    view.reset_history();
    const auto fogged = read();
    check(stats.ray_reflections_hybrid && fogged[0] == twice[0] && fogged[1] < twice[1] - 60 && fogged[1] > 40,
          "fog beyond the panel affects only the second segment");
    scene.fog = {};
    lamp.set_emission({.8f, 0, 0});
    check(bool(scene.draw(f.blocker, Mat4f::translation({10, 0, 2}) * f.face, lamp)), "exit lamp");
    scene.portals = {{{{1, 0, 8}, Quatf::axis_angle({0, 1, 0}, -90), {2, 2}}, {{10, 0, 0}, {}, {2, 2}}}};
    const auto exit = read();
    check(exit[0] > 190 && exit[1] < 8 && exit[2] < 8, "portal after the polished hit");
    for (float z : {1.f, 2.f, 3.f, 4.f})
        scene.portals.push_back(
            {{{0, 0, z}, Quatf::axis_angle({0, 1, 0}, 180), {2, 2}}, {{0, 0, z + .25f}, {}, {2, 2}}});
    check(read() == single, "fifth crossing across two bounces falls back at the panel");
    scene.portals.pop_back();
    check(read() == exit, "four crossings across two bounces");
    scene.taa.enabled = scene.ssr.native_glossy = true;
    read();
    read();
    check(stats.ray_glossy_history, "stable two-bounce history");
    scene.ssr.native_second_bounce = false;
    read();
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "bounce count resets glossy history");
    std::cout << "PASS second reflection, fallback, finish maps, fog, shared distance and portal limits, history\n";
}
void check_portal_reflections(Fixture& f) {
    // The mirror looks back past the eye at a red lamp. The opening turns its ray toward a green lamp on +X.
    auto& scene = f.scene;
    scene.clear();
    scene.ssr = {.enabled = true, .native_ray_query = true};
    auto view = f.raster.create_view({161, 97}, {.samples = 1}).value_or({});
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    mirror.double_sided = true;
    Material3D lamp;
    lamp.double_sided = true;
    lamp.set_emission({1, 0, 0});
    check(bool(scene.draw(f.receiver, f.face, mirror)) &&
              bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * f.face, lamp)),
          "portal mirror and red lamp");
    const auto side = Mat4f::rotation_y(90) * f.face;
    lamp.set_emission({0, 1, 0});
    check(bool(scene.draw(f.blocker, Mat4f::translation({12, 0, 0}) * side, lamp)), "portal green lamp");
    const auto& stats = f.raster.debug_stats();
    const auto expect = [&](int channel, const char* label) {
        const auto pixels = f.picture(view);
        const auto* rgb = pixels.data() + (view.size().y / 2 * view.size().x + view.size().x / 2) * 4;
        check(stats.ray_reflections_active, stats.ray_reflections_fallback);
        for (int c = 0; c < 3; ++c)
            check(c == channel ? rgb[c] > 160 : rgb[c] < 8, label);
    };
    const PortalPose3D entry{{0, 0, 7}, Quatf::axis_angle({0, 1, 0}, 180), {2, 2}};
    const PortalPose3D exit{{10, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 2}};
    expect(0, "ordinary reflection");
    scene.portals = {{entry, exit}};
    expect(1, "reflection through a rotated offscreen portal");
    scene.ssr.max_distance = 8.5f;
    expect(-1, "both segments consume reflection distance");
    scene.ssr.max_distance = 40;
    scene.portals[0].entry.position.z = 9;
    expect(0, "geometry before the opening wins");
    scene.portals[0].entry = entry;
    scene.portals[0].entry.rotation = {};
    expect(0, "back of an opening");
    scene.portals[0].entry = entry;
    scene.portals[0].entry.position.x = .5f;
    scene.portals[0].exit.size.x = .5f;
    expect(0, "smaller exit limits the aperture");
    scene.portals = {{entry, {{0, 0, 6}, {}, {2, 2}}}};
    expect(-1, "a portal cycle cannot leak the lamp behind it");
    scene.portals.push_back({entry, exit});
    scene.portals.back().entry.position.z = 6.5f;
    expect(1, "nearest opening wins regardless of submission order");
    scene.portals = {{entry, {{0, 0, 10}, {}, {2, 2}}}, {entry, exit}};
    scene.portals.back().entry.position.z = 11;
    expect(1, "second opening continues the first crossing");
    check(stats.ray_reflections_tlas_builds == 1, "moving an aperture keeps the rigid scene");
    lamp.set_emission({0, 0, 1});
    check(bool(scene.draw(f.blocker, Mat4f::translation({11, 0, 0}) * side, lamp)), "exit blocker");
    expect(2, "geometry beyond the exit blocks the green lamp");
    scene.taa.enabled = scene.ssr.native_glossy = true;
    f.picture(view);
    f.picture(view);
    check(stats.ray_glossy_history, "stable portal retains glossy history");
    scene.portals.clear();
    f.picture(view);
    check(stats.ray_glossy_active && !stats.ray_glossy_history, "removing a portal resets glossy history");
    std::cout << "PASS native reflection portal aperture, rotation, occlusion, range, cycle and history\n";
}
void check_hybrid_reflections(Fixture& f, bool native) {
    auto& scene = f.scene;
    scene.clear();
    scene.global_illumination.enabled = scene.taa.enabled = false;
    scene.ssr = {.enabled = true, .native_ray_query = true, .native_glossy = true};
    scene.fog = {.enabled = true, .density = .005f, .colour = {0, 0, 0}};
    scene.lights.points.push_back({.position = {2, 1, 0}, .color = {0, 0, .1f}});
    auto view = f.raster.create_view({161, 97}, {.samples = 4}).value_or({});
    check(bool(view), "hybrid MSAA view");
    const auto& stats = f.raster.debug_stats();
    const auto center = [&](const auto& pixels, int c) {
        const auto part = view.render_size();
        return pixels[(part.y / 2 * view.size().x + part.x / 2) * 4 + c];
    };
    Material3D mirror{.color = colors::white, .metallic = 1, .roughness = 0};
    mirror.double_sided = true;
    Material3D lamp;
    lamp.double_sided = true;
    lamp.set_emission({0, 1, 0});
    scene.camera = Camera3D::look_at({0, 0, 6}, {}, 40);
    check(bool(scene.draw(f.receiver, f.face, mirror)) &&
              bool(scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * f.face, lamp)),
          "hybrid mirror and lamp");
    auto cold = f.picture(view);
    check(!stats.ssr_traces && stats.ray_reflections_hybrid == native && !stats.ray_glossy_active &&
              (native ? center(cold, 1) > 160 : center(cold, 1) < 10),
          "first frame offscreen lamp: " + stats.ray_reflections_fallback);
    auto warm = f.picture(view);
    check(stats.ssr_traces == 1 && stats.ray_reflections_active == native &&
              (!native || (center(warm, 1) > 160 && stats.ray_reflection_instances == 2 &&
                           stats.ray_reflections_tlas_builds == 1)),
          "offscreen lamp after SSR warms up");

    if (native) {
        // Only a reflected ray sees this animated mesh. Two copies have different palettes, and
        // neither the camera nor the instance matrices move when their joint matrices change.
        auto data = meshes::plane({1.2f, .8f});
        data.skin.resize(data.vertices.size(), {{0, 1, 0, 0}, {.25f, .75f, 0, 0}});
        const auto skin = f.raster.create_mesh(data).value_or({});
        const auto behind = Mat4f::translation({0, 0, 8}) * f.face;
        const std::array still{Mat4f::identity(), Mat4f::identity()};
        const std::array away{Mat4f::identity(), Mat4f::translation({4, 0, 0})};
        auto red = lamp;
        red.set_emission({1, 0, 0});
        scene.clear();
        view.reset_history();
        check(skin && scene.draw(f.receiver, f.face, mirror) && scene.draw_skinned(skin, still, behind, lamp) &&
                  scene.draw_skinned(skin, away, behind, red), "two reflection poses");
        auto posed = f.picture(view);
        check(stats.ray_reflection_instances == 3 && center(posed, 1) > 160 && center(posed, 0) < 20,
              "offscreen skinned lamp: " + stats.ray_reflections_fallback);
        // Dispatch publishes build counts at submission, after the render stats are sampled.
        f.picture(view);
        const auto builds = stats.ray_reflections_blas_builds;
        f.picture(view);
        check(stats.ray_reflections_blas_builds == builds, "a held pose reuses its BLAS");
        check(scene.update_joint_matrices(0, away) && scene.update_joint_matrices(2, still), "move reflected poses");
        posed = f.picture(view);
        check(stats.ray_reflections_active && center(posed, 0) > 160 && center(posed, 1) < 20,
              "reflected copies follow independent joint poses");
        const std::array moved{Mat4f::identity(), Mat4f::translation({-3, 0, 0})};
        check(bool(scene.update_joint_matrices(2, moved)), "move red lamp away");
        posed = f.picture(view);
        check(stats.ray_reflections_active && center(posed, 0) < 20 && center(posed, 1) < 20 &&
                  stats.ray_reflections_blas_builds == builds, "swapped palettes reuse both poses");
        f.picture(view);
        check(stats.ray_reflections_blas_builds == builds + 1, "only the changed pose rebuilds");
        // A TAA view uses a single-sample prepass even when the view also supports MSAA.
        scene.taa.enabled = true;
        scene.ssr.intensity = .45f;
        scene.ssr.max_roughness = .8f;
        scene.clear();
        auto satin = mirror;
        satin.roughness = .19f;
        scene.add_point_light({.position = {2, 1, 0}, .color = {0, 0, .1f}});
        check(scene.draw_skinned(skin, still, f.face * Mat4f::scaling({8, 1, 8}), satin) &&
                  scene.draw_skinned(skin, still, behind, lamp), "glossy skinned receiver and lamp");
        check(bool(f.raster.warm_up(view, scene)), "warm up glossy velocity pass");
        view.reset_history();
        check(center(f.picture(view), 1) > 40 && stats.ray_glossy_active && !stats.ray_glossy_history &&
                  stats.ray_reflections_hybrid, "hybrid glossy cold start: " + stats.ray_reflections_fallback);
        for (int i = 0; i < 4; ++i) {
            (void)f.picture(view);
            check(stats.ray_glossy_active && stats.ray_glossy_history && stats.ssr_traces,
                  "hybrid glossy resolve keeps separate SSR history");
        }
        view.reset_history();
        check(scene.update_joint_matrices(2, moved) && center(f.picture(view), 1) < 20 &&
                  !stats.ray_glossy_history && !stats.ssr_traces, "hybrid cut discards both histories");
        scene.sky.enabled = true;
        (void)f.picture(view);
        check(stats.ray_glossy_active && !stats.ray_glossy_history, "sky velocity and reflection guide coexist");
        (void)f.picture(view);
        check(stats.ray_glossy_history, "glossy history survives sky rendering");
        scene.sky.enabled = false;
        scene.taa.enabled = false;
        scene.ssr.intensity = 1;
        std::cout << "PASS skinned reflections and mixed glossy history with fog, local light and a cut\n";
    }

    // The surface overrides the green lamp with blue emission. Its stand-in is needed even with GI off.
    if (native && shader_compiler_available() &&
        SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(f.gpu->native_device().handle()), "kin.vulkan.rt.maps",
                               false)) {
        const auto source = std::filesystem::path{KIN_TEST_MATERIAL_SHADERS} / "surface_gi.surface.glsl";
        lamp.surface = f.raster.compile_surface_shader(source).value_or({});
        lamp.shader_params[6] = 1;
        scene.clear();
        check(lamp.surface && scene.draw(f.receiver, f.face, mirror) &&
                  scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * f.face, lamp),
              "hybrid surface submission");
        auto blue = f.picture(view);
        check(stats.ray_reflection_proxies == 1 && stats.ray_reflection_instances == 2 && center(blue, 2) > 160 &&
                  center(blue, 1) < 10,
              "offscreen stand-in uses surface emission: " + stats.ray_reflections_fallback);

        // A live planar picture changes independently of the ray materials and their baked finishes.
        scene.taa.enabled = true;
        auto picture = lamp;
        picture.surface = SurfaceShader3D{lamp.surface.backend(), {.gi = SurfaceGi3D::Fields}};
        Material3D water{.blend = Blend3D::Alpha};
        const u8 ripple[] = {128, 128, 255, 255};
        water.normal = f.renderer.create_texture({1, 1}, TextureFormat::Rgba8, ripple);
        const auto mixed = [&] {
            scene.clear();
            auto pool = water;
            pool.blend = Blend3D::Opaque;
            check(water.normal && scene.draw(f.receiver, f.face, mirror) &&
                      scene.draw(f.blocker, Mat4f::translation({-6, 0, 0}) * f.face, pool) &&
                      scene.draw(f.blocker, Mat4f::translation({-4, 0, 0}) * f.face, water) &&
                      scene.draw(f.blocker, Mat4f::translation({0, 0, 8}) * f.face, lamp) &&
                      scene.draw(f.blocker, Mat4f::translation({4, 0, 0}) * f.face, picture),
                  "live picture beside a baked surface");
            f.picture(view);
        };
        mixed();
        picture.shader_params[4] = 1;
        water.uv_offset.x = .25f;
        mixed();
        check(stats.ray_glossy_active && stats.ray_glossy_history && stats.ray_reflection_proxies == 1,
              "a planar picture and scrolling pool normals preserve glossy history");
        lamp.shader_params[4] = 1;
        mixed();
        check(!stats.ray_glossy_history, "changing a reflected graph still invalidates history");
        scene.taa.enabled = false;
    }

    // The box is visible but unlit, so only SSR can reflect it. The floor is the only ray instance.
    scene.clear();
    view.reset_history();
    scene.camera = Camera3D::look_at({0, 1, 4}, {0, 0, 5.f / 3}, 60);
    auto box = f.raster.create_mesh(meshes::box({1, 1, 1})).value_or({});
    check(bool(scene.draw(f.receiver, Mat4f::trs({}, {}, {4, 1, 8}), mirror)) &&
              bool(scene.draw(box, Mat4f::translation({0, .5f, 0}), {.color = Color::rgb(245, 20, 20), .unlit = true})),
          "screen-only target");
    check(center(f.picture(view), 0) < 20 && !stats.ssr_traces, "cut discards the previous picture");
    auto screen = f.picture(view);
    check(center(screen, 0) > 120 && center(screen, 1) < 60 && stats.ssr_traces == 1 &&
              stats.ray_reflections_hybrid == native && stats.ray_reflection_instances == u32(native),
          "SSR keeps the visible unlit box in the hybrid mirror: " + stats.ray_reflections_fallback);
    // Both branches must read the same previous picture, including its own reflections.
    auto control = f.raster.create_view(view.size(), {.samples = 4}).value_or({});
    check(bool(control), "hybrid control view");
    f.picture(control);
    check(f.picture(control) == screen, "matched reflection history");
    scene.ssr.max_native_bytes = 1;
    auto fallback = f.picture(view);
    check(center(fallback, 0) > 120 && stats.ssr_traces == 1 && !stats.ray_reflections_active &&
              !stats.ray_reflections_hybrid && !stats.ray_reflection_instances &&
              !stats.ray_reflections_fallback.empty(),
          "rejection keeps the screen result");
    scene.ssr.native_ray_query = false;
    check(f.picture(control) == fallback, "hybrid fallback matches ordinary SSR");
    if (native) {
        scene.ssr.native_ray_query = true;
        scene.ssr.max_native_bytes = 32ull << 20;
        Material3D linked;
        linked.double_sided = true;
        linked.set_emission({0, 1, 0});
        // Keep the exit clear of the 24-unit-wide floor, including rays emerging below the opening's centre.
        check(bool(scene.draw(f.blocker, Mat4f::translation({20, .42f, 1}) * f.face, linked)), "hybrid exit lamp");
        scene.portals = {{{{0, .3f, 1}, {}, {2, 2}}, {{20, 0, 0}, {}, {2, 2}}}};
        const auto through = f.picture(view);
        check(stats.ray_reflections_hybrid && stats.ssr_traces && center(through, 1) > 160 && center(through, 0) < 20,
              "portal replaces a screen hit behind the opening");
        scene.portals[0].entry.position = {0, 1.1f, -1};
        const auto foreground = f.picture(view);
        check(stats.ray_reflections_hybrid && stats.ssr_traces && center(foreground, 0) > 120 &&
                  center(foreground, 1) < 60,
              "screen-only detail in front of the opening survives");

        auto lender = f.raster.create_view(view.size(), {.samples = 1}).value_or({});
        auto& gi = scene.global_illumination;
        gi = {.enabled = true, .area = {{-4, -1, -3}, {4, 3, 5}}, .cell = .25f, .levels = 1, .side = 32, .height = 32};
        gi.emitters = GiEmitters3D::Probes;
        gi.probes.rays = 16;
        gi.probes.per_render = 128;
        check(f.raster.can_render_part(view, scene, lender), "portal can use a larger backing texture");
        const auto borrowed = [&](Vec2i part) {
            const bool lit = f.raster.global_illumination_lit(lender);
            check(view.set_render_size(part) && f.raster.render(view, scene, lender) && view.render_size() == part,
                  "borrowed portal keeps its active extent");
            check(stats.gi_resolved == lit && !stats.gi_voxels && !stats.gi_probes && !stats.ray_gi_active &&
                      !stats.ray_reflections_shared,
                  "portal resolves the lender's probes without building GI");
            return f.pixels(view);
        };
        view.reset_history();
        scene.portals[0].entry.position = {0, .3f, 1};
        check(center(borrowed({121, 73}), 1) > 160 && stats.ray_reflections_hybrid && !stats.ssr_traces,
              "offscreen lamp before the lender has probes");
        f.picture(lender);
        check(f.raster.global_illumination_lit(lender), "main camera prepared GI");
        check(center(borrowed({97, 59}), 1) > 160 && stats.ray_reflections_hybrid && stats.ssr_traces,
              "smaller portal follows hardware rays while borrowing GI");
        scene.portals[0].entry.position = {0, 1.1f, -1};
        check(center(borrowed({139, 83}), 0) > 120 && stats.ray_reflections_hybrid && stats.ssr_traces,
              "larger portal reads the preceding smaller screen picture");
        check(center(borrowed(view.size()), 0) > 120 && stats.ray_reflections_hybrid,
              "full portal keeps screen history from a partial picture");
        scene.ssr.max_native_bytes = 1;
        check(center(borrowed({121, 73}), 0) > 120 && !stats.ray_reflections_active && stats.ssr_traces &&
                  !stats.ray_reflections_fallback.empty(),
              "borrowed lighting cannot bypass the reflection budget or discard warm SSR");
        std::cout << "PASS borrowed GI, changing portal extents, hardware hits and warm SSR fallback\n";
    }
    std::cout << "PASS hybrid reflections with MSAA, fog, offscreen and screen-only hits, cut and SSR fallback\n";
}
void check_stock(Fixture& f, bool native) {
    auto view = f.raster.create_view({160, 96}, {.samples = 1}).value_or({});
    check(bool(view), "stock view");
    if (!native) {
        f.picture(view);
        check(!f.raster.debug_stats().ray_shadow_active &&
                  f.raster.debug_stats().ray_shadow_fallback.find("device") != std::string::npos,
              "baseline device uses raster fallback");
        f.scene.lights.ray_query_shadow.enabled = false;
        auto reference = f.picture(view);
        f.scene.lights.ray_query_shadow.enabled = true;
        check(reference == f.picture(view), "unavailable RT fallback matches baseline pixels");
        return;
    }
    auto shadowed = f.picture(view);
    check(f.raster.debug_stats().ray_shadow_active && f.raster.stats().shadow_draws == 0 &&
              f.raster.debug_stats().contact_dispatches == 0,
          "stock RT replaces maps/contact march");
    f.scene.lights.ray_query_shadow.max_distance = 1;
    auto lit = f.picture(view);
    const auto at = [&](Vec3f p) {
        auto projected = f.scene.camera.project(p, {0, 0, 160, 96});
        check(bool(projected), "stock receiver projection");
        return (int(projected->pos.y) * 160 + int(projected->pos.x)) * 4;
    };
    const auto shadow = at({0, .6f, 0}), clear = at({1.5f, .6f, 0});
    check(shadowed[shadow] + 20 < lit[shadow], "stock off-camera caster shadows receiver");
    for (int c = 1; c < 3; ++c)
        check(std::abs(int(shadowed[shadow + c]) - lit[shadow + c]) <= 2,
              "stock shadow preserves other light/emission");
    for (int c = 0; c < 3; ++c)
        check(std::abs(int(shadowed[clear + c]) - lit[clear + c]) <= 2, "stock lit pixel unchanged");
    f.scene.lights.ray_query_shadow.max_distance = 100;
    f.material.receives_shadow = false;
    f.populate();
    check(f.picture(view) == lit, "stock receives_shadow=false preserves unshadowed pixels");
    f.material.receives_shadow = true;
    f.populate();
    f.picture(view);
    auto before = f.raster.debug_stats();
    f.scene.camera.position.x += .2f;
    f.picture(view);
    auto after = f.raster.debug_stats();
    check(after.ray_shadow_blas_builds == before.ray_shadow_blas_builds &&
              after.ray_shadow_tlas_builds == before.ray_shadow_tlas_builds && after.ray_shadow_blas_builds == 2,
          "stock camera motion reuses submitted AS");
    check(bool(f.raster.resize(view, {137, 91})), "stock RT resize");
    f.picture(view);
    check(f.raster.debug_stats().ray_shadow_active, "stock RT after resize");
    f.scene.ambient_occlusion.enabled = true;
    f.picture(view);
    check(f.raster.debug_stats().ray_shadow_active && f.raster.debug_stats().ao_dispatches > 0,
          "stock AO and RT share geometry safely");
    f.scene.ambient_occlusion.enabled = false;
    const auto trace_pixels = f.picture(view);
    f.scene.lights.ray_query_shadow.blas_fast_build = true;
    check(f.picture(view) == trace_pixels && f.raster.debug_stats().ray_shadow_active &&
              f.raster.debug_stats().ray_shadow_blas_fast_build,
          "stock BLAS preference switch recreates cache and preserves visibility");
    f.scene.lights.ray_query_shadow.blas_fast_build = false;
    check(f.picture(view) == trace_pixels && !f.raster.debug_stats().ray_shadow_blas_fast_build,
          "stock BLAS preference switches back to fast-trace");
    // Known unsupported conditions are selected before the map/caster preparation, with exact baseline pixels.
    const auto fallback = [&](const char* reason) {
        view.reset_history();
        f.scene.lights.ray_query_shadow.enabled = false;
        auto baseline = f.picture(view);
        view.reset_history();
        f.scene.lights.ray_query_shadow.enabled = true;
        auto fallback = f.picture(view);
        check(!f.raster.debug_stats().ray_shadow_active && !f.raster.debug_stats().ray_shadow_fallback.empty(), reason);
        check(baseline == fallback, std::string(reason) + " matches raster pixels");
        check(f.raster.stats().shadow_draws > 0 || f.raster.stats().shadow_cached, "fallback records/reuses sun map");
    };
    f.scene.lights.ray_query_shadow.max_native_bytes = 1;
    fallback("native allocation budget fallback");
    f.scene.lights.ray_query_shadow.max_native_bytes = 32ull * 1024 * 1024;
    f.scene.lights.ray_query_shadow.max_distance = -1;
    fallback("invalid ray distance fallback");
    f.scene.lights.ray_query_shadow.max_distance = 100;
    f.populate(Blend3D::Mask);
    fallback("cutout caster fallback");
    f.populate(Blend3D::Alpha);
    fallback("transparent receiver/caster fallback");
    f.populate();
    f.scene.taa.enabled = true;
    f.scene.debug.freeze_jitter = true;
    fallback("jittered receiver fallback");
    f.scene.taa.enabled = false;
    auto msaa = f.raster.create_view({160, 96}, {.samples = 4}).value_or({});
    f.picture(msaa);
    if (msaa.samples() > 1)
        check(!f.raster.debug_stats().ray_shadow_active, "multisample receiver fallback");
    // Two recordings before first submission cannot share an unsubmitted AS build; second takes raster fallback.
    auto queued = f.raster.create_view({160, 96}, {.samples = 1}).value_or({});
    check(bool(f.raster.render(queued, f.scene)) && f.raster.debug_stats().ray_shadow_active, "first queued stock RT");
    check(bool(f.raster.render(queued, f.scene)) && !f.raster.debug_stats().ray_shadow_active &&
              f.raster.debug_stats().ray_shadow_fallback.find("unsubmitted") != std::string::npos,
          "unsubmitted cache takes raster fallback");
    f.renderer.present();
    f.scene.clear();
    f.picture(view);
    check(f.raster.debug_stats().ray_shadow_active, "empty scene clears RT receivers and traces empty TLAS");
    f.scene.lights.ray_query_shadow.enabled = false;
    f.picture(view);
    check(!f.raster.debug_stats().ray_shadow_active && f.raster.debug_stats().ray_shadow_fallback.empty(),
          "explicit raster selection clears RT status");
}
double percentile(std::vector<double> data, double p) {
    std::sort(data.begin(), data.end());
    return data[std::min(data.size() - 1, std::size_t(p * (data.size() - 1)))];
}
void benchmark(Fixture& f) {
    check(!f.raster.capabilities().software, "hardware required for stock performance measurements");
    f.scene.clear();
    auto floor = f.raster.create_mesh(meshes::plane({40, 40})).value_or({});
    auto cube = f.raster.create_mesh(meshes::box({.8f, 1, .8f})).value_or({});
    check(floor && cube, "benchmark meshes");
    f.scene.camera = Camera3D::look_at({15, 12, 18}, {0, 0, 0}, 55);
    f.scene.camera.z_far = 100;
    f.scene.lights.sun = {.direction = {-.5f, 1, .3f}, .color = {1, 1, 1}};
    f.scene.lights.fill.color = {};
    f.scene.lights.ambient = {.1f, .1f, .1f};
    f.scene.lights.shadow_area = {{-18, -1, -18}, {18, 5, 18}};
    f.scene.lights.shadow_resolution = 2048;
    f.scene.lights.ray_query_shadow.max_distance = 100;
    Material3D opaque;
    check(bool(f.scene.draw(floor, Mat4f::translation({0, -.05f, 0}), opaque)), "benchmark floor");
    std::vector<MeshInstance3D> copies(400);
    for (int z = 0; z < 20; ++z)
        for (int x = 0; x < 20; ++x)
            copies[z * 20 + x].transform = Mat4f::translation({(x - 9.5f) * 1.3f, .5f, (z - 9.5f) * 1.3f});
    auto batch = InstanceBatch3D::create(cube, copies).value_or({});
    check(bool(batch) && bool(f.scene.draw_instanced(batch, opaque)), "benchmark retained cubes");
    std::cout << "BENCH_CSV,width,height,mode,first_ms,p50_ms,p95_ms,cpu_p50_ms,native_bytes,native_peak_bytes,feature_"
                 "bytes,blas_builds,tlas_builds\n";
    for (const Vec2i size : {Vec2i{1280, 720}, Vec2i{2560, 1440}}) {
        f.window.set_size(size);
        check(f.window.sync() && f.window.pixel_size() == size, "benchmark window resize");
        for (const std::string mode : {"raster_uncached", "raster_cached", "ray_query"}) {
            f.scene.lights.cache_shadows = mode == "raster_cached";
            f.scene.lights.ray_query_shadow.enabled = mode == "ray_query";
            auto view = f.raster.create_view(size, {.samples = 1}).value_or({});
            check(bool(view), "benchmark view");
            auto frame = [&] {
                const auto begin = std::chrono::steady_clock::now();
                f.renderer.clear(colors::black);
                check(bool(f.raster.render(view, f.scene)), "benchmark stock frame");
                f.renderer.draw_texture(view.texture(), {0, 0, float(size.x), float(size.y)});
                f.renderer.present();
                f.gpu->native_device().wait_idle();
                if (mode == "ray_query")
                    check(f.raster.debug_stats().ray_shadow_active,
                          "benchmark RT selected: " + f.raster.debug_stats().ray_shadow_fallback);
                if (mode == "raster_uncached")
                    check(f.raster.stats().shadow_draws > 0, "uncached map rendered");
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            };
            const auto first = frame();
            const auto warm_start = std::chrono::steady_clock::now();
            unsigned warm_frames = 0;
            do {
                (void)frame();
                ++warm_frames;
            } while (warm_frames < 12 ||
                     std::chrono::steady_clock::now() - warm_start < std::chrono::milliseconds(500));
            const auto builds = f.raster.debug_stats();
            std::vector<double> elapsed, cpu;
            for (int i = 0; i < 240; ++i) {
                elapsed.push_back(frame());
                cpu.push_back(f.raster.stats().cpu_ms);
            }
            for (std::size_t i = 0; i < elapsed.size(); ++i)
                std::cout << std::fixed << std::setprecision(4) << "BENCH_SAMPLE," << size.x << ',' << size.y << ','
                          << mode << ',' << i << ',' << elapsed[i] << ',' << cpu[i] << '\n';
            const auto& stats = f.raster.debug_stats();
            if (mode == "raster_cached")
                check(stats.shadow_cached, "cached raster comparison reused map");
            check(mode != "ray_query" || (stats.ray_shadow_blas_builds == builds.ray_shadow_blas_builds &&
                                          stats.ray_shadow_tlas_builds == builds.ray_shadow_tlas_builds),
                  "steady benchmark AS builds");
            std::cout << std::fixed << std::setprecision(4) << "BENCH_CSV," << size.x << ',' << size.y << ',' << mode
                      << ',' << first << ',' << percentile(elapsed, .5) << ',' << percentile(elapsed, .95) << ','
                      << percentile(cpu, .5) << ',' << stats.ray_shadow_native_bytes << ','
                      << stats.ray_shadow_peak_native_bytes << ',' << stats.feature_bytes << ','
                      << stats.ray_shadow_blas_builds << ',' << stats.ray_shadow_tlas_builds << '\n'
                      << std::flush;
        }
    }
}
} // namespace
void check_native_stock(App& app, bool bench) {
    {
        Fixture f(app, true);
        if (bench)
            benchmark(f);
        else {
            check_stock(f, true);
            check_reflections(f, true);
            check_portal_reflections(f);
            check_hybrid_reflections(f, true);
            check_reflection_lighting(f);
            check_reflection_portal_lamps(f);
            check_reflection_portal_sun(f);
            check_reflection_area_lights(f);
            check_reflection_materials(f);
            check_reflection_environment(f);
            check_reflection_probes(f);
            check_second_bounce(f);
            check_near_light(f, true);
        }
    }
    if (!bench) {
        Fixture f(app, false);
        check_stock(f, false);
        check_reflections(f, false);
        check_hybrid_reflections(f, false);
        check_near_light(f, false);
        std::cout << "PASS stock ray shadows: sun replacement, raster parity fallback, AS reuse, resize, empty scene "
                     "and unavailable device\n";
    }
}
