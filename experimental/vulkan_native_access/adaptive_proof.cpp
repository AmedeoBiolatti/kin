// Native adaptive GI: analytic query budgets and end-to-end wake-up/recovery.
#include "gpu_native_ray_resources.hpp"
#include "gpu_native_ray_scene.hpp"
#include "gpu_renderer2d_backend.hpp"

#include <cstring>
#include <functional>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <map>

using namespace kin;
using namespace kin::gpu;
namespace {
void need(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why + ": " + SDL_GetError());
}
void upload(GpuDevice& device, const GpuTexture& texture, u32 w, u32 h, u32 depth, std::span<const u16> values) {
    SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = u32(values.size_bytes())};
    auto* transfer = SDL_CreateGPUTransferBuffer(device.handle(), &info);
    need(transfer, "adaptive upload staging");
    auto* mapped = SDL_MapGPUTransferBuffer(device.handle(), transfer, false);
    need(mapped, "adaptive upload mapping");
    std::memcpy(mapped, values.data(), values.size_bytes());
    SDL_UnmapGPUTransferBuffer(device.handle(), transfer);
    auto frame = device.begin_frame();
    auto* pass = SDL_BeginGPUCopyPass(frame.command_buffer());
    SDL_GPUTextureTransferInfo source{.transfer_buffer = transfer, .pixels_per_row = w, .rows_per_layer = h};
    SDL_GPUTextureRegion target{.texture = texture.handle(), .w = w, .h = h, .d = depth};
    SDL_UploadToGPUTexture(pass, &source, &target, false);
    SDL_EndGPUCopyPass(pass);
    frame.submit();
    device.wait_idle();
    SDL_ReleaseGPUTransferBuffer(device.handle(), transfer);
}
std::vector<u8> capture(Renderer2D& renderer, const View3D& view) {
    auto target = renderer.create_render_target({64, 64});
    std::vector<u8> pixels;
    Vec2i extent;
    {
        auto scope = renderer.scoped_render_target(target);
        renderer.clear(colors::black);
        renderer.draw_texture(view.texture(), {0, 0, 64, 64});
        need(renderer.read_rgba({0, 0, 64, 64}, pixels, extent), "adaptive stock capture");
    }
    renderer.present();
    return pixels;
}
} // namespace
void check_native_adaptive_probes(App& app) {
    auto& window = app.create_window({.title = "adaptive native GI proof", .width = 96, .height = 96, .hidden = true});
    auto backend = std::make_unique<GpuRenderer2DBackend>(window, false, true);
    auto& device = backend->native_device();
    Renderer2D renderer(std::move(backend));
    Renderer3D r3d(renderer);
    {
        const auto usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        auto probes = device.create_volume(2, 2, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
        auto ir = device.create_volume(16, 16, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
        auto mo = device.create_volume(32, 32, 2, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, usage);
        std::vector<u16> data(32, 0);
        data[3] = 0x3c00;
        upload(device, probes, 2, 2, 2, data);
        upload(device, ir, 16, 16, 2, std::vector<u16>(16 * 16 * 2 * 4, 0));
        upload(device, mo, 32, 32, 2, std::vector<u16>(32 * 32 * 2 * 2, 0));
        auto plane = r3d.create_mesh(meshes::plane({100, 100})).value_or({});
        Material3D material;
        material.set_emission({.4f, .2f, .1f});
        Scene3D scene;
        scene.global_illumination.emitters = GiEmitters3D::Probes;
        scene.lights.fill.color = {0, 0, 0};
        auto source = [&](float z) {
            scene.clear();
            need(bool(scene.draw(plane, Mat4f::translation({0, 0, z}) * Mat4f::rotation_x(-90), material)),
                 "adaptive plane");
        };
        source(2);
        NativeRayScene cache(device, KIN_VK_SHADOW_SHADER);
        NativeRayProbes p;
        p.probes[0] = {2, 2, 2, 0};
        p.probes[1] = {.3f, .1f, 1, 1};
        p.probes[2] = {0, 0, 0, 1};
        p.batch = {0, 1, 16, 0};
        p.sun_direction = {0, 0, -1, 1};
        p.ambient = p.ground = {.05f, .1f, .2f, 0};
        p.tuning = {200, .002f, .001f, 0};
        const u32 zero = 0;
        auto list = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, &zero, 4);
        GpuBuffer rays;
        auto log = std::make_shared<NativeProbeQueryLog>();
        u64 serial = 0;
        std::string error;
        const auto shader = NativeRayResources::read_shader(KIN_VK_PROBE_ADAPTIVE_COUNTED_SHADER);
        auto prepare = [&] { need(cache.prepare_probes(scene, shader, error, true, true), error); };
        auto seed = [&](u32 n, std::array<u32, 4> state = {7, 0, 0, 0}) {
            p.batch[2] = n;
            p.adaptive = {n + 16, 7, 0, 0};
            std::vector<u32> words((n + 16 + 8) * 4, 0);
            std::memcpy(words.data() + p.adaptive[0] * 4, state.data(), 16);
            rays = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                                            SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                                        words.data(), u32(words.size() * 4));
        };
        std::vector<u8> bytes;
        auto run = [&] {
            prepare();
            auto frame = device.begin_frame();
            need(cache.record_probes(frame, rays, list, probes, ir, mo, p, error, {}, log, ++serial), error);
            frame.submit();
            need(device.read_buffer(rays.handle(), 0, u32(rays.size()), bytes), "adaptive gather readback");
            cache.collect_probe_queries();
            std::array<NativeGiQuerySample3D, 9> samples;
            need(log->take(samples) == 1 && samples[0].source_render == serial, "adaptive query attribution");
            return samples[0].queries;
        };
        seed(16);
        auto q = run();
        need(q.classification_queries == 16 && q.primary_queries == 16 && q.lighting_probes == 1 && q.front_hits == 8 &&
                 q.misses == 8,
             "additional fixed diagnostic budget is separate from lighting outcomes");
        const auto diagnostics = std::vector<u8>(bytes.begin(), bytes.begin() + 256);
        p.rotation = Mat4f::rotation_y(37);
        run();
        need(std::equal(diagnostics.begin(), diagnostics.end(), bytes.begin()),
             "classification directions do not rotate with lighting");
        std::array<u32, 4> state;
        std::memcpy(state.data(), bytes.data() + p.adaptive[0] * 16, 16);
        need(state[3] == 2, "persistent state survives successive submissions");
        p.rotation = Mat4f::identity();
        source(-2);
        seed(16);
        q = run();
        need(q.classification_queries == 16 && q.primary_queries == 0 && q.secondary_sun_queries == 0 &&
                 q.lighting_probes == 0,
             "inside probes issue only diagnostic queries");
        material.double_sided = true;
        source(-2);
        q = run();
        need(q.primary_queries == 16 && q.double_sided_back_hits == 8, "double-sided backs are not classified inside");
        material.double_sided = false;
        source(2);
        data[3] = 0xbc00;
        upload(device, probes, 2, 2, 2, data);
        q = run();
        need(q.inside_probes == 1 && q.lighting_probes == 1 && q.primary_queries == 16,
             "a recovered inside probe traces lighting in the same visit");
        data[3] = 0x3c00;
        upload(device, probes, 2, 2, 2, data);
        seed(16, {7, 8, 100, 0});
        u32 skipped = 0, classification = 0, lighting = 0;
        for (int i = 0; i < 8; ++i) {
            q = run();
            skipped += q.settled_probes;
            classification += q.classification_queries;
            lighting += q.primary_queries;
        }
        need(skipped == 7 && classification == 16 && lighting == 16, "settled probes refresh once per eight visits");
        p.adaptive[2] = 1;
        q = run();
        need(q.settled_probes == 0 && q.primary_queries == 16, "continuous control bypasses convergence");
        p.adaptive[2] = 0;
        p.adaptive[1] = 8;
        q = run();
        need(q.primary_queries == 16 && q.classification_queries == 16, "new wake epoch overrides convergence");
        seed(256);
        q = run();
        need(q.primary_queries == 256 && q.classification_queries == 16,
             "maximum lighting budget retains separate diagnostics");
        // Cancellation must not modify persistent state or publish a completed sample.
        seed(16);
        prepare();
        {
            auto cancelled = device.begin_frame();
            need(cache.record_probes(cancelled, rays, list, probes, ir, mo, p, error, {}, log, ++serial), error);
        }
        need(device.read_buffer(rays.handle(), p.adaptive[0] * 16, 16, bytes), "cancelled state readback");
        std::memcpy(state.data(), bytes.data(), 16);
        cache.collect_probe_queries();
        need(state == std::array<u32, 4>{7, 0, 0, 0} && log->count == 0,
             "cancelled adaptive recording leaves state unchanged");
        // Two queued command buffers read/modify the same backing in queue order.
        prepare();
        auto first = device.begin_frame();
        need(cache.record_probes(first, rays, list, probes, ir, mo, p, error, {}, log, ++serial), error);
        prepare();
        auto second = device.begin_frame();
        need(cache.record_probes(second, rays, list, probes, ir, mo, p, error, {}, log, ++serial), error);
        first.submit();
        second.submit();
        need(device.read_buffer(rays.handle(), p.adaptive[0] * 16, 16, bytes), "queued adaptive state readback");
        std::memcpy(state.data(), bytes.data(), 16);
        cache.collect_probe_queries();
        need(state[3] == 2 && log->count == 2, "queued adaptive state updates are ordered and retained");
    }
    // A dark static scene is an exact convergence case; changing inputs must release every settled candidate.
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 2, 6}, {0, 0, 0}, 50);
    scene.lights.fill.color = scene.lights.sun.color = scene.lights.ambient = {0, 0, 0};
    auto& gi = scene.global_illumination;
    gi.enabled = true;
    gi.area = {{-2, -1, -2}, {2, 3, 2}};
    gi.cell = .125f;
    gi.side = gi.height = 32;
    gi.levels = 1;
    gi.emitters = GiEmitters3D::Probes;
    gi.probes.rays = 16;
    gi.probes.per_render = 512;
    gi.probes.hysteresis = .9f;
    gi.probes.native_ray_query = true;
    gi.probes.native_adaptive_updates = true;
    scene.debug.native_gi_query_counts = true;
    auto cube = r3d.create_mesh(meshes::box({1, 1, 1})).value_or({});
    auto floor = r3d.create_mesh(meshes::plane({4, 4})).value_or({});
    Material3D glow;
    glow.color = colors::black;
    bool box = true, extra = false;
    auto submit = [&] {
        scene.clear();
        need(bool(scene.draw(floor, Mat4f::translation({0, -.75f, 0}), {})), "adaptive floor");
        if (box)
            need(bool(scene.draw(cube, Mat4f::identity(), glow)), "adaptive cube");
        if (extra)
            need(bool(scene.draw(cube, Mat4f::translation({1, 2, 1}) * Mat4f::scaling({.6f, .6f, .6f}), {})),
                 "adaptive distant cube");
    };
    submit();
    {
        // The same ray sequence in two views. Read indirect light alone so that changing
        // the sun cannot pass this check by changing the direct term on the receiver.
        auto fixed = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        auto responsive = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        scene.debug.gi_view = GiView3D::Irradiance;
        auto compare = [&](float sunlight, int frames, bool turned = false) {
            scene.lights.sun.color = {sunlight, sunlight, sunlight};
            for (int i = 0; i < frames; ++i) {
                for (auto* v : {&fixed, &responsive}) {
                    gi.probes.native_adaptive_history = v == &responsive;
                    need(bool(r3d.render(*v, scene)), "sun history render");
                    const auto& s = r3d.debug_stats();
                    need(s.ray_gi_active && s.ray_gi_adaptive_active && s.gi_rays == 512 * 16 &&
                             s.ray_gi_classification_slots == 512 * 16 && !s.device_waits,
                         "sun history preserves both native ray budgets");
                }
                renderer.present();
            }
            const auto a = capture(renderer, fixed), b = capture(renderer, responsive);
            if (turned) {
                need(a != b, "accumulated sun motion shortens history");
            } else if (sunlight > 0) {
                need(a == b, "static sun and small changes preserve normal history");
            } else {
                u64 baseline = 0, reduced = 0;
                for (std::size_t i = 0; i < a.size(); i += 4) {
                    baseline += a[i];
                    reduced += b[i];
                }
                need(baseline > 0 && reduced < baseline, "less indirect light remains after the sun turns off");
            }
        };
        const auto initial_direction = scene.lights.sun.direction;
        scene.lights.sun.direction = {0, 1, 0};
        compare(2.f, 24);
        scene.lights.sun.direction = {0, 5, 0}; // magnitude alone cannot trigger a turn
        compare(1.95f, 1);
        scene.lights.sun.direction = {.06f, 1, 0};
        compare(1.95f, 1);
        scene.lights.sun.direction = {.12f, 1, 0};
        compare(1.95f, 1, true); // two small turns together exceed the threshold
        compare(0.f, 2);

        // Independent views start cold. A red emitter switches beside steady green sunlight.
        fixed = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        responsive = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        scene.lights.sun.color = {0, 1, 0};
        const auto lamp = [&](float strength, int frames) {
            glow.set_emission({1, 0, 0}, strength);
            submit();
            for (int i = 0; i < frames; ++i) {
                for (auto* v : {&fixed, &responsive}) {
                    gi.probes.native_adaptive_history = v == &responsive;
                    need(bool(r3d.render(*v, scene)), "lamp history render");
                    const auto& s = r3d.debug_stats();
                    need(s.ray_gi_active && s.ray_gi_adaptive_active && s.gi_rays == 512 * 16 &&
                             s.ray_gi_classification_slots == 512 * 16 && !s.device_waits,
                         "lamp history preserves both native ray budgets");
                }
                renderer.present();
            }
            const auto a = capture(renderer, fixed), b = capture(renderer, responsive);
            u64 red_a = 0, red_b = 0, green = 0;
            for (std::size_t i = 0; i < a.size(); i += 4) {
                red_a += a[i];
                red_b += b[i];
                green += a[i + 1];
                need(a[i + 1] == b[i + 1], "lamp response leaves the sunlight channel intact");
            }
            need(green > 0, "sunlit receivers in lamp fixture");
            return std::pair{red_a, red_b};
        };
        const auto steady = lamp(1.f, 24);
        need(steady.first && steady.first == steady.second, "steady emitter keeps normal history");
        const auto small = lamp(.98f, 1);
        need(small.first == small.second, "small emission edits keep normal history");
        const auto off = lamp(0.f, 2);
        need(off.first > off.second, "less indirect emission remains after switch-off");
        lamp(0.f, 24);
        const auto on = lamp(.98f, 2);
        need(on.first < on.second, "indirect emission returns faster after switch-on");

        // Warm both groups, then update just one probe per frame. The other 511
        // probes must reflect the current lamp gains without a new gather.
        using Group = Material3D::EmissionGroup;
        glow.native_emission_group = Group::A;
        scene.lights.sun.color = {0, 0, 0};
        scene.lights.ambient = {0, .2f, 0};
        const auto groups = [&](float red, float blue, int frames) {
            glow.set_emission({1, 0, 0}, red);
            submit();
            auto other = glow;
            other.native_emission_group = Group::B;
            other.set_emission({0, 0, 1}, blue);
            need(bool(scene.draw(cube, Mat4f::translation({1.25f, 0, 0}), other)), "second lamp");
            for (int i = 0; i < frames; ++i) {
                need(bool(r3d.render(responsive, scene)), "grouped adaptive render");
                const auto& s = r3d.debug_stats();
                const auto slots = gi.probes.per_render * 16;
                need(s.ray_gi_active && s.ray_gi_adaptive_active && s.gi_rays == slots &&
                         s.ray_gi_classification_slots == slots && !s.device_waits, "grouped adaptive budgets");
                renderer.present();
            }
            const auto pixels = capture(renderer, responsive);
            std::array<u64, 3> rgb{};
            for (std::size_t i = 0; i < pixels.size(); i += 4)
                for (u32 j = 0; j < 3; ++j)
                    rgb[j] += pixels[i + j];
            return rgb;
        };
        const auto both = groups(1, 1, 24);
        gi.probes.per_render = 1;
        const auto dimmed = groups(.25f, .5f, 1);
        const auto blue = groups(0, 1, 1);
        const auto red = groups(1, 0, 1);
        const auto sky = groups(0, 0, 1);
        const auto restored = groups(1, 1, 1);
        // The irradiance debug view has a non-black background even when all illumination is zero.
        scene.lights.ambient = {0, 0, 0};
        gi.probes.per_render = 512;
        responsive = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        const auto dark = groups(0, 0, 1);
        need(blue[0] == dark[0] && red[2] == dark[2] && sky[0] == dark[0] && sky[2] == dark[2],
             "a direct swap removes muted lamps even on unvisited probes");
        need(dimmed[0] > dark[0] && dimmed[0] < both[0] && dimmed[2] > dark[2] && dimmed[2] < both[2],
             "both groups dim before the next sweep");
        need(red[0] > dark[0] && blue[2] > dark[2] && both[0] > dark[0] && both[2] > dark[2] &&
                 restored[0] > dark[0] && restored[2] > dark[2], "only active lamps contribute");
        for (const auto& rgb : {both, dimmed, blue, red, sky, restored})
            need(rgb[1] > dark[1], "the sky survives each lamp switch");
        // Identical lamps in one group can diverge. Their separate voxel colours must follow the
        // actual materials, even when the probe gather has to retire its shared reference.
        responsive = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        auto lamps = [&](LinearRgb first, LinearRgb second) {
            glow.set_emission(first, .5f);
            scene.clear();
            need(bool(scene.draw(cube, Mat4f::identity(), glow)), "first tinted lamp");
            // Keep the two draws separate even while their materials match.
            need(bool(scene.draw(floor, Mat4f::translation({0, -.75f, 0}), {})), "floor between lamp draws");
            auto other = glow;
            other.emission_color = second;
            need(bool(scene.draw(cube, Mat4f::translation({1.25f, 0, 0}), other)), "second tinted lamp");
        };
        auto voxels = [&](GiView3D mode, bool native, bool rebuild) {
            scene.debug.gi_view = mode;
            need(bool(r3d.render(responsive, scene)), "tinted voxel render");
            const auto& s = r3d.debug_stats();
            need(s.ray_gi_active == native && s.gi_built == rebuild && (s.gi_blocks != 0) == rebuild,
                 "unexpected voxel rebuild or backend for debug view " + std::to_string(int(mode)) +
                     ", active " + std::to_string(s.ray_gi_active) + ", blocks " + std::to_string(s.gi_blocks));
            renderer.present();
            GiScene3D result;
            need(r3d.read_gi_scene(responsive, result).value_or(false), "tinted voxel readback");
            return result;
        };
        lamps({1, 1, 1}, {1, 1, 1});
        const auto white = voxels(GiView3D::Emission, true, true);
        lamps({1, .5f, 0}, {0, .25f, 1});
        const auto tinted = voxels(GiView3D::Emission, true, false);
        need(tinted.distance == white.distance && tinted.albedo == white.albedo && tinted.normal == white.normal,
             "tint preserves voxel geometry and albedo");
        bool warm = false, cool = false;
        for (std::size_t i = 0; i < white.emission.size(); i += 3) {
            if (white.emission[i] == 0)
                continue;
            const Vec3f c{tinted.emission[i], tinted.emission[i + 1], tinted.emission[i + 2]};
            if (c == Vec3f{.5f, .25f, 0})
                warm = true;
            else if (c == Vec3f{0, .125f, .5f})
                cool = true;
            else
                need(false, "voxel RGB follows the current material including zero channels");
        }
        need(warm && cool, "both lamps have independent voxel gain");
        const auto emission = capture(renderer, responsive);
        const auto centre = 4 * (32 * 64 + 32);
        need(emission[centre] > emission[centre + 1] && emission[centre + 1] > emission[centre + 2],
             "emission view applies the warm lamp's gain");
        voxels(GiView3D::Radiance, true, false);
        const auto radiance = capture(renderer, responsive);
        need(radiance[centre] > radiance[centre + 1] && radiance[centre + 1] > radiance[centre + 2],
             "radiance view lights the black lamp with its current emission");
        scene.lights.fill.color = {.1f, 0, 0}; // unsupported by the native gather
        const auto fallback = voxels(GiView3D::Emission, false, true);
        need(fallback.emission == tinted.emission && capture(renderer, responsive) == emission,
             "the first fallback frame keeps both lamp colours");
        scene.lights.fill.color = {0, 0, 0};
        need(voxels(GiView3D::Emission, true, true).emission == tinted.emission,
             "native re-entry restores the grouped voxel representation");
        if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(device.handle()), "kin.vulkan.rt.maps", false)) {
            const u8 magenta[] = {255, 0, 255, 255};
            glow.emissive_texture = renderer.create_texture_from_rgba(magenta, {1, 1});
            responsive = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
            lamps({1, 1, 1}, {1, 1, 1});
            voxels(GiView3D::Emission, true, true);
            lamps({1, .5f, 0}, {0, .25f, 1});
            const auto mapped = voxels(GiView3D::Emission, true, false);
            auto expected = tinted.emission;
            for (std::size_t i = 1; i < expected.size(); i += 3)
                expected[i] = 0;
            need(mapped.emission == expected, "animated gain multiplies the stored map sample");
        }
        glow = {};
        glow.color = colors::black;
        submit();
        scene.lights.sun.color = {0, 0, 0};
        scene.lights.sun.direction = initial_direction;
        gi.probes.native_adaptive_history = false;
        scene.debug.gi_view = GiView3D::Off;
    }
    auto view = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
    auto continuous = r3d.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
    std::map<u64, NativeGiQueries3D> samples;
    u64 render = 0, skipped = 0, forced_skips = 0;
    RenderDebugStats3D last;
    auto draw = [&](View3D& v, bool force) {
        scene.debug.native_gi_force_updates = force;
        need(bool(r3d.render(v, scene)), "adaptive stock render");
        auto s = r3d.debug_stats();
        need(s.ray_gi_active && s.ray_gi_adaptive_active == gi.probes.native_adaptive_updates &&
                 s.ray_gi_fallback.empty() && !s.device_waits && !s.ray_gi_query_dropped,
             "adaptive stock selection/no waits: " + s.ray_gi_fallback);
        for (u32 i = 0; i < s.ray_gi_query_count; ++i) {
            if (force)
                forced_skips += s.ray_gi_queries[i].queries.settled_probes;
            else {
                samples[s.ray_gi_queries[i].source_render] = s.ray_gi_queries[i].queries;
                skipped += s.ray_gi_queries[i].queries.settled_probes;
            }
        }
        if (!force) {
            ++render;
            last = s;
        }
        return s;
    };
    auto both = [&](int n) {
        for (int i = 0; i < n; ++i) {
            draw(view, false);
            draw(continuous, true);
            renderer.present();
        }
    };
    both(128);
    need(skipped > 0 && forced_skips == 0, "static probes converge; continuous reference does not skip");
    need(capture(renderer, view) == capture(renderer, continuous),
         "converged dark lighting matches continuous updates");
    auto wake = [&](const std::string& name, const std::function<void()>& edit) {
        const auto epoch = last.ray_gi_wake_epoch;
        edit();
        submit();
        draw(view, false);
        const auto source = render;
        draw(continuous, true);
        need(last.ray_gi_wake_epoch != epoch, "wake epoch changes for " + name);
        renderer.present();
        device.wait_idle();
        draw(view, false);
        draw(continuous, true);
        renderer.present();
        need(samples.contains(source) && samples[source].settled_probes == 0 &&
                 samples[source].classification_queries > 0,
             "all candidates wake for " + name);
        return samples[source];
    };
    wake("emission", [&] { glow.set_emission({.5f, .2f, .1f}); });
    both(64);
    {
        const auto a = capture(renderer, view), b = capture(renderer, continuous);
        std::vector<int> delta;
        double sum = 0;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (i % 4 != 3) {
                const int d = std::abs(int(a[i]) - int(b[i]));
                delta.push_back(d);
                sum += d;
            }
        std::sort(delta.begin(), delta.end());
        const double mae = sum / delta.size();
        const int p99 = delta[delta.size() * 99 / 100];
        std::cout << "adaptive emission/control MAE=" << mae << " p99=" << p99 << " encoded levels\n";
        need(mae <= 1 && p99 <= 8,
             "new emission propagates through the whole volume within the continuous-update image tolerance");
    }
    wake("sun colour", [&] { scene.lights.sun.color = {1, .5f, .2f}; });
    wake("sun direction", [&] { scene.lights.sun.direction = {1, 2, 1}; });
    wake("sun strength", [&] { scene.lights.sun_shadow_strength = 0; });
    wake("ambient", [&] { scene.lights.ambient = {.1f, .2f, .3f}; });
    wake("ground ambient", [&] { scene.lights.ground_ambient = {.enabled = true, .color = {.3f, .1f, .2f}}; });
    wake("albedo/tint", [&] { glow.color = Color::rgb(50, 120, 200); });
    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(device.handle()), "kin.vulkan.rt.maps", false)) {
        const u8 white[] = {255, 255, 255, 255}, blue[] = {0, 0, 255, 255};
        wake("emission map", [&] { glow.emissive_texture = renderer.create_texture_from_rgba(white, {1, 1}); });
        wake("texel edit", [&] {
            need(renderer.update_texture(glow.emissive_texture, {0, 0}, {1, 1}, blue), "edit adaptive map");
        });
        wake("sampler", [&] { glow.texture_samplers[4] = TextureSampler3D{}; });
        wake("map removal", [&] { glow.emissive_texture = {}; });
    }
    wake("camera", [&] { scene.camera = Camera3D::look_at({.2f, 2, 6}, {0, 0, 0}, 50); });
    const auto sleeping = samples.rbegin()->second.sleeping_probes;
    wake("new geometry in previously sleeping region", [&] { extra = true; });
    both(8);
    need(samples.rbegin()->second.sleeping_probes < sleeping, "new geometry wakes formerly sleeping probes");
    auto recovered = wake("inside geometry removal", [&] { box = false; });
    need(recovered.inside_probes > 0 && recovered.lighting_probes > recovered.active_probes,
         "inside probes recover lighting in the removal visit");
    wake("ray-budget change", [&] { gi.probes.rays = 256; });
    auto epoch = last.ray_gi_wake_epoch;
    gi.probes.native_adaptive_updates = false;
    draw(view, false);
    renderer.present();
    need(!r3d.debug_stats().ray_gi_adaptive_active, "adaptive mode can be disabled");
    gi.probes.native_adaptive_updates = true;
    draw(view, false);
    renderer.present();
    need(last.ray_gi_wake_epoch != epoch, "reenabling adaptive state wakes the volume");
    gi.probes.rays = 16;
    // A window smaller than the area really scrolls: retain world-space data in wrapped storage.
    gi.area = {{-16, -16, -16}, {16, 16, 16}};
    gi.levels = 2;
    scene.camera = Camera3D::look_at({0, 2, 3}, {0, 0, 0}, 50);
    submit();
    both(80);
    GiScene3D before, after;
    need(r3d.read_gi_scene(view, before).value_or(false), "adaptive initial scrolling volume");
    wake("scrolling probe windows", [&] { scene.camera.position.x += 2; });
    need(r3d.read_gi_scene(view, after).value_or(false), "adaptive scrolled volume");
    need(before.origin != after.origin && last.gi_levels == 2, "camera movement scrolls a multi-level probe window");
    // Unsupported native content executes the existing voxel fallback, then reinitializes adaptive state.
    scene.lights.fill.color = {.1f, .1f, .1f};
    scene.debug.native_gi_force_updates = false;
    need(bool(r3d.render(view, scene)), "adaptive unsupported-scene fallback");
    renderer.present();
    need(!r3d.debug_stats().ray_gi_active && !r3d.debug_stats().ray_gi_adaptive_active &&
             !r3d.debug_stats().ray_gi_fallback.empty(),
         "adaptive request retains voxel fallback");
    scene.lights.fill.color = {0, 0, 0};
    draw(view, false);
    renderer.present();
    need(last.ray_gi_adaptive_active, "adaptive mode resumes after fallback");
    gi.probes.spacing = 2;
    gi.probes.rays = 256;
    gi.probes.per_render = 0;
    draw(view, false);
    renderer.present();
    const u32 slots = last.gi_rays + last.ray_gi_classification_slots;
    need(last.gi_probes_updated == (1u << 20) / 272 && slots <= (1u << 20) && slots + 272 > (1u << 20),
         "additional diagnostic rays share the million-slot candidate cap");
    std::cout
        << "PASS native adaptive GI fixed diagnostics, convergence, ordered state, cancellation and wake-up controls\n";
}
