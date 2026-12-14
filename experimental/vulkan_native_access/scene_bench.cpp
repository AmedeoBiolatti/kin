// Controlled large-mesh raster/RT and BLAS policy comparison. Uses stock rendering and its existing
// source-attributed GPU timers. Replacing one identical mesh forces a full BLAS build;
// this is a rebuild-cost experiment, not deformation/refitting or game frame throughput.
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <kin/assets/content.hpp>
#include <kin/assets/image.hpp>
#include <kin/core/json.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <stdexcept>

using namespace kin;
namespace {
using Clock = std::chrono::steady_clock;
double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
void check(bool ok, const std::string& message) {
    if (!ok)
        throw std::runtime_error(message);
}
struct Options {
    std::string model, out, policy = "trace", shadow = "rt", screenshot;
    int frames = 600, warmup = 180, cadence = 0, width = 1280, height = 720;
    u64 budget = 512ull * 1048576;
};
Options options(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        check(i + 1 < argc, "missing value for " + arg);
        const std::string value = argv[++i];
        if (arg == "--model")
            o.model = value;
        else if (arg == "--out")
            o.out = value;
        else if (arg == "--blas-mode")
            o.policy = value;
        else if (arg == "--shadow-mode")
            o.shadow = value;
        else if (arg == "--cadence")
            o.cadence = std::stoi(value);
        else if (arg == "--frames")
            o.frames = std::stoi(value);
        else if (arg == "--warmup")
            o.warmup = std::stoi(value);
        else if (arg == "--width")
            o.width = std::stoi(value);
        else if (arg == "--height")
            o.height = std::stoi(value);
        else if (arg == "--budget-mib")
            o.budget = u64(std::stoul(value)) * 1048576;
        else if (arg == "--screenshot")
            o.screenshot = value;
        else
            throw std::runtime_error("unknown argument " + arg);
    }
    check(!o.model.empty() && !o.out.empty(), "--model and --out required");
    check(o.policy == "trace" || o.policy == "build", "--blas-mode trace|build");
    check(o.shadow == "rt" || o.shadow == "raster", "--shadow-mode raster|rt");
    check(o.shadow == "rt" || o.policy == "trace", "--blas-mode build requires --shadow-mode rt");
    check(o.cadence >= 0 && o.cadence <= 60 && o.frames >= 16 && o.frames <= 4800 && o.warmup >= 16 &&
              o.warmup <= 600 && o.width >= 64 && o.width <= 2560 && o.height >= 64 && o.height <= 1440 &&
              o.budget >= 32 * 1048576 && o.budget <= 1024ull * 1048576,
          "benchmark options outside bounded limits");
    return o;
}
int run(const Options& o) {
    auto bytes = read_content_file(o.model);
    check(bool(bytes), "cannot read model");
    auto decoded = read_model_data(*bytes, o.model);
    check(bool(decoded), "cannot decode model: " + diagnostics3d_text(decoded.diagnostics));
    check(decoded->asset_diagnostics.empty() && decoded->parts.size() == 4 && decoded->skeletons.empty() &&
              decoded->clips.empty(),
          "expected four static geometry parts from prepare_bistro.py");
    bytes.reset();
    u64 triangles = 0;
    for (const auto& part : decoded->parts) {
        check(!part.mesh.skinned() && !part.mesh.morphed(), "static geometry only");
        triangles += part.mesh.triangle_count();
    }
    check(triangles >= 4 && triangles <= 2000000, "geometry exceeds benchmark bound");
    App app;
    auto& window =
        app.create_window({.title = "Kin BLAS scene benchmark", .width = o.width, .height = o.height, .hidden = true});
    Renderer2D renderer(make_render_backend(window, false, true, true));
    Renderer3D r3d(renderer);
    std::array<Mesh3D, 4> meshes;
    for (u32 i = 0; i < 4; ++i) {
        auto mesh = r3d.create_mesh(decoded->parts[i].mesh);
        check(bool(mesh), "create benchmark mesh: " + diagnostics3d_text(mesh.diagnostics));
        meshes[i] = std::move(*mesh);
    }
    auto view = r3d.create_view({o.width, o.height}, {.samples = 1, .hdr = true}).value_or({});
    check(bool(view), "create benchmark view");
    Scene3D scene;
    // Bistro's start camera, fixed for every policy/cadence. Positive yaw turns toward +X.
    const Vec3f eye{-3.035f, 1.655f, 5.09f};
    scene.camera = Camera3D::look_at(eye, eye + Vec3f{.3371f, 0, -.9415f}, 75);
    scene.camera.z_far = 250;
    scene.lights.sun = {.direction = {.6f, .8f, .15f}, .color = {2.5f, 2.3f, 2.0f}};
    scene.lights.ambient = {.2f, .23f, .28f};
    scene.lights.shadow_area = {{-150, -30, -150}, {150, 100, 150}};
    // Same setup/device/CPU geometry in both modes. Raster retains its ordinary exact cache.
    scene.lights.shadow_cascades = 4;
    scene.lights.shadow_resolution = 2048;
    scene.lights.shadow_distance = 250;
    scene.lights.cache_shadows = true;
    const bool ray = o.shadow == "rt";
    scene.lights.ray_query_shadow.enabled = ray;
    scene.lights.ray_query_shadow.blas_fast_build = o.policy == "build";
    scene.lights.ray_query_shadow.max_native_bytes = o.budget;
    scene.lights.ray_query_shadow.max_distance = 250;
    scene.debug.native_gpu_timestamps = true;
    Material3D material{.color = Color::rgb(190, 184, 173)};
    material.roughness = .9f;
    material.double_sided = true;
    std::ofstream cpu(o.out + ".csv"), gpu(o.out + ".gpu.csv");
    check(cpu.is_open() && gpu.is_open(), "open benchmark outputs");
    cpu << std::setprecision(12)
        << "frame,replaced_mesh,mesh_upload_ms,cpu_render_ms,triangles,blas_builds,tlas_builds,native_bytes,"
           "allocations,"
           "frees,blas_creations,tlas_creations,descriptors,slot_reuses,ray_active,shadow_draws,shadow_cached,"
           "shadow_cascades,feature_bytes,gpu_texture_bytes,gpu_buffer_bytes,gpu_transfer_bytes,gpu_payload_bytes\n";
    gpu << std::setprecision(12)
        << "source_frame,observed_frame,mask,blas_builds,tlas_builds,sun_ms,geometry_ms,blas_ms,"
           "tlas_ms,rays_ms,main_ms,output_ms,view_ms\n";
    u32 revision = 0;
    int previous_replaced = -1;
    RenderDebugStats3D warmed;
    for (int frame = 0; frame < o.warmup + o.frames; ++frame) {
        int replaced = -1;
        const auto upload_start = Clock::now();
        if (frame && o.cadence && frame % o.cadence == 0) {
            replaced = int(revision++ % 4);
            auto mesh = r3d.create_mesh(decoded->parts[replaced].mesh);
            check(bool(mesh), "replacement mesh: " + diagnostics3d_text(mesh.diagnostics));
            meshes[replaced] = std::move(*mesh);
        }
        const auto upload_ms = elapsed(upload_start);
        scene.clear();
        for (u32 i = 0; i < 4; ++i)
            check(bool(scene.draw(meshes[i], decoded->parts[i].transform, material)), "submit benchmark mesh");
        const auto render_start = Clock::now();
        check(bool(r3d.render(view, scene)), "render benchmark view");
        const auto render_ms = elapsed(render_start);
        const auto& stats = r3d.debug_stats();
        check(stats.ray_shadow_active == ray && stats.ray_shadow_fallback.empty(),
              "unexpected shadow selection: " + stats.ray_shadow_fallback);
        check(stats.ray_shadow_blas_fast_build == (ray && o.policy == "build"), "BLAS policy was not applied");
        check(ray ? stats.shadow_draws == 0 && stats.shadow_cascades == 0
                  : stats.shadow_cascades == 4 && (stats.shadow_cached || stats.shadow_draws > 0),
              "requested raster shadow maps were not applied");
        // The existing cache confirms two identical recordings before retaining the map.
        if (!ray && frame >= 2 && replaced < 0 && previous_replaced < 0)
            check(stats.shadow_cached, "unchanged raster scene did not reuse shadow maps");
        check(stats.native_gpu_timing_supported && stats.native_gpu_timing_error.empty() &&
                  stats.native_gpu_timing_skipped == 0 && stats.native_gpu_query_pools == 1,
              "GPU timing refused/skipped: " + stats.native_gpu_timing_error);
        check(stats.ray_shadow_buffer_allocations == (ray ? 2u : 0u) && stats.ray_shadow_buffer_frees == 0 &&
                  stats.ray_shadow_native_bytes == (ray ? o.budget : 0) &&
                  stats.ray_shadow_descriptor_sets == (ray ? 64u : 0u),
              "native fixed allocation budget changed");
        if (frame == o.warmup - 1)
            warmed = stats;
        if (frame >= o.warmup)
            check(stats.ray_shadow_blas_creations == warmed.ray_shadow_blas_creations &&
                      stats.ray_shadow_tlas_creations == warmed.ray_shadow_tlas_creations,
                  "warmed native AS objects grew");
        for (u32 i = 0; i < stats.native_gpu_timing_count; ++i) {
            const auto& sample = stats.native_gpu_timings[i];
            gpu << sample.source_render - 1 << ',' << frame << ',' << sample.mask << ',' << sample.blas_builds << ','
                << sample.tlas_builds;
            for (double ms : sample.ms)
                gpu << ',' << ms;
            gpu << '\n';
        }
        const auto memory = renderer.backend_stats().gpu_memory;
        check(memory.available, "GPU memory ledger unavailable");
        cpu << frame << ',' << replaced << ',' << upload_ms << ',' << render_ms << ',' << stats.triangles << ','
            << stats.ray_shadow_blas_builds << ',' << stats.ray_shadow_tlas_builds << ','
            << stats.ray_shadow_native_bytes << ',' << stats.ray_shadow_buffer_allocations << ','
            << stats.ray_shadow_buffer_frees << ',' << stats.ray_shadow_blas_creations << ','
            << stats.ray_shadow_tlas_creations << ',' << stats.ray_shadow_descriptor_sets << ','
            << stats.ray_shadow_slot_reuses << ',' << stats.ray_shadow_active << ',' << stats.shadow_draws << ','
            << stats.shadow_cached << ',' << stats.shadow_cascades << ',' << stats.feature_bytes << ','
            << memory.texture_bytes << ',' << memory.buffer_bytes << ',' << memory.transfer_bytes << ','
            << memory.payload_bytes() << '\n';
        // No swapchain or timing-only wait/readback in the measurement loop.
        renderer.present();
        previous_replaced = replaced;
    }
    std::ofstream report(o.out + ".json");
    check(report.is_open(), "open report");
    const auto& stats = r3d.debug_stats();
    JsonWriter(report)
        .begin_object()
        .field("model", o.model)
        .field("blas_mode", o.policy)
        .field("shadow_mode", o.shadow)
        .field("shadow_resolution", scene.lights.shadow_resolution)
        .field("shadow_cascades_requested", scene.lights.shadow_cascades)
        .field("shadow_distance", scene.lights.shadow_distance)
        .field("shadow_cache_enabled", scene.lights.cache_shadows)
        .field("triangles", triangles)
        .field("meshes", 4)
        .field("rebuild_cadence", o.cadence)
        .field("replacements", revision)
        .field("warmup", o.warmup)
        .field("frames", o.frames)
        .field("width", o.width)
        .field("height", o.height)
        .field("native_bytes", stats.ray_shadow_native_bytes)
        .field("native_allocations", stats.ray_shadow_buffer_allocations)
        .field("native_frees", stats.ray_shadow_buffer_frees)
        .field("blas_creations", stats.ray_shadow_blas_creations)
        .field("tlas_creations", stats.ray_shadow_tlas_creations)
        .field("blas_builds", stats.ray_shadow_blas_builds)
        .field("tlas_builds", stats.ray_shadow_tlas_builds)
        .field("timestamp_period_ns", stats.native_gpu_timestamp_period_ns)
        .field("timestamp_valid_bits", stats.native_gpu_timestamp_valid_bits)
        .end_object();
    if (!o.screenshot.empty()) {
        auto target = renderer.create_render_target({o.width, o.height});
        Image image;
        {
            auto scope = renderer.scoped_render_target(target);
            renderer.clear(colors::black);
            renderer.draw_texture(view.texture(), {0, 0, float(o.width), float(o.height)});
            check(renderer.read_rgba({0, 0, float(o.width), float(o.height)}, image.rgba, image.size), "read capture");
        }
        renderer.present();
        check(save_image(image, o.screenshot), "save capture");
    }
    check(bool(cpu) && bool(gpu) && bool(report), "write benchmark results");
    return 0;
}
} // namespace
int run_material_bench(int argc, char** argv);

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == "--gi-bistro")
            return run_material_bench(argc, argv);
        return run(options(argc, argv));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "scene_bench: %s\n", e.what());
        return 1;
    }
}
