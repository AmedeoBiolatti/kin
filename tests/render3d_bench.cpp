#include <cassert>
// CPU costs of kin/render3d that need no window: `batch` (InstanceBatch3D edits: bounds and the change history a
// renderer reads), `wind` (a ParticleSystem3D of 20,000 live particles in gusts and turbulence). One line a case;
// `frames` (needs a GPU; not in `all`): whole renders of what several views, scenes, lights and emitters a frame cost,
// with the counters that say why (uploads, reused plans, memory), which no load on the machine changes.
// argv[1] picks the mode, default all. Use frames [case substring] [720|1440] to choose the view height.
// Medians of many frames, so a quiet machine matters (docs/rendering_3d.md,
// "Costs").

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <kin/platform/app.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/particles3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/render3d/scene3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <memory>
#include <vector>

using namespace kin;

namespace {

struct Lcg {
    u32 s = 12345;
    u32 next() {
        s = s * 1664525u + 1013904223u;
        return s >> 8;
    }
    f32 unit() { return static_cast<f32>(next()) / static_cast<f32>(1u << 24); }
};

double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// A batch of a mesh of 1 x 2 x 0.5 m in 8 groups of copies spread over a field; edits move copies a little, as a game
// does.
struct Field {
    static constexpr u32 count = 100'000, group_count = 8;
    InstanceBatch3D batch;
    Lcg rng;
    Field() {
        struct Fake final : IMeshBackend3D {};
        const Mesh3D mesh{std::make_shared<Fake>(), 24, 36, {{-0.5f, -1.0f, -0.25f}, {0.5f, 1.0f, 0.25f}}};
        std::vector<MeshInstance3D> copies(count);
        std::vector<InstanceGroup3D> groups;
        const u32 per = count / group_count;
        for (u32 g = 0; g < group_count; ++g) {
            groups.push_back({g * per, per});
            for (u32 i = 0; i < per; ++i) {
                const f32 x = static_cast<f32>(g) * 100.0f + rng.unit() * 90.0f, z = rng.unit() * 400.0f;
                copies[g * per + i] = {Mat4f::translation({x, rng.unit() * 5.0f, z}), colors::white, g * per + i + 1};
            }
        }
        batch = InstanceBatch3D::create(mesh, std::move(copies), std::move(groups)).value_or({});
    }
};

// What a renderer does with a batch each frame: the layout, the groups' bounds, the changed range, and the changed
// ranges one by one (a batch that cannot say gives the whole of it, in one).
struct Reads {
    InstanceBatch3D::ChangedRange changed{};
    std::size_t ranges = 0;
    u32 covered = 0;
    double sink = 0.0;
};
void read_batch(const InstanceBatch3D& batch, u64 since, Reads& out) {
    static std::vector<InstanceBatch3D::ChangedRange> ranges;
    out.sink += static_cast<double>(batch.layout_revision());
    for (const InstanceGroup3D& g : batch.groups())
        out.sink += g.world_bounds.max.x - g.world_bounds.min.x;
    out.changed = batch.changed_since(since);
    ranges.clear();
    batch.changed_ranges_since(since, ranges);
    out.ranges = ranges.size();
    out.covered = 0;
    for (const auto& r : ranges)
        out.covered += r.count;
}

// `edits` edits of `span` copies a frame (at scattered places, or spread evenly with a little jitter when span > 1).
// The values are made beforehand, 8 frames' worth that the run cycles through, so that only the batch is timed.
void batch_case(const char* name, u32 edits, u32 span) {
    Field f;
    struct Edit {
        u32 first;
        std::size_t at;
    };
    constexpr int cycle = 8, frames = 100;
    std::vector<std::vector<Edit>> plan(cycle);
    std::vector<MeshInstance3D> values;
    for (auto& frame : plan)
        for (u32 e = 0; e < edits; ++e) {
            const u32 first = span == 1 ? f.rng.next() % Field::count
                                        : (e * (Field::count / edits) + f.rng.next() % 1000) % (Field::count - span);
            frame.push_back({first, values.size()});
            for (u32 k = 0; k < span; ++k) {
                MeshInstance3D m = f.batch.instances()[first + k];
                m.transform.m[12] += (f.rng.unit() - 0.5f) * 0.2f;
                m.transform.m[14] += (f.rng.unit() - 0.5f) * 0.2f;
                values.push_back(m);
            }
        }
    std::vector<double> total, update_ms, read_ms;
    Reads reads;
    for (int frame = 0; frame < frames + 5; ++frame) {
        const u64 since = f.batch.revision();
        const double t0 = now_ms();
        for (const Edit& e : plan[frame % cycle])
            assert(f.batch.update(e.first, std::span<const MeshInstance3D>(values).subspan(e.at, span)));
        const double t1 = now_ms();
        read_batch(f.batch, since, reads);
        const double t2 = now_ms();
        if (frame >= 5) {
            total.push_back(t2 - t0);
            update_ms.push_back(t1 - t0);
            read_ms.push_back(t2 - t1);
        }
    }
    std::printf("batch %-26s %7.3f ms/frame (updates %7.3f, reads %7.3f), changed_since: first %u count %u, %zu ranges "
                "cover %u of %u [%g]\n",
                name, median(total), median(update_ms), median(read_ms), reads.changed.first, reads.changed.count,
                reads.ranges, reads.covered, Field::count, reads.sink > 0.0 ? 0.0 : 1.0);
}

void batch_mode() {
    batch_case("2000 edits of 1 (scattered)", 2000, 1);
    batch_case("16 edits of 1000 (contiguous)", 16, 1000);
}

// Particles alive in a cloud, the air with gusts and turbulence (or none): the cost of one update(1/60) (two 1/120 s
// steps).
void wind_case(const char* name, Vec3f extent, bool windy = true) {
    ParticleSystem3D system{5};
    ParticleDesc3D& d = system.desc;
    d.shape = ParticleShape3D::Box;
    d.extent = extent;
    d.rate = 0.0f;
    d.max_particles = 20000;
    d.lifetime = {60.0f, 60.0f};
    d.speed = {0.0f, 0.5f};
    d.spread = 180.0f;
    d.gravity = {0.0f, -1.2f, 0.0f};
    d.drag = 1.5f;
    d.wind_influence = 0.85f;
    system.transform = Mat4f::translation({0.0f, 12.0f, 0.0f});
    system.burst(20000);
    const Wind3D wind{.direction = {1.0f, 0.0f, 0.25f},
                      .speed = 6.0f,
                      .gust_strength = 0.5f,
                      .gust_period = 8.0f,
                      .gust_length = 60.0f,
                      .turbulence = 0.8f,
                      .turbulence_length = 5.0f};
    std::vector<double> ms;
    for (int i = 0; i < 125; ++i) {
        const double t0 = now_ms();
        system.update(1.0 / 60.0, windy ? &wind : nullptr);
        if (i >= 5)
            ms.push_back(now_ms() - t0);
    }
    const Vec3f p = system.particles()[0].position;
    std::printf("wind  %-26s %7.3f ms/update(1/60) (median of %zu), %zu particles alive, hash %016llx [%g]\n", name,
                median(ms), ms.size(), system.count(), static_cast<unsigned long long>(system.state_hash()),
                p.x * 0.0f);
}

void wind_mode() {
    wind_case("spread (36x24x36 m box)", {18.0f, 12.0f, 18.0f});
    wind_case("compact (3x3x3 m box)", {1.5f, 1.5f, 1.5f});
    wind_case("no wind, drag only", {18.0f, 12.0f, 18.0f}, false);
}

// Renders `scenes` (each into its own view) for a number of frames and prints the medians of the last half's CPU times
// and the last frame's counters, summed over the views. As in kin_draw_bench, bracket the timed frames with a
// one-pixel readback so the mean wall time includes completing the work on the GPU.
struct Frames {
    Renderer2D& renderer;
    Renderer3D r3d{renderer};
    const char* only = nullptr; // run only the cases whose name has this in it
    Vec2i extent{1280, 720};

    template <class Each> void run(const char* name, u32 views, const ViewOptions3D& options, Each&& each) {
        if (only && !std::strstr(name, only))
            return;
        std::vector<View3D> targets;
        for (u32 v = 0; v < views; ++v)
            targets.push_back(r3d.create_view(extent, options).value_or({}));
        std::vector<double> cpu, gpu, elapsed;
        u64 direct = 0, instances = 0, hits = 0, features = 0, slots = 0, pipelines = 0, draws = 0, merged = 0,
            shadow = 0, local_drawn = 0, local_cached = 0, probe_rows = 0, previous = 0, waits = 0;
        u64 sampled = renderer.backend_stats().gpu_frames_sampled;
        const char* count = std::getenv("KIN_BENCH_FRAMES"); // more for a profiler
        const u32 frames = count ? static_cast<u32>(std::max(2, std::atoi(count))) : 60;
        cpu.reserve(frames - frames / 2);
        gpu.reserve(frames - frames / 2);
        elapsed.reserve(frames - frames / 2);
        std::vector<u8> pixel;
        Vec2i size{};
        const auto drain = [&] {
            if (!renderer.read_rgba({0, 0, 1, 1}, pixel, size)) {
                std::fprintf(stderr, "%s: frame timing readback failed\n", name);
                std::exit(1);
            }
        };
        double start = 0;
        for (u32 f = 0; f < frames; ++f) {
            if (f == frames / 2)
                drain();
            const double frame_start = now_ms();
            if (f == frames / 2)
                start = frame_start;
            renderer.clear(colors::black);
            double ms = 0;
            direct = instances = hits = features = slots = draws = merged = shadow = local_drawn = local_cached =
                probe_rows = previous = waits = 0;
            for (u32 v = 0; v < views; ++v) {
                const bool ok = each(targets[v], v, f);
                if (!ok)
                    std::printf("%s: render failed: %s\n", name, diagnostics3d_text(r3d.diagnostics()).c_str());
                const auto& s = r3d.debug_stats();
                ms += s.cpu_ms;
                direct += s.direct_upload_bytes;
                instances += s.instance_upload_bytes;
                previous += s.retained_previous_upload_bytes;
                waits += s.device_waits;
                hits += s.draw_plan_hits;
                features += s.feature_bytes;
                slots += s.gpu_particle_slots;
                draws += s.draws;
                merged += s.main_merged_draws;
                shadow += s.shadow_draws;
                local_drawn += s.local_shadow_drawn;
                local_cached += s.local_shadow_cached;
                probe_rows += s.probe_copy_rows;
                if (f == 0 && v == 0)
                    pipelines = s.pipelines_made;
            }
            renderer.present();
            const auto& b = renderer.backend_stats();
            if (f >= frames / 2) {
                elapsed.push_back(now_ms() - frame_start);
                cpu.push_back(ms);
                if (b.gpu_frames_sampled != sampled && b.last_gpu_frame_span == 1)
                    gpu.push_back(b.last_gpu_frame_ms);
            }
            sampled = b.gpu_frames_sampled;
        }
        drain();
        const double wall = (now_ms() - start) / cpu.size();
        std::sort(elapsed.begin(), elapsed.end());
        const auto percentile = [&](u32 p) { return elapsed[(elapsed.size() * p - 1) / 100]; };
        std::printf(
            "%-28s cpu %7.3f ms  gpu %7.3f ms  wall %7.3f ms  records %9llu B  streamed %9llu B  plan hits %llu  "
            "draws %5llu (merged %5llu, shadow %5llu, local maps drawn %llu cached %llu, probe rows %llu)  "
            "targets %6.1f MB  particle slots %6llu  first frame's pipelines %llu  device %6.1f MB  "
            "%dp frame p50/p95/p99 %.3f/%.3f/%.3f ms  previous %llu B  waits %llu\n",
            name, median(cpu), gpu.empty() ? 0.0 : median(gpu), wall, (unsigned long long)direct,
            (unsigned long long)instances, (unsigned long long)hits, (unsigned long long)draws,
            (unsigned long long)merged, (unsigned long long)shadow, (unsigned long long)local_drawn,
            (unsigned long long)local_cached, (unsigned long long)probe_rows, double(features) / 1e6,
            (unsigned long long)slots, (unsigned long long)pipelines,
            double(renderer.backend_stats().gpu_memory.payload_bytes()) / 1e6, extent.y, percentile(50), percentile(95),
            percentile(99), (unsigned long long)previous, (unsigned long long)waits);
    }
};

void frames_mode(const char* only, Vec2i extent) {
    App app;
    auto& window = app.create_window({.title = "bench", .width = 1280, .height = 720, .hidden = true});
    Renderer2D renderer{make_render_backend(window, false, true)};
    renderer.set_gpu_timing_enabled(true);
    Frames f{renderer};
    f.only = only;
    f.extent = extent;
    if (!f.r3d.available()) {
        std::puts("frames: no GPU");
        return;
    }
    const Mesh3D box = f.r3d.create_mesh(meshes::box({0.6f, 0.6f, 0.6f})).value_or({});
    const Mesh3D floor = f.r3d.create_mesh(meshes::plane({200, 200})).value_or({});
    const auto field = [&](u32 n, f32 shift = 0.0f) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 30, 60}, {0, 0, 0}, 60);
        scene.lights.ambient = {0.2f, 0.2f, 0.2f};
        (void)scene.draw(floor, {}, {.color = Color::rgb(120, 120, 120)});
        for (u32 i = 0; i < n; ++i)
            (void)scene.draw(box, Mat4f::translation({f32(i % 100) - 50.0f + shift, 0.3f, f32(i / 100) - 50.0f}),
                             {.color = Color::rgb(u8(60 + i % 150), u8(80 + i % 90), 120)});
        return scene;
    };
    const ViewOptions3D plain{.samples = 1};
    {
        const Scene3D scene = field(8000);
        f.run("static scene", 1, plain, [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
    }
    {
        // As PlanarViews3D: a picture with the mirror stood in for, then the view with it as itself.
        Scene3D scene = field(8000);
        const std::size_t mirror = scene.draws().size();
        (void)scene.draw(floor, Mat4f::translation({0, 5, -40}) * Mat4f::scaling({0.1f, 1, 0.1f}), {.metallic = 1});
        f.run("a mirror in view", 2, plain, [&](View3D& v, u32 view, u32) {
            (void)scene.set_draw_material(mirror, view == 0
                                                      ? Material3D{.color = Color::rgb(200, 200, 200), .metallic = 1}
                                                      : Material3D{.color = colors::white, .roughness = 0.2f});
            return bool(f.r3d.render(v, scene));
        });
    }
    {
        const Scene3D a = field(8000), b = field(2000, 3.0f);
        f.run("two scenes", 2, plain, [&](View3D& v, u32 view, u32) { return bool(f.r3d.render(v, view ? b : a)); });
        // A world and a few things of a 3D HUD (an inventory's turning item, say), each in a view of its own.
        const Scene3D hud = field(5);
        f.run("a world and a 5-draw scene", 2, plain,
              [&](View3D& v, u32 view, u32) { return bool(f.r3d.render(v, view ? hud : a)); });
    }
    {
        Scene3D scene = field(8000);
        scene.taa.enabled = true;
        f.run("TAA, 4x MSAA view, HDR", 1, {.samples = 4, .hdr = true},
              [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
    }
    {
        // As the ECS draws (a batch per mesh and material, the scene made anew each frame): 20,000 copies, 200 of them
        // moved each frame.
        std::vector<MeshInstance3D> copies(20000);
        for (u32 i = 0; i < copies.size(); ++i)
            copies[i].transform = Mat4f::translation({f32(i % 200) * 0.5f - 50.0f, 0.3f, f32(i / 200) * 1.0f - 50.0f});
        InstanceBatch3D batch = InstanceBatch3D::create(box, copies).value_or({});
        for (const bool taa : {false, true}) {
            Scene3D scene;
            scene.taa.enabled = taa;
            f.run(taa ? "ECS batch, 200 moving, TAA" : "ECS batch, 200 moving", 1, {.samples = 1, .hdr = true},
                  [&](View3D& v, u32, u32 frame) {
                      for (u32 k = 0; k < 200; ++k) {
                          const u32 i = (frame * 200 + k * 97) % u32(copies.size());
                          copies[i].transform.m[13] = 0.3f + 0.1f * f32((frame + k) % 4);
                          (void)batch.update(i, std::span{&copies[i], 1});
                      }
                      scene.clear();
                      scene.camera = Camera3D::look_at({0, 30, 60}, {0, 0, 0}, 60);
                      scene.lights.ambient = {0.2f, 0.2f, 0.2f};
                      (void)scene.draw(floor, {}, {.color = Color::rgb(120, 120, 120)});
                      (void)scene.draw_instanced(batch, {.color = Color::rgb(90, 140, 120)});
                      return bool(f.r3d.render(v, scene));
                  });
        }
    }
    {
        Scene3D scene = field(8000);
        scene.lights.shadow_area = {{-60, -1, -60}, {60, 10, 60}};
        f.run("sun shadows (drawn each frame)", 1, plain,
              [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
        scene.lights.shadow_cascades = 4;
        f.run("sun shadows, 4 cascades", 1, plain, [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
        scene.lights.shadow_cascades = 1;
        scene.lights.cache_shadows = true;
        f.run("sun shadows, cached", 1, plain, [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
        f.run("sun shadows, cached, 2 cameras", 2, plain, [&](View3D& v, u32 view, u32) {
            scene.camera = Camera3D::look_at(view ? Vec3f{40, 20, 40} : Vec3f{0, 30, 60}, {0, 0, 0}, 60);
            return bool(f.r3d.render(v, scene));
        });
    }
    {
        // Four shadowed lamps in a row and four point-light maps: one camera looks along -x at two of them, the other
        // along +x at the other two (each view asks for its two; all four fit).
        Scene3D scene = field(2000);
        scene.lights.cache_shadows = true;
        scene.lights.max_shadowed_points = 4;
        for (u32 i = 0; i < 4; ++i) {
            PointLightSource3D lamp{.position = {f32(i) * 20.0f - 30, 4, 0}, .color = {4, 4, 4}, .radius = 8};
            lamp.shadow_enabled = true;
            scene.add_point_light(lamp);
        }
        const auto look = [&](u32 view) {
            scene.camera = Camera3D::look_at({0, 5, 0}, {view ? 1.0f : -1.0f, 4.5f, 0}, 60);
        };
        f.run("4 shadowed lamps, cached", 1, plain, [&](View3D& v, u32, u32) {
            look(0);
            return bool(f.r3d.render(v, scene));
        });
        f.run("4 shadowed lamps, cached, 2 cameras", 2, plain, [&](View3D& v, u32 view, u32) {
            look(view);
            return bool(f.r3d.render(v, scene));
        });
    }
    {
        // Baked lighting: 8,000 boxes a colour each, lit by the bake's probes (no lightmap UVs), filling the view; and
        // the same without the bake (what the probes' evaluation adds is the difference).
        MeshData3D ground = meshes::plane({60, 60});
        for (const MeshVertex3D& v : ground.vertices)
            ground.lightmap_uv.push_back({0.02f + 0.96f * v.uv.x, 0.02f + 0.96f * v.uv.y});
        const BakeSurface3D surfaces[] = {{.mesh = &ground}};
        Lights3D dark;
        dark.sun.color = {};
        dark.fill.color = {};
        dark.ambient = {};
        LightBakeSettings3D settings;
        settings.texels_per_unit = 2;
        settings.samples = 16;
        settings.bounces = 1;
        settings.probe_area = {{-30, -1, -30}, {30, 4, 30}};
        settings.probe_spacing = 2;
        settings.probe_samples = 64;
        BakeSky3D sky;
        sky.above = {0.4f, 0.5f, 0.7f};
        sky.below = {0.2f, 0.15f, 0.1f};
        auto data = bake_lighting(surfaces, dark, sky, settings);
        BakedLighting3D baked = data ? f.r3d.create_baked_lighting(*data).value_or({}) : BakedLighting3D{};
        Scene3D scene = field(8000);
        scene.camera = Camera3D::look_at({0, 8, 12}, {0, 0, -6}, 60); // (the boxes fill the picture)
        scene.lights = dark;
        for (const bool bake : {false, true}) {
            scene.baked_lighting = bake ? baked : BakedLighting3D{};
            f.run(bake ? "8,000 boxes, baked probes" : "8,000 boxes, no bake", 1, {.samples = 1, .hdr = true},
                  [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
        }
    }
    {
        Scene3D scene = field(2000);
        scene.fog.enabled = scene.fog.sun_shadows = scene.fog.volumetric.enabled = true;
        scene.fog.sun_scatter = 1;
        scene.lights.shadow_area = {{-60, -1, -60}, {60, 10, 60}};
        f.run("fog's shafts, 8-bit view", 1, plain, [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
    }
    {
        Scene3D scene = field(500);
        std::vector<GpuParticleSystem3D> smoke;
        for (u32 i = 0; i < 8; ++i) {
            ParticleDesc3D d;
            d.rate = 60;
            smoke.push_back(f.r3d.create_gpu_particles(d, i).value_or({}));
            (void)scene.draw_particles(smoke.back());
        }
        f.run("8 emitters, 100 live each", 1, plain, [&](View3D& v, u32, u32) {
            for (auto& s : smoke) {
                GpuParticleUpdate3D u;
                u.emitting = true;
                u.dt = 1.0f / 30;
                (void)f.r3d.update_gpu_particles(s, u);
            }
            return bool(f.r3d.render(v, scene));
        });
    }
    {
        Scene3D scene = field(2000);
        scene.camera = Camera3D::look_at({0, 2, 0}, {0, 1, -20}, 70);
        for (u32 i = 0; i < 200; ++i)
            scene.lights.points.push_back({.position = {f32(i % 20) * 2.0f - 20, 2, 12.0f - f32(i / 20) * 3.0f},
                                           .color = {1, 1, 1},
                                           .radius = 10});
        f.run("200 lamps round the camera", 1, plain,
              [&](View3D& v, u32, u32) { return bool(f.r3d.render(v, scene)); });
#ifdef KIN_BENCH_LIGHT_GRID
        std::printf("%-28s %u lights listed over the cells\n", "", f.r3d.debug_stats().light_grid_entries);
#endif
    }
}

} // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "all";
    const bool all = !std::strcmp(mode, "all");
    if (all || !std::strcmp(mode, "batch"))
        batch_mode();
    if (all || !std::strcmp(mode, "wind"))
        wind_mode();
    if (!std::strcmp(mode, "frames")) {
        if (argc > 3 && std::strcmp(argv[3], "720") && std::strcmp(argv[3], "1440")) {
            std::fprintf(stderr, "usage: kin_render3d_bench frames [case substring] [720|1440]\n");
            return 2;
        }
        const bool large = argc > 3 && !std::strcmp(argv[3], "1440");
        frames_mode(argc > 2 ? argv[2] : nullptr, large ? Vec2i{2560, 1440} : Vec2i{1280, 720});
    }
    return 0;
}
