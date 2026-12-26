// Asset-free GI comparison using the stock probe scheduler/update/resolve.
#include "gpu_renderer2d_backend.hpp"

#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <kin/assets/image.hpp>
#include <kin/core/json.hpp>
#include <kin/core/json_value.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <vector>

using namespace kin;
using namespace kin::gpu;
namespace {
void need(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why + ": " + SDL_GetError());
}
} // namespace
int run_probe_room(App& app, int argc, char** argv) {
    need(argc >= 4 && argc <= 9,
         "--gi-room rt|voxel|off OUTPUT_PREFIX [frames=360] [width=480] [rays=64] [counts=0] [case.json]");
    const std::string mode = argv[2], out = argv[3];
    const int frames = argc > 4 ? std::stoi(argv[4]) : 360, width = argc > 5 ? std::stoi(argv[5]) : 480,
              height = width * 3 / 4, rays = argc > 6 ? std::stoi(argv[6]) : 64;
    const int counts = argc > 7 ? std::stoi(argv[7]) : 0;
    JsonValue options;
    if (argc > 8) {
        std::ifstream input(argv[8]);
        need(input.is_open(), "GI room case file");
        const std::string text{std::istreambuf_iterator<char>(input), {}};
        auto parsed = parse_json(text);
        need(parsed.value && parsed.value->is_object(), "GI room case JSON object");
        options = std::move(*parsed.value);
        for (const auto& [key, value] : options.members()) {
            need(key == "fixture" || key == "spacing" || key == "per_render" || key == "phase" ||
                     key == "emission_only" || key == "sun_map" || key == "timestamps" || key == "adaptive" ||
                     key == "force_updates",
                 "unknown GI room case key");
            if (key == "fixture")
                need(value.is_string(), "GI room fixture string");
            else if (key == "spacing" || key == "per_render" || key == "phase") {
                const auto n = value.as_number();
                need(value.is_number() && std::isfinite(n) && n == std::floor(n) && n >= -1 && n <= 16384,
                     "bounded GI room integer");
            } else
                need(value.is_bool(), "GI room boolean option");
        }
    }
    const auto fixture = options.string_at("fixture", "historical");
    const bool isolated = fixture == "isolation-left" || fixture == "isolation-right" ||
                          fixture == "isolation-left-thick" || fixture == "isolation-right-thick";
    const int spacing = int(options.int_at("spacing", 4)), per_render = int(options.int_at("per_render", 1728)),
              fixed_phase = int(options.int_at("phase", -1));
    const bool timestamps = options.bool_at("timestamps", true), emission_only = options.bool_at("emission_only");
    need(
        (mode == "rt" || mode == "voxel" || mode == "off") && frames >= 1 && frames <= 1200 && width >= 96 &&
            width <= 1280 && rays >= 16 && rays <= 256 && (counts == 0 || (counts == 1 && mode == "rt")) &&
            (fixture == "historical" || fixture == "thick" || fixture == "dense" || fixture == "furnace" || isolated) &&
            (spacing == 2 || spacing == 4 || spacing == 8) && per_render >= 1 && per_render <= 16384 &&
            fixed_phase >= -1 && fixed_phase <= 2,
        "bounded GI room options");
    auto& window = app.create_window({.title = "probe GI room", .width = width, .height = height, .hidden = true});
    auto backend = std::make_unique<GpuRenderer2DBackend>(window, false, true);
    auto& device = backend->native_device();
    Renderer2D renderer(std::move(backend));
    Renderer3D r3d(renderer);
    const auto box_data = meshes::box({1, 1, 1});
    const bool has_sphere = fixture == "dense" || fixture == "furnace";
    const auto sphere_data = has_sphere ? meshes::sphere(1, 32, 16) : MeshData3D{};
    auto box = r3d.create_mesh(box_data).value_or({});
    auto sphere = has_sphere ? r3d.create_mesh(sphere_data).value_or({}) : Mesh3D{};
    auto view = r3d.create_view({width, height}, {.samples = 1, .hdr = true}).value_or({});
    need(bool(box) && bool(view) && (!has_sphere || bool(sphere)), "GI room resources");
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 2.1f, 7}, {0, 1.8f, -.4f}, 48);
    scene.camera.z_far = 30;
    if (isolated) {
        const float x = fixture.starts_with("isolation-right") ? 1.f : -1.f;
        scene.camera = Camera3D::look_at({x, 2, 1.5f}, {x, 0, -.5f}, 65);
        scene.camera.z_far = 30;
    }
    scene.lights.sun = {.direction = {.1f, .7f, -.5f}, .color = {3, 2.8f, 2.6f}};
    scene.lights.fill.color = {0, 0, 0};
    scene.lights.ambient = {.05f, .065f, .085f};
    if (emission_only) {
        scene.lights.sun.color = {0, 0, 0};
        scene.lights.ambient = {0, 0, 0};
    }
    if (fixture == "furnace") {
        scene.lights.sun.color = {0, 0, 0};
        scene.lights.ambient = {.5f, .5f, .5f};
    }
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
    gi.probes.spacing = u32(spacing);
    gi.probes.rays = static_cast<u32>(rays);
    gi.probes.per_render = u32(per_render);
    gi.probes.hysteresis = .9f;
    gi.probes.native_ray_query = mode == "rt";
    gi.probes.native_adaptive_updates = options.bool_at("adaptive");
    scene.debug.native_gi_force_updates = options.bool_at("force_updates");
    // Keep all GI work inside the timed stock graph; its voxel sun uses the existing march.
    scene.debug.gi_sun_map = options.bool_at("sun_map");
    scene.debug.native_gpu_timestamps = timestamps;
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
           "payload_bytes,frame_work_ms,gi_sun_map,gi_dispatches,gi_blocks,gi_triangles,gi_probes_updated,"
           "previous_frame_interval_ms,adaptive,wake_epoch,classification_slots\n";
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
                   "secondary_sun_queries,invalid_hits,classification_queries,settled_probes,lighting_probes\n";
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
                     q.primary_queries == q.lighting_probes * u32(rays) &&
                     q.lighting_probes <= q.inside_probes + q.active_probes &&
                     q.classification_queries <= (q.inside_probes + q.active_probes) * 16u &&
                     q.classification_queries % 16u == 0 && q.settled_probes <= q.active_probes &&
                     q.primary_queries == q.misses + q.front_hits + q.back_hits + q.invalid_hits &&
                     q.double_sided_back_hits <= q.back_hits &&
                     q.secondary_sun_queries <= q.front_hits + q.double_sided_back_hits && q.invalid_probes == 0 &&
                     q.invalid_hits == 0,
                 "GI room actual-query conservation");
            queries << sample.source_render - 1 << ',' << observed << ',' << q.scheduled_probes << ','
                    << q.scheduled_slots << ',' << q.sleeping_probes << ',' << q.inside_probes << ',' << q.active_probes
                    << ',' << q.invalid_probes << ',' << q.primary_queries << ',' << q.misses << ',' << q.front_hits
                    << ',' << q.back_hits << ',' << q.double_sided_back_hits << ',' << q.secondary_sun_queries << ','
                    << q.invalid_hits << ',' << q.classification_queries << ',' << q.settled_probes << ','
                    << q.lighting_probes << '\n';
            ++query_samples;
        }
    };
    struct Part {
        Vec3f at, size;
        Material3D material;
        bool sphere;
    };
    std::vector<Part> parts;
    parts.reserve(fixture == "dense" ? 266 : 10);
    const auto draw = [&](Vec3f at, Vec3f size, const Material3D& material, bool round = false) {
        need(bool(scene.draw(round ? sphere : box, Mat4f::translation(at) * Mat4f::scaling(size), material)),
             "GI room submission");
        if (argc > 8)
            parts.push_back({at, size, material, round});
    };
    RenderDebugStats3D warm;
    auto previous_frame_start = std::chrono::steady_clock::now();
    for (int frame = 0; frame < frames; ++frame) {
        const auto frame_start = std::chrono::steady_clock::now();
        const double interval_ms =
            std::chrono::duration<double, std::milli>(frame_start - previous_frame_start).count();
        previous_frame_start = frame_start;
        const int phase = fixed_phase >= 0 ? fixed_phase : frame < 120 ? 0 : frame < 240 ? 1 : 2;
        const float thickness = fixture == "thick" || fixture.ends_with("-thick") ? .6f : .06f;
        scene.clear();
        parts.clear();
        if (fixture == "furnace") {
            draw({0, 2, 0}, {1, 1, 1}, Material3D{}, true);
        } else {
            draw({0, -thickness / 2, 0}, {4.2f, thickness, 4.2f}, white);
            draw({0, 4 + thickness / 2, 0}, {4.2f, thickness, 4.2f}, white);
            draw({-2 - thickness / 2, 2, 0}, {thickness, 4, 4.2f}, red);
            draw({2 + thickness / 2, 2, 0}, {thickness, 4, 4.2f}, green);
            draw({-1.325f, 2, -2 - thickness / 2}, {1.35f, 4, thickness}, white);
            draw({1.325f, 2, -2 - thickness / 2}, {1.35f, 4, thickness}, white);
            draw({0, .85f, -2 - thickness / 2}, {1.3f, 1.7f, thickness}, white);
            draw({0, 3.55f, -2 - thickness / 2}, {1.3f, .9f, thickness}, white);
            draw({phase == 0 ? -.6f : 1.0f, .75f, -.2f}, {.6f, 1.5f, .6f}, white);
            emitter.set_emission(phase < 2 ? LinearRgb{2.5f, 2.5f, 2.5f} : LinearRgb{.2f, .2f, 2.5f});
            draw({isolated ? -1.f : .5f, 3.2f, -1.4f}, {1.2f, .04f, .7f}, emitter);
            if (isolated) {
                draw({0, 2, 2 + thickness / 2}, {4.2f, 4, thickness}, white);
                draw({0, 2.4f, -2 - thickness / 2}, {1.3f, 1.4f, thickness}, white);
                draw({0, 2, 0}, {thickness, 4, 4.2f}, white);
            }
            if (fixture == "dense")
                for (int y = 0; y < 4; ++y)
                    for (int z = 0; z < 8; ++z)
                        for (int x = 0; x < 8; ++x)
                            draw({-1.75f + .5f * x, .25f + .5f * y, -1.75f + .5f * z}, {.16f, .16f, .16f}, white, true);
        }
        const auto start = std::chrono::steady_clock::now();
        need(bool(r3d.render(view, scene)), "GI room render");
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        const auto& s = r3d.debug_stats();
        need(s.ray_gi_active == (mode == "rt") && s.ray_gi_fallback.empty(),
             "GI room native selection: " + s.ray_gi_fallback);
        need(s.device_waits == 0 && s.ray_gi_counting_active == bool(counts), "GI room asynchronous query mode");
        need(s.ray_gi_adaptive_active == (mode == "rt" && gi.probes.native_adaptive_updates),
             "GI room adaptive backend selection");
        record_queries(s, frame);
        need(mode == "off" || (s.gi_lit && s.gi_resolved && s.gi_rays > 0), "GI room probe update/resolve");
        need(!timestamps || (s.native_gpu_timing_supported && s.native_gpu_timing_error.empty() &&
                             s.native_gpu_timing_skipped == 0),
             "GI room timestamps: " + s.native_gpu_timing_error);
        if (frame == 95)
            warm = s;
        if (mode == "rt" && frame >= 96)
            need(s.ray_gi_allocations == warm.ray_gi_allocations && s.ray_gi_frees == 0 &&
                     s.ray_gi_as_creations == warm.ray_gi_as_creations &&
                     s.ray_gi_descriptor_sets == warm.ray_gi_descriptor_sets,
                 "warmed GI native allocation/object growth");
        renderer.present();
        const double frame_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frame_start).count();
        cpu << frame << ',' << phase << ',' << ms << ',' << s.triangles << ',' << s.gi_rays << ',' << s.gi_probes << ','
            << s.gi_resolved << ',' << s.ray_gi_active << ',' << s.ray_gi_blas_builds << ',' << s.ray_gi_tlas_builds
            << ',' << s.ray_gi_native_bytes << ',' << s.ray_gi_allocations << ',' << s.ray_gi_frees << ','
            << s.ray_gi_as_creations << ',' << s.ray_gi_descriptor_sets << ',' << s.shadow_draws << ','
            << s.shadow_cached << ',' << s.feature_bytes << ',' << renderer.backend_stats().gpu_memory.payload_bytes()
            << ',' << frame_ms << ',' << s.gi_sun_map << ',' << s.gi_dispatches << ',' << s.gi_blocks << ','
            << s.gi_triangles << ',' << s.gi_probes_updated << ',' << interval_ms << ',' << s.ray_gi_adaptive_active
            << ',' << s.ray_gi_wake_epoch << ',' << s.ray_gi_classification_slots << '\n';
        for (u32 i = 0; i < s.native_gpu_timing_count; ++i) {
            const auto& t = s.native_gpu_timings[i];
            gpu << t.source_render - 1 << ',' << frame << ',' << t.mask << ',' << t.blas_builds << ',' << t.tlas_builds;
            for (double value : t.ms)
                gpu << ',' << value;
            gpu << '\n';
        }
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
    if (argc > 8) {
        // Export the actual fixture, including Kin's generated triangle mesh, for independent reference rendering.
        std::ofstream file(out + ".scene.json");
        JsonWriter json(file);
        const auto vec = [&](Vec3f v) { json.begin_array().value(v.x).value(v.y).value(v.z).end_array(); };
        json.begin_object().field("schema", "kin.probe-room/1").field("width", width).field("height", height);
        json.key("eye");
        vec(scene.camera.position);
        json.key("target");
        vec(scene.camera.position + scene.camera.forward());
        json.field("fov", scene.camera.fov).field("exposure", 1.0).field("output", "aces-srgb");
        json.key("sun_direction");
        vec(scene.lights.sun.direction);
        json.key("sun_colour");
        vec({scene.lights.sun.color.r, scene.lights.sun.color.g, scene.lights.sun.color.b});
        json.key("ambient");
        vec({scene.lights.ambient.r, scene.lights.ambient.g, scene.lights.ambient.b});
        json.key("meshes").begin_array();
        for (const auto* mesh : {&box_data, &sphere_data}) {
            json.begin_object().key("positions").begin_array();
            for (const auto& vertex : mesh->vertices)
                vec(vertex.position);
            json.end_array().key("normals").begin_array();
            for (const auto& vertex : mesh->vertices)
                vec(vertex.normal);
            json.end_array().key("indices").begin_array();
            for (u32 index : mesh->indices)
                json.value(index);
            json.end_array().end_object();
        }
        json.end_array().key("parts").begin_array();
        for (const auto& part : parts) {
            const auto& m = part.material;
            const Vec3f albedo{srgb_to_linear(m.color.r / 255.f), srgb_to_linear(m.color.g / 255.f),
                               srgb_to_linear(m.color.b / 255.f)};
            const Vec3f emission = m.emission_mode == EmissionMode3D::Independent
                                       ? Vec3f{m.emission_color.r, m.emission_color.g, m.emission_color.b} * m.emissive
                                       : albedo * m.emissive;
            json.begin_object().field("mesh", part.sphere ? 1 : 0).key("at");
            vec(part.at);
            json.key("size");
            vec(part.size);
            json.key("albedo");
            vec(albedo);
            json.key("emission");
            vec(emission);
            json.field("roughness", m.roughness).field("metallic", m.metallic).end_object();
        }
        json.end_array().end_object();
        need(bool(file), "GI room scene export");
    }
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
        .field("fixture", fixture)
        .field("spacing", spacing)
        .field("per_render", per_render)
        .field("fixed_phase", fixed_phase)
        .field("emission_only", emission_only)
        .field("sun_map", scene.debug.gi_sun_map)
        .field("timestamps", timestamps)
        .field("adaptive", gi.probes.native_adaptive_updates)
        .field("adaptive_active", s.ray_gi_adaptive_active)
        .field("force_updates", scene.debug.native_gi_force_updates)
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
