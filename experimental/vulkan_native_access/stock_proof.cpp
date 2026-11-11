#include "gpu_renderer2d_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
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
        else
            check_stock(f, true);
    }
    if (!bench) {
        Fixture f(app, false);
        check_stock(f, false);
        std::cout << "PASS stock ray shadows: sun replacement, raster parity fallback, AS reuse, resize, empty scene "
                     "and unavailable device\n";
    }
}
