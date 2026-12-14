// Optional external workload. Like scene_bench, uses the stock renderer's source-frame GPU times.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <kin/assets/content.hpp>
#include <kin/assets/image.hpp>
#include <kin/core/json_value.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/assets3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_set>

using namespace kin;
namespace {
void require(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why);
}
const JsonValue::Array& elements(const JsonValue& row, std::string_view key) {
    const auto* v = row.find(key);
    require(v && v->is_array(), "invalid Bistro array " + std::string(key));
    return v->items();
}

void submit(Scene3D& scene, Assets3D& assets, const std::filesystem::path& root, bool baked_emission) {
    auto bytes = read_content_file(root / "level/level.json");
    require(bool(bytes), "missing baked level");
    auto parsed = parse_json(*bytes);
    require(parsed.value && parsed.value->is_object(), "invalid level JSON");
    const auto& level = *parsed.value;
    const auto& models = elements(level, "models");
    const auto* overrides = level.find("materials");
    require(overrides && overrides->is_object(), "missing material overrides");
    std::vector<AssetHandle<Model3D>> loaded(models.size());
    std::vector<Texture> maps;
    u64 triangles = 0;
    u32 parts = 0, masked = 0, emissive = 0, excluded = 0;
    for (auto group : {"statics", "bodies"}) {
        for (const auto& placement : elements(level, group)) {
            const auto idx = placement.int_at("model", -1);
            if (idx < 0 || placement.bool_at("night"))
                continue;
            const auto& row = models.at(idx);
            const auto& m = elements(placement, "matrix");
            require(m.size() == 12, "invalid placement matrix");
            Mat4f world = Mat4f::identity();
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c)
                    world.at(r, c) = float(m[c < 3 ? r * 3 + c : 9 + r].as_number());
            auto& handle = loaded.at(idx);
            if (!handle) {
                auto model = assets.load_model("models/" + row.string_at("name") + ".glb");
                require(bool(model), diagnostics3d_text(model.diagnostics));
                handle = std::move(*model);
            }
            // The port encodes additive glass outside glTF. Its node names use #n for extra surfaces.
            std::unordered_set<std::string> additive;
            for (const auto& part : elements(row, "parts")) {
                unsigned i = 0;
                for (const auto& name : elements(part, "materials")) {
                    const auto* info = overrides->find(name.as_string());
                    if (info && info->int_at("blend_mode") != 0)
                        additive.insert(part.string_at("name") + (i ? "#" + std::to_string(i) : ""));
                    ++i;
                }
            }
            for (const auto& part : handle->parts) {
                auto material = part.material;
                if (additive.contains(part.name) || material.blend == Blend3D::Alpha) {
                    ++excluded;
                    continue;
                }
                if (!baked_emission)
                    material.emissive *= .02f; // daytime conversion of the baked emission strengths
                require(bool(scene.draw(part.mesh, world * part.transform, material)), "Bistro submission");
                triangles += part.mesh.triangle_count();
                ++parts;
                masked += material.blend == Blend3D::Mask;
                emissive += bool(material.emissive_texture);
                for (auto* tex : {&material.texture, &material.emissive_texture})
                    if (*tex && std::find(maps.begin(), maps.end(), *tex) == maps.end())
                        maps.push_back(*tex);
            }
        }
    }
    require(masked && emissive && maps.size() > 1, "expected textured, masked and emissive surfaces");
    std::cout << "parts " << parts << " triangles " << triangles << " masked " << masked << " emission maps "
              << emissive << " unique maps " << maps.size() << " excluded " << excluded << std::endl;
}

// Travel 12 m along X and back in 5 cm steps. The 48 m and 96 m grids
// scroll at multiples of 40 steps. Keep frames around those positions to
// compare each crossing with ordinary camera motion on either side.
constexpr int street_start = 383;
constexpr int street_return = street_start + 2 * 240;
constexpr int light_hold = 1280;
constexpr int transition = 128;
// Two fades start with the camera move and finish just after it returns. Keep a final steady hold.
constexpr int walk_end = street_start + 4 * transition;
constexpr int walk_frames = walk_end + 1 + transition;

DirectionalLight3D street_sun(DirectionalLight3D sun, std::string_view response, int frame) {
    // Five dim/restore cycles in the middle hold, then a long bright recovery.
    const bool pulse = response == "pulse" && frame >= light_hold && frame < 2 * light_hold &&
                       ((frame - light_hold) / transition) % 2 == 0;
    if (pulse || response == "dim" || (response == "step" && frame >= light_hold && frame < 2 * light_hold))
        sun.color = sun.color * .1f;
    if (response == "west") {
        sun.direction.x = -sun.direction.x;
    } else if (response == "sweep") {
        // Reach exactly the same endpoint as the held control, then retrace the path.
        const int steps = std::clamp(frame - light_hold + 1, 0, transition) -
                          std::clamp(frame - 2 * light_hold + 1, 0, transition);
        sun.direction.x *= 1.f - 2.f * float(steps) / transition;
    }
    return sun;
}

// Held controls use the exact quarter points of both ramps.
float lamp_fade(std::string_view response, int frame, bool walk) {
    if (response == "groups-fade25") return .25f;
    if (response == "groups-fade50") return .5f;
    if (response == "groups-fade75") return .75f;
    if (response == "groups-fade100") return 1.f;
    const int start = walk ? street_start : light_hold;
    if (response != "groups-fade" || frame < start || frame >= (walk ? walk_end : 2 * light_hold))
        return 0.f;
    const int phase = (frame - start) % (2 * transition);
    return float(std::min(phase, 2 * transition - phase)) / transition;
}

bool response_sample(int frame, bool walk) {
    // Include each ramp extreme and both sides of the transition into the final hold.
    if (walk && ((frame >= street_start && frame <= walk_end && (frame - street_start) % transition == 0) ||
                 (frame >= walk_end - 1 && frame <= walk_end + 1)))
        return true;
    if (frame >= street_start - 3 && frame <= street_return + 3) {
        const int phase = (frame - street_start + 40) % 40;
        return phase % 10 == 0 || phase <= 3 || phase >= 37;
    }
    // Sample both light transitions densely at first, then every 16 frames.
    // The final capture below the loop already records the last bright frame.
    if (frame < light_hold)
        return false;
    const int phase = frame % light_hold;
    return phase < 16 || phase % 16 == 0 || frame == 2 * light_hold - 1;
}
} // namespace

int run_material_bench(int argc, char** argv) {
    constexpr auto usage = "--gi-bistro CONTENT rt|voxel|off OUTPUT_PREFIX [--grid base|coarse|wide|two-level] "
                           "[--response step|bright|dim|pulse|sweep|west|lamps|lamps-pulse|lamps-off|"
                           "groups|groups-on|groups-a|groups-b|groups-off|groups-fade[25|50|75|100]] "
                           "[--baked-emission] [--walk-1080p] "
                           "[--adaptive-history] [--reflections ssr|rt|glossy] [--track | --fps N]";
    require(argc >= 5, usage);
    std::string_view grid, response, reflections;
    bool track = false, adaptive_history = false, baked_emission = false, walk = false;
    unsigned fps = 0;
    for (int i = 5; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--grid" && grid.empty() && i + 1 < argc) {
            grid = argv[++i];
            require(grid == "base" || grid == "coarse" || grid == "wide" || grid == "two-level", usage);
        } else if (arg == "--response" && response.empty() && i + 1 < argc) {
            response = argv[++i];
            require(response == "step" || response == "bright" || response == "dim" || response == "pulse" ||
                        response == "sweep" || response == "west" || response == "lamps" ||
                        response == "lamps-pulse" || response == "lamps-off" || response == "groups" ||
                        response == "groups-on" || response == "groups-a" || response == "groups-b" ||
                        response == "groups-off" || response == "groups-fade" || response == "groups-fade25" ||
                        response == "groups-fade50" || response == "groups-fade75" || response == "groups-fade100",
                    usage);
        } else if (arg == "--reflections" && reflections.empty() && i + 1 < argc) {
            reflections = argv[++i];
            require(reflections == "ssr" || reflections == "rt" || reflections == "glossy", usage);
        } else if (arg == "--walk-1080p" && !walk) {
            walk = true;
        } else if (arg == "--baked-emission" && !baked_emission) {
            baked_emission = true;
        } else if (arg == "--adaptive-history" && !adaptive_history) {
            adaptive_history = true;
        } else if (arg == "--track" && !track && !fps) {
            track = true;
        } else if (arg == "--fps" && !track && !fps && i + 1 < argc) {
            const std::string_view text = argv[++i];
            const auto end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, fps);
            require(result.ec == std::errc{} && result.ptr == end && fps > 0, "--fps requires a positive integer");
        } else {
            throw std::runtime_error(usage);
        }
    }
    std::chrono::nanoseconds interval{};
    if (fps) {
        interval = std::chrono::ceil<std::chrono::nanoseconds>(std::chrono::duration<double>(1.0 / fps));
        std::cout << "Bistro frame rate limit " << fps << " fps\n";
    }
    const std::filesystem::path root = argv[2];
    const std::string mode = argv[3], prefix = argv[4];
    require(mode == "rt" || mode == "voxel" || mode == "off", "invalid GI mode");
    require(!adaptive_history || mode == "rt", "--adaptive-history requires rt");
    require(!walk || response == "groups-fade" || response == "groups-on",
            "--walk-1080p requires --response groups-fade or groups-on");
    const int width = walk ? 1920 : 512, height = walk ? 1080 : 320;
    App app;
    auto& window = app.create_window({.title = "Kin material benchmark", .width = width, .height = height, .hidden = true});
    Renderer2D renderer(make_render_backend(window, false, true, true));
    Renderer3D r3d(renderer);
    Assets3D assets(r3d, root);
    Scene3D scene;
    if (walk) {
        scene.taa.enabled = true;
        std::cout << "Bistro street walk 1920x1080 TAA, movement " << street_start + 1 << "-" << street_return
                  << ", lamp interval " << street_start + 1 << "-" << walk_end << '\n';
    }
    scene.lights.sun = {.direction = {.6f, .8f, .15f}, .color = {2.5f, 2.3f, 2.f}};
    scene.lights.fill.color = scene.lights.ambient = {0, 0, 0};
    scene.lights.shadow_area = {{-150, -30, -150}, {150, 100, 150}};
    scene.lights.shadow_cascades = 4;
    scene.lights.shadow_resolution = 2048;
    scene.lights.shadow_distance = 100;
    scene.lights.cache_shadows = true;
    auto& gi = scene.global_illumination;
    gi.enabled = mode != "off";
    gi.area = scene.lights.shadow_area;
    gi.cell = grid == "coarse" ? .75f : .5f;
    gi.side = grid == "wide" ? 128 : 96;
    gi.height = 64;
    gi.levels = grid == "two-level" ? 2 : 1;
    gi.emitters = GiEmitters3D::Probes;
    gi.probes.spacing = 4;
    gi.probes.per_render = 1024;
    gi.probes.rays = 32;
    gi.probes.hysteresis = .9f;
    gi.probes.native_ray_query = mode == "rt";
    gi.probes.native_adaptive_history = adaptive_history;
    if (adaptive_history)
        std::cout << "Bistro adaptive sun history enabled\n";
    gi.probes.max_native_bytes = 1536ull << 20;
    scene.ssr.enabled = !reflections.empty();
    scene.ssr.native_ray_query = reflections == "rt" || reflections == "glossy";
    scene.ssr.native_glossy = reflections == "glossy";
    require(!scene.ssr.native_glossy || walk, "glossy reflections require --walk-1080p for TAA");
    scene.ssr.max_native_bytes = gi.probes.max_native_bytes;
    if (scene.ssr.enabled)
        std::cout << "Bistro reflections " << reflections << '\n';
    if (gi.enabled)
        std::cout << "Bistro GI grid " << gi.side << " x " << gi.height << " x " << gi.side << " cells of "
                  << gi.cell << " m, levels " << gi.levels << '\n';
    scene.debug.gi_sun_map = true;
    scene.debug.native_gpu_timestamps = true;
    if (baked_emission)
        std::cout << "Bistro full baked emission\n";
    submit(scene, assets, root, baked_emission);
    // Keep geometry and textures fixed, including during a true zero-strength switch.
    struct Lamp {
        std::size_t index;
        float strength;
        LinearRgb colour;
    };
    std::vector<Lamp> lamps;
    const bool groups = response.starts_with("groups");
    if (groups)
        scene.lights.ambient = {.04f, .05f, .06f};
    if (groups || response.starts_with("lamps")) {
        for (std::size_t i = 0; i < scene.draws().size(); ++i) {
            const auto& m = scene.draws()[i].material;
            if (!m.emits_light())
                continue;
            if (groups) {
                auto tagged = m;
                using Group = Material3D::EmissionGroup;
                tagged.native_emission_group = lamps.size() % 2 ? Group::B : Group::A;
                require(bool(scene.set_draw_material(i, tagged)), "assign lamp group");
            }
            lamps.push_back({i, m.emissive, m.emission_color});
        }
        require(!lamps.empty(), "no emitting draws to switch");
        std::cout << "Bistro switching " << lamps.size() << " emitting draws" << std::endl;
    }
    unsigned muted = 0;
    float fade = 0;
    auto view = r3d.create_view({width, height}, {.samples = 1, .background = colors::black, .hdr = true}).value_or({});
    require(bool(view), "create material benchmark view");
    struct Shot {
        std::string name;
        Vec3f eye, direction;
    };
    const Shot shots[] = {{"cafe", {-3.035f, 1.655f, 5.09f}, {.3371f, 0, -.9415f}},
                          {"street", {-14, 1.655f, 6}, {.877f, 0, -.4805f}},
                          {"terrace", {-1.9f, 1.655f, -5.9f}, {0, .08716f, -.99619f}}};
    std::ofstream cpu(prefix + ".csv"), gpu(prefix + ".gpu.csv");
    cpu << "frame,cpu_ms,payload,native_bytes,probes,rays,active,blas,tlas,blocks,shadow_cached,start_unix_us,prepared,reused\n";
    gpu << "frame,blas,tlas,sun,geometry,blas_ms,tlas_ms,gather,main,output,view,reported_frame\n";
    auto target = renderer.create_render_target({width, height});
    const auto capture = [&](const std::string& name) {
        Image image;
        {
            auto scope = renderer.scoped_render_target(target);
            renderer.clear(colors::black);
            renderer.draw_texture(view.texture(), {0, 0, float(width), float(height)});
            require(renderer.read_rgba({0, 0, float(width), float(height)}, image.rgba, image.size), "capture");
        }
        renderer.present();
        require(save_image(image, prefix + "-" + name + ".png"), "write capture");
    };
    const auto daylight = scene.lights.sun;
    const bool long_run = !response.empty();
    if (long_run)
        std::cout << "Bistro street response " << response << '\n';
    int frame = 0;
    for (const auto& shot : shots) {
        if (long_run && shot.name != "street")
            continue;
        const int frames = walk ? walk_frames : long_run ? 3 * light_hold : (gi.enabled || track) ? 384 : 16;
        for (int i = 0; i < frames; ++i, ++frame) {
            Vec3f eye = shot.eye;
            if (long_run) {
                eye.x += float(std::max(0, std::min(i - street_start, street_return - i))) / 20.f;
                scene.lights.sun = street_sun(daylight, response, i);
                const bool middle = i >= light_hold && i < 2 * light_hold;
                const bool off = response == "lamps-off" || (middle && (response == "lamps" ||
                    (response == "lamps-pulse" && ((i - light_hold) / transition) % 2 == 0)));
                // Alternate emitting draws between two banks. The held controls name the bank left on.
                unsigned next = off || response == "groups-off" ? 3 : response == "groups-a" ? 2 :
                                response == "groups-b" ? 1 : 0;
                if (middle && response == "groups") {
                    constexpr unsigned sequence[] = {1, 0, 2, 0, 1, 3, 2, 1, 2, 0};
                    next = sequence[(i - light_hold) / transition];
                }
                const float t = lamp_fade(response, i, walk);
                if (next != muted || t != fade) {
                    for (std::size_t j = 0; j < lamps.size(); ++j) {
                        const unsigned bank = 1u << (j % 2);
                        if (t == fade && !((next ^ muted) & bank))
                            continue;
                        const auto [index, strength, colour] = lamps[j];
                        auto m = scene.draws()[index].material;
                        m.emissive = (next & bank) ? 0.f : strength;
                        if (t != fade) {
                            if (bank == 1)
                                m.emissive *= 1.f - .875f * t;
                            else {
                                require(m.emission_mode == EmissionMode3D::Independent, "expected independent colour");
                                m.emission_color = colour * LinearRgb{1.f - .75f * t, 1.f - .5f * t, 1.f + .5f * t};
                            }
                        }
                        require(bool(scene.set_draw_material(index, m)), "change lamp strength");
                    }
                    muted = next;
                    fade = t;
                }
            } else if (i >= 256 && i < 352) {
                eye.x += 1.6f * float(std::min(i - 255, 351 - i)) / 48.f;
            }
            scene.camera = Camera3D::look_at(eye, eye + shot.direction, 75);
            scene.camera.z_far = 250;
            // Bound asynchronous GPU execution between submitting this frame
            // and seeing its timestamps. Keep wall-clock reads outside cpu_ms.
            const auto wall = std::chrono::system_clock::now().time_since_epoch();
            const auto start = std::chrono::steady_clock::now();
            require(bool(r3d.render(view, scene)), "render failed");
            const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            const auto& s = r3d.debug_stats();
            require(s.ray_gi_active == gi.probes.native_ray_query && s.ray_gi_fallback.empty(),
                    "unexpected GI selection " + s.ray_gi_fallback);
            require(s.ray_reflections_active == scene.ssr.native_ray_query && s.ray_reflections_fallback.empty() &&
                        s.ray_reflections_shared == (scene.ssr.native_ray_query && s.ray_gi_active) &&
                        s.ray_glossy_active == scene.ssr.native_glossy &&
                        (!scene.ssr.native_glossy || response != "groups-fade" || s.ray_glossy_history == (i > 0)) &&
                        (reflections != "ssr" || !i || s.ssr_traces),
                    "unexpected reflection selection " + s.ray_reflections_fallback);
            require(!gi.enabled || (s.gi_lit && s.gi_resolved && s.gi_levels == gi.levels && s.gi_rays == 32768),
                    "GI grid or probe budget changed");
            require(s.native_gpu_timing_supported && s.native_gpu_timing_error.empty() &&
                        !s.native_gpu_timing_skipped && !s.device_waits, "timing or device wait");
            if (walk)
                require(s.taa_dispatches > 0 && s.taa_reset == (i == 0), "TAA inactive or history reset during walk");
            cpu << frame << ',' << ms << ',' << renderer.backend_stats().gpu_memory.payload_bytes() << ','
                << s.ray_gi_native_bytes << ',' << s.gi_probes << ',' << s.gi_rays << ',' << s.ray_gi_active << ',' << s.ray_gi_blas_builds << ','
                << s.ray_gi_tlas_builds << ',' << s.gi_blocks << ',' << s.shadow_cached
                << ',' << std::chrono::duration_cast<std::chrono::microseconds>(wall).count()
                << ',' << s.gi_prepared_blocks << ',' << s.gi_reused_blocks << '\n';
            for (u32 j = 0; j < s.native_gpu_timing_count; ++j) {
                const auto& t = s.native_gpu_timings[j];
                gpu << t.source_render - 1 << ',' << t.blas_builds << ',' << t.tlas_builds;
                for (auto v : t.ms)
                    gpu << ',' << v;
                gpu << ',' << frame << '\n';
            }
            renderer.present();
            // Pace submissions outside cpu_ms. A slow frame never starts a catch-up burst.
            if (interval.count())
                std::this_thread::sleep_until(start + interval);
            // The short sweep repeats positions at i and 606-i. Keep readbacks out of timing runs.
            const bool short_sample = (i >= 255 && i <= 351 && i != 303 && (i - 255) % 4 == 0) || i == 375 || i == 379;
            if (track && (long_run ? response_sample(i, walk) : short_sample))
                capture(shot.name + "-" + std::to_string(i));
        }
        capture(shot.name);
    }
    require(bool(cpu) && bool(gpu), "write timings");
    return 0;
}
