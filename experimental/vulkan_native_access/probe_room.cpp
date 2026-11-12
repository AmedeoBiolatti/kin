// Asset-free GI comparison using the stock probe scheduler/update/resolve.
#include "gpu_renderer2d_backend.hpp"

#include <chrono>
#include <fstream>
#include <iomanip>
#include <kin/assets/image.hpp>
#include <kin/core/json.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>

using namespace kin;
using namespace kin::gpu;
namespace {
void need(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why + ": " + SDL_GetError());
}
} // namespace
int run_probe_room(App& app, int argc, char** argv) {
    need(argc >= 4 && argc <= 8, "--gi-room rt|voxel|off OUTPUT_PREFIX [frames=360] [width=480] [rays=64] [counts=0]");
    const std::string mode = argv[2], out = argv[3];
    const int frames = argc > 4 ? std::stoi(argv[4]) : 360, width = argc > 5 ? std::stoi(argv[5]) : 480,
              height = width * 3 / 4, rays = argc > 6 ? std::stoi(argv[6]) : 64;
    const int counts = argc > 7 ? std::stoi(argv[7]) : 0;
    need((mode == "rt" || mode == "voxel" || mode == "off") && frames >= 1 && frames <= 1200 && width >= 96 &&
             width <= 1280 && rays >= 16 && rays <= 256 && (counts == 0 || (counts == 1 && mode == "rt")),
         "bounded GI room options");
    auto& window = app.create_window({.title = "probe GI room", .width = width, .height = height, .hidden = true});
    auto backend = std::make_unique<GpuRenderer2DBackend>(window, false, true);
    auto& device = backend->native_device();
    Renderer2D renderer(std::move(backend));
    Renderer3D r3d(renderer);
    auto box = r3d.create_mesh(meshes::box({1, 1, 1})).value_or({});
    auto view = r3d.create_view({width, height}, {.samples = 1, .hdr = true}).value_or({});
    need(bool(box) && bool(view), "GI room resources");
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 2.1f, 7}, {0, 1.8f, -.4f}, 48);
    scene.camera.z_far = 30;
    scene.lights.sun = {.direction = {.1f, .7f, -.5f}, .color = {3, 2.8f, 2.6f}};
    scene.lights.fill.color = {0, 0, 0};
    scene.lights.ambient = {.05f, .065f, .085f};
    scene.lights.shadow_area = {{-3, -1, -3}, {3, 5, 3}};
    scene.lights.shadow_resolution = 1024;
    scene.lights.cache_shadows = true;
    auto& gi = scene.global_illumination;
    gi.enabled = mode != "off";
    gi.area = {{-3, -1, -3}, {3, 5, 3}};
    gi.cell = .125f;
    gi.levels = 1;
    gi.side = gi.height = 48;
    gi.emitters = GiEmitters3D::Probes;
    gi.probes.spacing = 4;
    gi.probes.rays = static_cast<u32>(rays);
    gi.probes.per_render = 1728;
    gi.probes.hysteresis = .9f;
    gi.probes.native_ray_query = mode == "rt";
    // Keep all GI work inside the timed stock graph; its voxel sun uses the existing march.
    scene.debug.gi_sun_map = false;
    scene.debug.native_gpu_timestamps = true;
    scene.debug.native_gi_query_counts = counts != 0;
    Material3D white, red, green, emitter;
    white.color = Color::rgb(205, 205, 205);
    red.color = Color::rgb(190, 40, 35);
    green.color = Color::rgb(35, 185, 50);
    emitter.color = colors::black;
    std::ofstream cpu(out + ".csv"), gpu(out + ".gpu.csv");
    need(cpu.is_open() && gpu.is_open(), "GI room report outputs");
    cpu << std::setprecision(12)
        << "frame,phase,cpu_render_ms,triangles,gi_rays,gi_probes,gi_resolved,ray_gi_active,blas_builds,tlas_builds,"
           "native_bytes,allocations,frees,as_creations,descriptors,shadow_draws,shadow_cached,feature_bytes,gpu_"
           "payload_bytes\n";
    gpu << std::setprecision(12)
        << "source_frame,observed_frame,mask,blas_builds,tlas_builds,sun_ms,geometry_ms,blas_ms,tlas_ms,gather_ms,main_"
           "ms,output_ms,view_ms\n";
    std::ofstream queries;
    u32 query_samples = 0;
    if (counts) {
        queries.open(out + ".queries.csv");
        need(queries.is_open(), "GI room query report");
        queries << "source_frame,observed_frame,scheduled_probes,scheduled_slots,sleeping_probes,inside_probes,"
                   "active_probes,invalid_probes,primary_queries,misses,front_hits,back_hits,double_sided_back_hits,"
                   "secondary_sun_queries,invalid_hits\n";
    }
    const auto record_queries = [&](const RenderDebugStats3D& s, int observed) {
        need(s.ray_gi_query_dropped == 0, "GI room query completion overflow");
        for (u32 i = 0; i < s.ray_gi_query_count; ++i) {
            const auto& sample = s.ray_gi_queries[i];
            const auto& q = sample.queries;
            need(counts && sample.source_render > 0 && sample.source_render <= u64(frames) &&
                     sample.source_render <= u64(observed),
                 "GI room query source render");
            need(q.scheduled_probes == q.sleeping_probes + q.inside_probes + q.active_probes + q.invalid_probes &&
                     q.scheduled_slots == q.scheduled_probes * u32(rays) &&
                     q.primary_queries == (q.inside_probes + q.active_probes) * u32(rays) &&
                     q.primary_queries == q.misses + q.front_hits + q.back_hits + q.invalid_hits &&
                     q.double_sided_back_hits <= q.back_hits &&
                     q.secondary_sun_queries <= q.front_hits + q.double_sided_back_hits && q.invalid_probes == 0 &&
                     q.invalid_hits == 0,
                 "GI room actual-query conservation");
            queries << sample.source_render - 1 << ',' << observed << ',' << q.scheduled_probes << ','
                    << q.scheduled_slots << ',' << q.sleeping_probes << ',' << q.inside_probes << ',' << q.active_probes
                    << ',' << q.invalid_probes << ',' << q.primary_queries << ',' << q.misses << ',' << q.front_hits
                    << ',' << q.back_hits << ',' << q.double_sided_back_hits << ',' << q.secondary_sun_queries << ','
                    << q.invalid_hits << '\n';
            ++query_samples;
        }
    };
    const auto draw = [&](Vec3f at, Vec3f size, const Material3D& material) {
        need(bool(scene.draw(box, Mat4f::translation(at) * Mat4f::scaling(size), material)), "GI room submission");
    };
    RenderDebugStats3D warm;
    for (int frame = 0; frame < frames; ++frame) {
        scene.clear();
        draw({0, -.03f, 0}, {4.2f, .06f, 4.2f}, white);
        draw({0, 4.03f, 0}, {4.2f, .06f, 4.2f}, white);
        draw({-2.03f, 2, 0}, {.06f, 4, 4.2f}, red);
        draw({2.03f, 2, 0}, {.06f, 4, 4.2f}, green);
        draw({-1.325f, 2, -2.03f}, {1.35f, 4, .06f}, white);
        draw({1.325f, 2, -2.03f}, {1.35f, 4, .06f}, white);
        draw({0, .85f, -2.03f}, {1.3f, 1.7f, .06f}, white);
        draw({0, 3.55f, -2.03f}, {1.3f, .9f, .06f}, white);
        draw({frame < 120 ? -.6f : 1.0f, .75f, -.2f}, {.6f, 1.5f, .6f}, white);
        emitter.set_emission(frame < 240 ? LinearRgb{2.5f, 2.5f, 2.5f} : LinearRgb{.2f, .2f, 2.5f});
        draw({.5f, 3.2f, -1.4f}, {1.2f, .04f, .7f}, emitter);
        const auto start = std::chrono::steady_clock::now();
        need(bool(r3d.render(view, scene)), "GI room render");
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        const auto& s = r3d.debug_stats();
        need(s.device_waits == 0 && s.ray_gi_counting_active == bool(counts), "GI room asynchronous query mode");
        record_queries(s, frame);
        need(s.ray_gi_active == (mode == "rt") && s.ray_gi_fallback.empty(),
             "GI room native selection: " + s.ray_gi_fallback);
        need(mode == "off" || (s.gi_lit && s.gi_resolved && s.gi_rays > 0), "GI room probe update/resolve");
        need(s.native_gpu_timing_supported && s.native_gpu_timing_error.empty() && s.native_gpu_timing_skipped == 0,
             "GI room timestamps: " + s.native_gpu_timing_error);
        if (frame == 95)
            warm = s;
        if (mode == "rt" && frame >= 96)
            need(s.ray_gi_allocations == warm.ray_gi_allocations && s.ray_gi_frees == 0 &&
                     s.ray_gi_as_creations == warm.ray_gi_as_creations &&
                     s.ray_gi_descriptor_sets == warm.ray_gi_descriptor_sets,
                 "warmed GI native allocation/object growth");
        cpu << frame << ','
            << (frame < 120   ? 0
                : frame < 240 ? 1
                              : 2)
            << ',' << ms << ',' << s.triangles << ',' << s.gi_rays << ',' << s.gi_probes << ',' << s.gi_resolved << ','
            << s.ray_gi_active << ',' << s.ray_gi_blas_builds << ',' << s.ray_gi_tlas_builds << ','
            << s.ray_gi_native_bytes << ',' << s.ray_gi_allocations << ',' << s.ray_gi_frees << ','
            << s.ray_gi_as_creations << ',' << s.ray_gi_descriptor_sets << ',' << s.shadow_draws << ','
            << s.shadow_cached << ',' << s.feature_bytes << ',' << renderer.backend_stats().gpu_memory.payload_bytes()
            << '\n';
        for (u32 i = 0; i < s.native_gpu_timing_count; ++i) {
            const auto& t = s.native_gpu_timings[i];
            gpu << t.source_render - 1 << ',' << frame << ',' << t.mask << ',' << t.blas_builds << ',' << t.tlas_builds;
            for (double value : t.ms)
                gpu << ',' << value;
            gpu << '\n';
        }
        renderer.present();
    }
    auto target = renderer.create_render_target({width, height});
    Image image;
    {
        auto scope = renderer.scoped_render_target(target);
        renderer.clear(colors::black);
        renderer.draw_texture(view.texture(), {0, 0, float(width), float(height)});
        need(renderer.read_rgba({0, 0, float(width), float(height)}, image.rgba, image.size), "GI room capture");
    }
    renderer.present();
    need(save_image(image, out + ".png"), "GI room save capture");
    const auto s = r3d.debug_stats();
    if (counts) {
        // Outside both timing loops, after the requested final image is captured. No new counted dispatch.
        device.wait_idle();
        scene.debug.native_gi_query_counts = false;
        need(bool(r3d.render(view, scene)), "GI room query drain");
        record_queries(r3d.debug_stats(), frames);
        renderer.present();
        need(query_samples == u32(frames) && bool(queries), "GI room complete query coverage");
    }
    std::ofstream report(out + ".json");
    JsonWriter(report)
        .begin_object()
        .field("mode", mode)
        .field("frames", frames)
        .field("width", width)
        .field("height", height)
        .field("rays_per_probe", rays)
        .field("query_counts", bool(counts))
        .field("query_samples", query_samples)
        .field("query_drain_renders", counts ? 1 : 0)
        .field("probe_rays", s.gi_rays)
        .field("probes", s.gi_probes)
        .field("native_bytes", s.ray_gi_native_bytes)
        .field("native_allocations", s.ray_gi_allocations)
        .field("native_frees", s.ray_gi_frees)
        .field("native_as_creations", s.ray_gi_as_creations)
        .field("native_descriptors", s.ray_gi_descriptor_sets)
        .field("blas_builds", s.ray_gi_blas_builds)
        .field("tlas_builds", s.ray_gi_tlas_builds)
        .field("gi_resolved", s.gi_resolved)
        .field("native_active", s.ray_gi_active)
        .field("native_error", s.ray_gi_fallback)
        .end_object();
    need(bool(cpu) && bool(gpu) && bool(report), "GI room output write");
    return 0;
}
