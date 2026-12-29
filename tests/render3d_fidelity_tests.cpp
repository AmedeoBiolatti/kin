#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <kin/core/json.hpp>
#include <kin/core/json_value.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/frame_graph3d.hpp>
#include <kin/render3d/material_asset3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/renderer/resource_graph.hpp>
#include <stdexcept>
#include <string_view>

namespace {
using namespace kin;
void tangent_frames() {
    // The two faces share a diagonal, but UV orientation reverses across it. Splitting the
    // diagonal must preserve skin weights and morph data in the new indices.
    MeshData3D mesh;
    mesh.vertices = {{{0, 0, 0}, {0, 0, 1}, {0, 0}},
                     {{1, 0, 0}, {0, 0, 1}, {1, 0}},
                     {{1, 1, 0}, {0, 0, 1}, {1, 1}},
                     {{0, 1, 0}, {0, 0, 1}, {1, 0}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    mesh.skin.resize(4);
    mesh.morph_targets.push_back({"shift", {}, {}});
    for (u8 i = 0; i < 4; ++i) {
        mesh.skin[i].joints[0] = i;
        mesh.morph_targets[0].positions.push_back({float(i), 0, 0});
    }
    const auto original = mesh.indices;
    assert(generate_tangents(mesh) && mesh.validate());
    assert(mesh.vertices.size() == 6);
    for (std::size_t k = 0; k < mesh.indices.size(); ++k) {
        const auto i = mesh.indices[k];
        const auto t = mesh.vertices[i].tangent;
        assert(t.w == (k < 3 ? -1 : 1));
        assert(k < 3 ? t.x > .99f : t.y > .99f);
        assert(mesh.skin[i].joints[0] == original[k]);
        assert(mesh.morph_targets[0].positions[i].x == original[k]);
    }
    MeshData3D mirror;
    mirror.append(mesh, Mat4f::scaling({-2, 1, 3}));
    assert(mirror.validate() && mirror.vertices[0].tangent.x < -.99f && mirror.vertices[0].tangent.w == 1);
    mesh.indices[0] = 100;
    assert(!generate_tangents(mesh));
}

void cpu() {
    tangent_frames();
    const auto parsed = parse_materials3d_asset(R"({"schema":"kin.materials3d/1","material":{
        "emissive":3,"emission_color":[0.6,0.2,0.05],"texture":{"asset":"a.png","sampler":{
        "wrap_u":"mirror","wrap_v":"clamp","min":"linear","mag":"nearest","mip":"nearest"}},
        "normal":{"asset":"n.png","sampler":"inherit"},"occlusion":{"asset":"ao.png","sampler":null}}})");
    assert(parsed);
    const auto& m = parsed->base.material;
    assert(m.emission_mode == EmissionMode3D::Independent && m.emission_color == (LinearRgb{.6f, .2f, .05f}));
    assert(m.texture->sampler == (TextureSampler3D{Wrap3D::Mirror, Wrap3D::Clamp, TextureFilter3D::Linear,
                                                   TextureFilter3D::Nearest, MipFilter3D::Nearest}));
    assert(!m.normal->reset_sampler && m.occlusion->reset_sampler && !m.occlusion->sampler);
    const auto restored = parse_materials3d_asset(write_materials3d_asset(*parsed));
    assert(restored);
    const auto& roundtrip = restored->base.material;
    assert(roundtrip.emission_mode == m.emission_mode && roundtrip.emission_color == m.emission_color &&
           roundtrip.emissive == m.emissive && roundtrip.texture->sampler == m.texture->sampler &&
           !roundtrip.normal->reset_sampler && roundtrip.occlusion->reset_sampler && !roundtrip.occlusion->sampler);
    // Subsurface scattering in a material file: a preset's radius or three numbers, round trip, bad values refused.
    const auto skin = parse_materials3d_asset(R"({"schema":"kin.materials3d/1","material":{"subsurface":0.8,
        "subsurface_radius":"skin","subsurface_transmission":true,"subsurface_thickness":0.01}})");
    assert(skin && skin->base.material.subsurface == 0.8f &&
           skin->base.material.subsurface_radius == subsurface_radius3d(SubsurfacePreset3D::Skin) &&
           skin->base.material.subsurface_transmission == true && skin->base.material.subsurface_thickness == 0.01f);
    const auto skin_again = parse_materials3d_asset(write_materials3d_asset(*skin));
    assert(skin_again && skin_again->base.material.subsurface == skin->base.material.subsurface &&
           skin_again->base.material.subsurface_radius == skin->base.material.subsurface_radius &&
           skin_again->base.material.subsurface_transmission == true);
    const auto wax = parse_materials3d_asset(
        R"({"schema":"kin.materials3d/1","material":{"subsurface":1,"subsurface_radius":[0.01,0.006,0.003]}})");
    assert(wax && wax->base.material.subsurface_radius == (LinearRgb{0.01f, 0.006f, 0.003f}));
    for (const auto* bad :
         {R"({"subsurface":2})", R"({"subsurface_radius":"chalk"})", R"({"subsurface_radius":[1,2]})"})
        assert(!parse_materials3d_asset(std::string("{\"schema\":\"kin.materials3d/1\",\"material\":") + bad + "}"));
    const auto legacy = parse_materials3d_asset(R"({"schema":"kin.materials3d/1","material":{"emissive":2}})");
    assert(legacy && legacy->base.material.emission_mode == EmissionMode3D::BaseRelative);
    for (const auto* bad : {R"({"emission_color":[1,0]})", R"({"emission_color":[-1,0,0]})",
                            R"({"emission_color":[1,0,0],"emission_mode":"base_relative"})",
                            R"({"texture":{"asset":"a.png","filter":"nearest","sampler":null}})",
                            R"({"texture":{"asset":"a.png","sampler":{"min":"cubic"}}})"}) {
        assert(!parse_materials3d_asset(std::string("{\"schema\":\"kin.materials3d/1\",\"material\":") + bad + "}"));
    }
    Material3D material;
    material.set_emission({0, 0, 0}, 10);
    assert(!material.emits_light());
    material.set_emission({1, 0, 0}, 0);
    assert(!material.emits_light());
    material.emissive = 2;
    assert(material.emits_light());
}
struct Scratch {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("kin-fidelity-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Scratch() { std::filesystem::create_directories(path); }
    ~Scratch() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
std::vector<u8> shoot(Renderer2D& renderer, Renderer3D& r3d, View3D& view, const Scene3D& scene) {
    renderer.clear(colors::black);
    assert(r3d.render(view, scene));
    renderer.draw_texture(view.texture(), {0, 0, 160, 120});
    std::vector<u8> pixels;
    Vec2i size;
    assert(renderer.read_rgba({0, 0, 160, 120}, pixels, size) && size == (Vec2i{160, 120}));
    renderer.present();
    return pixels;
}
// Admission can truncate a source before composition. A sort=false source's approximate depth must describe only
// its surviving sprites: an invisible dropped sprite must not pull its foreground survivor behind the glass.
void particle_capacity_composition(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    assert(r3d.capabilities().particles);
    auto view = r3d.create_view({160, 120}, {.samples = 1, .background = colors::black}).value_or({});
    const auto glass = r3d.create_mesh(meshes::box({4, 4, .01f})).value_or({});
    assert(view && glass);
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 0, 5}, {});
    scene.cull = false;
    assert(scene.draw(glass, {}, {.color = Color::rgba(0, 255, 0, 128), .unlit = true, .blend = Blend3D::Alpha}));
    // The renderer admits at most 2^20 sprites. Degenerate, transparent fillers occupy all but one slot without
    // contributing pixels or per-sprite composition commands; the second source has one survivor and one drop.
    constexpr u32 capacity = 1u << 20;
    const std::vector<ParticleSprite3D> filler(capacity - 1, ParticleSprite3D{{}, 0, 0, {}, 0});
    assert(scene.draw_particles({.sort = false}, filler));
    const std::array<ParticleSprite3D, 2> source{{{{0, 0, 1}, 2, 0, {1, 0, 0}, 1}, {{0, 0, -20}, 2, 0, {0, 0, 1}, 1}}};
    assert(scene.draw_particles({.softness = 0, .sort = false}, {source.data(), 1}));
    const auto expected = shoot(renderer, r3d, view, scene);
    assert(r3d.debug_stats().particles_drawn == capacity && r3d.debug_stats().particles_dropped == 0);
    scene.clear();
    assert(scene.draw(glass, {}, {.color = Color::rgba(0, 255, 0, 128), .unlit = true, .blend = Blend3D::Alpha}));
    assert(scene.draw_particles({.sort = false}, filler));
    assert(scene.draw_particles({.softness = 0, .sort = false}, source));
    const auto actual = shoot(renderer, r3d, view, scene);
    const auto& stats = r3d.debug_stats();
    assert(stats.particles_drawn == capacity && stats.particles_dropped == 1 && stats.device_waits == 0);
    const u32 centre = (60 * 160 + 80) * 4;
    assert(expected[centre] > 250 && expected[centre + 1] < 3);
    if (actual != expected)
        throw std::runtime_error("dropped particle changed its source's composition depth");
    std::cout << "composition: particle-cap survivor stays in front of glass with sort=false\n";
}

// Active sun maps do not consume gathered-index capacity for a noncaster. A camera-only cut must fit alongside a
// caster at the exact shared boundary, for both CPU and GPU selection, with no synchronous diagnostic readback.
void cluster_shadow_reservations(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    const auto mesh = r3d.create_mesh(meshes::sphere(1, 32, 16), {.clusters = true}).value_or({});
    auto view = r3d.create_view({160, 120}, {.samples = 1, .background = colors::black}).value_or({});
    assert(mesh && mesh.cluster_count() > 1 && view);
    for (const bool gpu : {false, true})
        for (const u32 cascades : {1u, 4u})
            for (const bool caster_first : {false, true}) {
                Scene3D scene;
                scene.camera = Camera3D::look_at({0, 0, 7}, {});
                scene.lights.shadow_area = {{-4, -4, -4}, {4, 4, 4}};
                scene.lights.shadow_resolution = 64;
                scene.lights.shadow_cascades = cascades;
                scene.debug.gpu_culling = gpu;
                for (const bool casts : {caster_first, !caster_first})
                    assert(scene.draw(mesh, Mat4f::translation({casts ? -1.2f : 1.2f, 0, 0}),
                                      {.unlit = true, .casts_shadow = casts}));
                const auto expected = shoot(renderer, r3d, view, scene);
                scene.lod.enabled = true;
                scene.debug.force_level = 0;
                const u32 room = mesh.leaf_triangles() * (2 + cascades);
                for (const u32 budget : {0u, room - 1, room}) {
                    scene.lod.max_cluster_triangles = budget;
                    const auto actual = shoot(renderer, r3d, view, scene);
                    assert(actual == expected);
                    const auto& stats = r3d.debug_stats();
                    assert(stats.device_waits == 0 && stats.cluster_overflow == 0 && stats.shadow_casters > 0);
                    if (budget == room && stats.cluster_budget_fallbacks != 0)
                        throw std::runtime_error("noncaster reserved unused sun views and forced a full-mesh fallback");
                    assert(stats.cluster_budget_fallbacks == (budget == 0 ? 2u : budget == room ? 0u : 1u));
                    if (budget == room) {
                        assert(stats.cluster_budget_reserved_triangles == room && stats.cluster_copies == 2);
                        assert(stats.cluster_gpu == (gpu && r3d.capabilities().gpu_driven_clusters));
                    }
                }
            }
    std::cout << "cluster budget: camera-only noncasters fit exact shared capacity with one/four sun maps\n";
}

// Compare all frames, including a cut and a resize. The two views must adapt independently even
// though they share a renderer, recorder and device. Drive exposure with scene time, not wall time.
void output_sequence(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    const ViewOptions3D options{.samples = 1, .hdr = true, .auto_exposure = {.enabled = true}, .bloom = .45f};
    auto a = r3d.create_view({160, 120}, options).value_or({});
    auto b = r3d.create_view({160, 120}, options).value_or({});
    const auto box = r3d.create_mesh(meshes::box({2, 2, 2})).value_or({});
    assert(a && b && box);
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 0, 4}, {});
    assert(scene.draw(box, {}, {.color = Color::rgb(192, 90, 8), .emissive = 4, .unlit = true}));
    u64 digest = 1469598103934665603ull;
    std::vector<u8> first;
    for (int i = 0; i < 10; ++i) {
        scene.time = .125f * i;
        if (i == 3) {
            scene.camera = Camera3D::look_at({3, 2, 6}, {});
            a.reset_history();
            b.reset_history();
        }
        if (i == 6) {
            assert(r3d.resize(a, {129, 97}));
            assert(r3d.resize(b, {129, 97}));
        }
        scene.debug.graph_reference = false;
        const auto pixels = shoot(renderer, r3d, a, scene);
        const auto& stats = r3d.debug_stats();
        assert(stats.bloom_draws == 5 && stats.output_draws == 1 && stats.device_waits == 0);
        assert(stats.graph_plan && stats.graph_reused == (i != 0 && i != 6));
        const auto& plan = *stats.graph_plan;
        const auto& passes = plan.source.passes;
        const auto bloom = std::ranges::find(passes, "bloom", &GraphPassDesc::name);
        const auto meter = std::ranges::find(passes, "exposure", &GraphPassDesc::name);
        assert(bloom != passes.end() && bloom->writes.size() == 2);
        assert((meter != passes.end()) == r3d.capabilities().auto_exposure);
        if (meter != passes.end())
            assert(bloom->reads.front() == meter->reads.front());
        const auto result = bloom->writes[0], scratch = bloom->writes[1];
        assert(plan.lifetimes[result].slot != plan.lifetimes[scratch].slot);
        assert(plan.source.resources[result].size == (i < 6 ? Vec2i{80, 60} : Vec2i{64, 48}));
        if (r3d.capabilities().auto_exposure)
            assert(stats.exposure_dispatches > 0);
        scene.debug.graph_reference = true;
        assert(pixels == shoot(renderer, r3d, b, scene));
        if (!i)
            first = pixels;
        if (i == 3)
            assert(first != pixels);
        for (u8 value : pixels)
            digest = (digest ^ value) * 1099511628211ull;
    }
    std::cout << "HDR bloom and exposure sequence digest " << digest << '\n';
}
// A slanted silhouette crosses the viewport border. Exercise clamped depth taps, odd shading sizes
// and the sharpen pass's edge history, including a cut back to the first camera.
void temporal_edges(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    const auto slab = r3d.create_mesh(meshes::box({3, 5, .1f})).value_or({});
    assert(slab);
    for (const float scale : {1.f, .67f}) {
        if (scale < 1 && !r3d.capabilities().temporal_upscaling)
            continue;
        auto view = r3d.create_view({159, 119}, {.samples = 1, .hdr = true, .render_scale = scale}).value_or({});
        assert(view);
        const auto sequence = [&] {
            std::vector<u8> frames;
            // A cut discards history but continues the jitter sequence. Replay full periods at both scales.
            for (int i = 0; i < 16; ++i) {
                Scene3D scene;
                scene.camera = Camera3D::look_at({.03f * i, 0, 4}, {});
                scene.taa.enabled = true;
                scene.taa.sharpness = .6f;
                const auto pose = Mat4f::translation({-3.4f + .2f * i, .6f, 0}) * Mat4f::rotation_z(27.f);
                assert(scene.draw(slab, pose, {.color = colors::white, .unlit = true}, colors::white, 1));
                const auto pixels = shoot(renderer, r3d, view, scene);
                assert(r3d.debug_stats().taa_dispatches == 2);
                frames.insert(frames.end(), pixels.begin(), pixels.end());
            }
            return frames;
        };
        const auto frames = sequence();
        view.reset_history();
        assert(sequence() == frames);
        u64 digest = 1469598103934665603ull;
        for (u8 value : frames)
            digest = (digest ^ value) * 1099511628211ull;
        std::cout << "TAA edge sequence scale " << scale << " digest " << digest << '\n';
    }
}
// Each pair uses a fixed recipe, so cache hits cannot mask a dispatch or scratch change.
// Compare full-size pixels outside the measured frames. Software Vulkan supplies counts only.
void frame_cost(Renderer2D& renderer, bool benchmark) {
    Renderer3D r3d{renderer};
    const auto caps = r3d.capabilities();
    const auto mesh = r3d.create_mesh(meshes::box({1, 1, 1})).value_or({});
    const std::array<u8, 4> red{255, 0, 0, 255};
    const auto dirt = renderer.create_texture_from_rgba(red.data(), {1, 1});
    assert(mesh && dirt && caps.glow && caps.ambient_occlusion && caps.contact_shadows);
    const bool timed = benchmark && !caps.software;
    if (timed)
        renderer.set_gpu_timing_enabled(true);
    const auto compare = [&](Vec2i size, bool glow, bool wide) {
        auto view = r3d.create_view(size, {.samples = 1, .hdr = true, .bloom = glow ? .5f : 0.f}).value_or({});
        auto target = renderer.create_render_target(size);
        assert(view && target);
        Scene3D scene;
        scene.camera = Camera3D::look_at({3, 2, 5}, {});
        scene.ambient_occlusion.enabled = !glow;
        scene.ambient_occlusion.half_resolution = false;
        scene.contact_shadows.enabled = !glow;
        if (glow)
            scene.camera_effects.glow = {.wide = wide, .dirt = dirt, .dirt_intensity = 1, .ghosts = .5f, .streaks = 2};
        assert(scene.draw(mesh, Mat4f::translation({0, -1, 0}) * Mat4f::scaling({6, 1, 6})));
        assert(scene.draw(mesh, {}, {.emissive = glow ? 6.f : 0.f}));
        const Rectf rect{0, 0, f32(size.x), f32(size.y)};
        std::vector<u8> expected;
        u64 reference_bytes = 0, reference_uploads = 0;
        u32 reference_dispatches = 0;
        for (const bool reference : {true, false}) {
            scene.debug.graph_reference = reference;
            const auto render = [&] {
                renderer.clear(colors::black);
                assert(r3d.render(view, scene));
                renderer.draw_texture(view.texture(), {0, 0, 160, 120});
                renderer.present();
            };
            for (int i = 0; i < (timed ? 12 : 1); ++i)
                render();
            const auto start = renderer.backend_stats();
            const auto retained = r3d.stats().feature_bytes;
            std::vector<f64> wall, cpu, gpu;
            auto sampled = start.gpu_frames_sampled;
            for (int i = 0; i < (timed ? 120 : 2); ++i) {
                const auto t = std::chrono::steady_clock::now();
                render();
                const auto& stats = r3d.debug_stats();
                assert(stats.graph_reused && !stats.device_waits && stats.feature_bytes == retained);
                if (timed) {
                    wall.push_back(
                        std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - t).count());
                    cpu.push_back(stats.graph_record_ms);
                    const auto now = renderer.backend_stats();
                    if (now.gpu_frames_sampled > sampled && now.last_gpu_frame_span == 1)
                        gpu.push_back(now.last_gpu_frame_ms);
                    sampled = now.gpu_frames_sampled;
                }
            }
            const auto end = renderer.backend_stats();
            const auto& stats = r3d.debug_stats();
            assert(end.texture_copies == start.texture_copies);
            // The device counts scene buffer uploads alongside texture uploads.
            const u64 uploads = end.texture_uploads - start.texture_uploads;
            const auto count =
                stats.glow_dispatches + stats.ao_dispatches + stats.contact_dispatches - stats.blur_merged;
            if (glow)
                assert(stats.glow_dispatches && !stats.ao_dispatches && !stats.contact_dispatches);
            else
                assert(!stats.glow_dispatches && stats.ao_dispatches == 3 && stats.contact_dispatches == 3 &&
                       stats.blur_merged == (reference ? 0u : 2u));
            if (reference) {
                reference_bytes = retained;
                reference_uploads = uploads;
                reference_dispatches = count;
            } else {
                const u64 half_bytes = u64((size.x + 1) / 2) * ((size.y + 1) / 2) * 8;
                assert(retained + (glow ? half_bytes : 0) == reference_bytes);
                assert(uploads == reference_uploads);
                assert(count + (glow ? 0 : 2) == reference_dispatches);
            }
            if (benchmark) {
                std::cout << size.y << "p " << (glow ? "glow" : "ao+contact") << " reference=" << reference
                          << " feature_bytes=" << retained << " effect_dispatches=" << count << " draws=" << stats.draws
                          << " waits=" << stats.device_waits << " copies=" << end.texture_copies - start.texture_copies
                          << " staged_uploads=" << uploads
                          << " allocations=" << end.gpu_memory.allocations - start.gpu_memory.allocations;
                const auto report = [](const char* name, auto& samples) {
                    if (samples.empty())
                        return;
                    std::ranges::sort(samples);
                    std::cout << ' ' << name << "_ms[" << samples.size() << "]=";
                    for (int percentile : {50, 95, 99})
                        std::cout << (percentile == 50 ? "" : "/") << samples[(samples.size() * percentile - 1) / 100];
                };
                report("frame", wall);
                report("record", cpu);
                report("gpu", gpu);
                std::cout << '\n';
            }
            std::vector<u8> pixels;
            Vec2i actual;
            {
                auto scope = renderer.scoped_render_target(target);
                renderer.clear(colors::black);
                renderer.draw_texture(view.texture(), rect);
                assert(renderer.read_rgba(rect, pixels, actual) && actual == size);
            }
            renderer.present();
            if (reference)
                expected = std::move(pixels);
            else
                assert(pixels == expected);
        }
    };
    if (benchmark) {
        for (Vec2i size : {Vec2i{1280, 720}, Vec2i{2560, 1440}}) {
            compare(size, true, true);
            compare(size, false, false);
        }
    } else {
        compare({160, 120}, false, false);
        compare({129, 97}, true, true);
        compare({31, 31}, true, false); // only two levels, with dirt reading the last one
    }
    if (timed)
        renderer.set_gpu_timing_enabled(false);
}
void stock_graph_parity(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    auto compiled = r3d.create_view({160, 120}, {.samples = 1, .hdr = true, .pick = true}).value_or({});
    auto reference = r3d.create_view({160, 120}, {.samples = 1, .hdr = true, .pick = true}).value_or({});
    const auto mesh = r3d.create_mesh(meshes::box({2, 2, 2})).value_or({});
    assert(compiled && reference && mesh);
    Scene3D scene;
    scene.camera = Camera3D::look_at({3, 2, 5}, {});
    scene.lights.shadow_area = {{-4, -4, -4}, {4, 4, 4}};
    scene.lights.cache_shadows = true;
    scene.lights.shadow_resolution = 128;
    scene.ambient_occlusion.enabled = true;
    scene.contact_shadows.enabled = true;
    scene.taa.enabled = true;
    assert(scene.draw(mesh, {}, {.color = Color::rgb(170, 90, 40)}, colors::white, 42));
    std::vector<u8> a, b;
    for (int frame = 0; frame < 16; ++frame) {
        // After the steady sequence alternate two recipes without changing the light or geometry.
        scene.lights.cache_shadows = frame < 12 || frame % 2 == 1;
        scene.debug.graph_reference = false;
        a = shoot(renderer, r3d, compiled, scene);
        assert(r3d.debug_stats().graph_plan &&
               r3d.debug_stats().graph_passes == r3d.debug_stats().graph_plan->order.size() &&
               r3d.debug_stats().graph_reused == (frame != 0 && frame != 12));
        scene.debug.graph_reference = true;
        b = shoot(renderer, r3d, reference, scene);
        assert(r3d.debug_stats().graph_reused == (frame > 0 && frame < 12));
        assert(a == b);
    }
    // The portable template is available without a view. Timings refer to the view's own plan.
    ResourceGraphCompiler shown;
    const auto& plan = shown.compile(stock_frame_graph3d(), ~u64{0});
    assert(plan && plan.order.size() == frame_graph_passes3d && plan.culled_passes == 0);
    const auto& actual = *r3d.debug_stats().graph_plan;
    const auto screens = std::ranges::find(actual.source.passes, "screen_space", &GraphPassDesc::name);
    assert(screens != actual.source.passes.end());
    const auto& depth = actual.source.resources[screens->reads[0]];
    const auto& normals = actual.source.resources[screens->reads[1]];
    assert(depth.persistent &&
           (depth.format == TextureFormat::Depth32Float || depth.format == TextureFormat::Depth24Unorm));
    assert(normals.persistent && normals.format == TextureFormat::Rgba16Float && normals.size == depth.size);
    assert(std::ranges::find(actual.source.passes, "bloom", &GraphPassDesc::name) == actual.source.passes.end());
    const auto check_history = [&](const char* pass, const char* previous, const char* next) {
        const auto stage = std::ranges::find(actual.source.passes, pass, &GraphPassDesc::name);
        assert(stage != actual.source.passes.end());
        assert(std::ranges::any_of(stage->reads, [&](auto id) {
            const auto& input = actual.source.resources[id];
            return input.name == previous && input.imported;
        }));
        assert(std::ranges::any_of(stage->writes, [&](auto id) {
            const auto& output = actual.source.resources[id];
            return output.name == next && output.persistent;
        }));
    };
    check_history("sun_shadow", "previous_sun_shadow_cache", "next_sun_shadow_cache");
    check_history("local_shadows", "previous_local_shadow_cache", "next_local_shadow_cache");
    check_history("temporal_resolve", "previous_temporal_colour", "next_temporal_colour");
    const auto& timed = r3d.debug_stats().graph_pass_ms;
    const auto main = std::ranges::find(actual.source.passes, "main", &GraphPassDesc::name);
    assert(main != actual.source.passes.end());
    f64 passes_ms = 0;
    for (const f64 ms : timed) {
        assert(ms >= 0);
        passes_ms += ms;
    }
    assert(timed[main - actual.source.passes.begin()] > 0 && passes_ms <= r3d.debug_stats().graph_record_ms + 1e-6);
    const auto hit_a = r3d.pick(compiled, {80, 60}), hit_b = r3d.pick(reference, {80, 60});
    assert(hit_a && hit_b && hit_a->hit && hit_b->hit && hit_a->id == hit_b->id);
    std::cout << "stock graph: exact fixed-order parity with HDR, TAA, AO, contact/sun shadows and picking\n";
}
void check_gpu(Renderer2D& renderer) {
    Renderer3D r3d{renderer};
    auto made = r3d.create_view({160, 120}, {.samples = 1, .background = colors::black});
    assert(made);
    View3D view = *made;
    MeshData3D data;
    data.vertices = {{{-1, -1, 0}, {0, 0, 1}, {0, 0}, Color::rgb(0, 0, 255)},
                     {{1, -1, 0}, {0, 0, 1}, {1, 0}, Color::rgb(0, 0, 255)},
                     {{1, 1, 0}, {0, 0, 1}, {1, 1}, Color::rgb(0, 0, 255)},
                     {{-1, 1, 0}, {0, 0, 1}, {0, 1}, Color::rgb(0, 0, 255)}};
    data.indices = {0, 1, 2, 0, 2, 3};
    const auto mesh = r3d.create_mesh(data).value_or({});
    assert(mesh);
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 0, 5}, {});
    scene.lights.sun.color = {};
    scene.lights.ambient = {};
    Material3D material{.color = Color::rgb(0, 0, 255)};
    material.set_emission({.6f, .2f, .05f}, 1);
    const auto picture = [&](const Material3D& m) {
        scene.clear();
        assert(scene.draw(mesh, Mat4f{}, m, Color::rgb(0, 0, 255)));
        return shoot(renderer, r3d, view, scene);
    };
    auto pixels = picture(material);
    const u32 at = (60 * 160 + 80) * 4;
    const Color expected = to_srgb(LinearRgb{.6f, .2f, .05f}.with_alpha());
    assert(std::abs(int(pixels[at]) - expected.r) <= 2 && std::abs(int(pixels[at + 1]) - expected.g) <= 2 &&
           std::abs(int(pixels[at + 2]) - expected.b) <= 2);
    material.emission_mode = EmissionMode3D::BaseRelative;
    pixels = picture(material);
    assert(pixels[at] < 3 && pixels[at + 1] < 3 && pixels[at + 2] > 250);
    material.set_emission({.6f, .2f, .05f}, 2);
    pixels = picture(material);
    assert(pixels[at] > 250 && pixels[at + 1] > expected.g && pixels[at + 2] > expected.b);
    material = {.color = Color::rgb(0, 0, 80), .emissive = 2, .unlit = true};
    pixels = picture(material);
    const auto legacy_blue = to_srgb(LinearRgb{0, 0, 3 * srgb_to_linear(80.f / 255)}.with_alpha());
    assert(pixels[at] < 3 && std::abs(int(pixels[at + 2]) - legacy_blue.b) <= 2);
    material.set_emission({.25f, .02f, .1f}, 1);
    pixels = picture(material);
    const auto independent_unlit = to_srgb(LinearRgb{.25f, .02f, .1f + srgb_to_linear(80.f / 255)}.with_alpha());
    assert(std::abs(int(pixels[at]) - independent_unlit.r) <= 2 &&
           std::abs(int(pixels[at + 1]) - independent_unlit.g) <= 2 &&
           std::abs(int(pixels[at + 2]) - independent_unlit.b) <= 2);
    material.set_emission({0, 0, 0}, 1);
    pixels = picture(material);
    assert(pixels[at] < 3 && pixels[at + 1] < 3 && std::abs(int(pixels[at + 2]) - 80) <= 2);

    for (const bool linear : {false, true}) {
        assert(renderer.set_color_space(linear ? ColorSpace::Linear : ColorSpace::Gamma));
        view = r3d.create_view({160, 120}, {.samples = 1, .background = colors::black, .pick = true}).value_or({});
        assert(view);
        // A zero normal requests flat reconstruction; a usable UV frame must still apply the normal map.
        auto smooth_data = data;
        constexpr std::array<Vec2f, 4> normal_uv{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
        for (u32 i = 0; i < 4; ++i)
            smooth_data.vertices[i].uv = normal_uv[i];
        for (auto& v : smooth_data.vertices)
            v.color = colors::white;
        auto flat_data = smooth_data;
        for (auto& v : flat_data.vertices)
            v.normal = {};
        const auto smooth_mesh = r3d.create_mesh(smooth_data).value_or({});
        const auto flat_mesh = r3d.create_mesh(flat_data).value_or({});
        const u8 bent[]{230, 128, 204, 255};
        const auto normal = renderer.create_texture({1, 1}, TextureFormat::Rgba8, bent);
        assert(normal && smooth_mesh && flat_mesh);
        scene.clear();
        scene.lights.sun = {.direction = {1, 0, 0}, .color = {1, 1, 1}};
        assert(scene.draw(smooth_mesh, {}, {.double_sided = true, .normal = normal}));
        const auto mapped = shoot(renderer, r3d, view, scene);
        scene.clear();
        assert(scene.draw(flat_mesh, {}, {.double_sided = true, .normal = normal}));
        const auto reconstructed = shoot(renderer, r3d, view, scene);
        for (std::size_t i = 0; i < mapped.size(); ++i)
            assert(std::abs(int(mapped[i]) - reconstructed[i]) <= 1);
        assert(mapped[at] > 100);
        // Keep the normal texels fixed but turn the authored +U from X toward Y.
        for (auto& v : smooth_data.vertices)
            v.tangent = {0, 1, 0, 1};
        const auto turned = r3d.create_mesh(smooth_data).value_or({});
        scene.clear();
        assert(scene.draw(turned, {}, {.double_sided = true, .normal = normal}));
        assert(shoot(renderer, r3d, view, scene)[at] < 12);
        // A minified checker averages to a flat direction. Its lost vector length should
        // still reduce the direct highlight when specular AA is enabled.
        const u8 alternating[]{230, 128, 204, 255, 25, 128, 204, 255, 25, 128, 204, 255, 230, 128, 204, 255};
        const auto bumps = renderer.create_texture({2, 2}, TextureFormat::Rgba8, alternating);
        assert(bumps);
        renderer.set_scale_mode(bumps, ScaleMode::Mipmapped);
        Material3D tiled{.roughness = .2f, .normal = bumps};
        tiled.uv_scale = {512, 512};
        tiled.wrap_u = tiled.wrap_v = Wrap3D::Repeat;
        scene.clear();
        scene.lights.sun = {.direction = {0, 0, 1}, .color = {.04f, .04f, .04f}};
        assert(scene.draw(turned, {}, tiled));
        scene.specular_aa = 0;
        const auto sharp = shoot(renderer, r3d, view, scene);
        scene.specular_aa = .5f;
        const auto softened = shoot(renderer, r3d, view, scene);
        std::cerr << "normal mip highlight: " << int(sharp[at]) << " -> " << int(softened[at]) << '\n';
        assert(sharp[at] > softened[at] + 10);
        scene.specular_aa = 0;
        scene.lights.sun.color = {};
        for (auto& v : data.vertices)
            v.color = colors::white;
        const auto white = r3d.create_mesh(data).value_or({});
        assert(white);
        const Material3D red{.color = Color::rgba(255, 0, 0, 128), .unlit = true, .blend = Blend3D::Alpha};
        const Material3D green{.color = Color::rgba(0, 255, 0, 128), .unlit = true, .blend = Blend3D::Alpha};
        const auto near = Mat4f::translation({0, 0, 1}), far = Mat4f::translation({0, 0, -2});
        const std::array<MeshInstance3D, 2> copies{{{near}, {far}}};
        scene.clear();
        assert(scene.draw_instanced(white, copies, red));
        assert(scene.draw(white, {}, green));
        const auto batched = shoot(renderer, r3d, view, scene);
        scene.clear();
        assert(scene.draw(white, far, red));
        assert(scene.draw(white, {}, green));
        assert(scene.draw(white, near, red));
        assert(shoot(renderer, r3d, view, scene) == batched);
        const f32 alpha = 128.f / 255;
        const auto expect_center = [&](const std::vector<u8>& picture, LinearRgb light) {
            // Gamma targets preserve the existing display-encoded blend contract; linear targets blend radiance.
            const auto color = linear ? to_srgb(light.with_alpha())
                                      : Color::rgb(u8(std::lround(light.r * 255)), u8(std::lround(light.g * 255)),
                                                   u8(std::lround(light.b * 255)));
            std::cerr << "composition pixel " << int(picture[at]) << ',' << int(picture[at + 1]) << ','
                      << int(picture[at + 2]) << " expected " << int(color.r) << ',' << int(color.g) << ','
                      << int(color.b) << '\n';
            assert(std::abs(int(picture[at]) - color.r) <= 3 && std::abs(int(picture[at + 1]) - color.g) <= 3 &&
                   std::abs(int(picture[at + 2]) - color.b) <= 3);
        };
        expect_center(batched, {alpha + alpha * (1 - alpha) * (1 - alpha), alpha * (1 - alpha), 0});
        if (r3d.capabilities().particles) {
            const std::array<ParticleSprite3D, 2> sprites{
                {{{0, 0, 1}, 2, 0, {1, 0, 0}, alpha}, {{0, 0, -2}, 2, 0, {1, 0, 0}, alpha}}};
            scene.clear();
            assert(scene.draw(white, {}, green));
            assert(scene.draw_particles({.softness = 0}, sprites));
            expect_center(shoot(renderer, r3d, view, scene),
                          {alpha + alpha * (1 - alpha) * (1 - alpha), alpha * (1 - alpha), 0});
            scene.clear();
            assert(scene.draw(white, {}, green));
            assert(scene.draw(white, near, red));
            const ParticleSprite3D spark{{0, 0, -2}, 2, 0, {0, 0, 1}, 1};
            assert(scene.draw_particles({.blend = ParticleBlend3D::Additive, .softness = 0}, {&spark, 1}));
            expect_center(shoot(renderer, r3d, view, scene), {alpha, alpha * (1 - alpha), (1 - alpha) * (1 - alpha)});
        }
        const u8 texels[]{255, 0, 0, 255, 0, 255, 0, 255};
        const auto image = renderer.create_texture_from_rgba(texels, {2, 1});
        assert(image);
        renderer.set_scale_mode(image, ScaleMode::Mipmapped);
        for (auto& v : data.vertices)
            v.uv = {1.25f, .5f};
        const auto sampling_mesh = r3d.create_mesh(data).value_or({});
        material = {};
        material.set_emission({1, 1, 1});
        material.emissive_texture = image;
        material.texture_samplers[4] = TextureSampler3D{Wrap3D::Repeat, Wrap3D::Clamp, TextureFilter3D::Nearest,
                                                        TextureFilter3D::Nearest, MipFilter3D::None};
        scene.clear();
        const auto left = Mat4f::translation({-1.1f, 0, 0}) * Mat4f::scaling({.7f, .7f, .7f});
        const auto right = Mat4f::translation({1.1f, 0, 0}) * Mat4f::scaling({.7f, .7f, .7f});
        assert(scene.draw(sampling_mesh, left, material));
        material.texture_samplers[4]->wrap_u = Wrap3D::Clamp;
        assert(scene.draw(sampling_mesh, right, material));
        pixels = shoot(renderer, r3d, view, scene);
        for (bool is_right : {false, true}) {
            const auto projected = scene.camera.project({is_right ? 1.1f : -1.1f, 0, 0}, {0, 0, 160, 120});
            assert(projected);
            const auto i = (u32(projected->pos.y) * 160 + u32(projected->pos.x)) * 4;
            assert(pixels[i + (is_right ? 1 : 0)] > 250 && pixels[i + (is_right ? 0 : 1)] < 3);
        }

        // The same image's left texel is red, its right green. Only emission uses the second placement.
        auto independent = data;
        for (auto& v : independent.vertices) {
            v.uv = {.25f, .5f};
            v.emissive_uv_delta = {.5f, 0};
        }
        const auto two_maps = r3d.create_mesh(independent).value_or({});
        material.texture = image;
        material.unlit = true;
        scene.clear();
        assert(scene.draw(two_maps, {}, material));
        const auto mixed = shoot(renderer, r3d, view, scene);
        assert(mixed[at] > 250 && mixed[at + 1] > 250 && mixed[at + 2] < 3);
        // Both alphas round to byte 128. Only the second should survive a 0.501 cutoff.
        Material3D masked{.unlit = true, .blend = Blend3D::Mask, .alpha_cutoff = .501f};
        for (const float alpha : {.5009f, .5011f}) {
            masked.set_base_color({1, 1, 1, alpha});
            scene.clear();
            assert(scene.draw(two_maps, {}, masked));
            const auto cut = shoot(renderer, r3d, view, scene);
            assert(alpha < masked.alpha_cutoff ? cut[at] < 3 : cut[at] > 250);
        }
        // A mask accepts equality, including fully transparent pixels at a zero cutoff.
        masked.set_base_color({1, 0, 0, 0});
        for (const float cutoff : {0.0f, .5f}) {
            masked.alpha_cutoff = cutoff;
            scene.clear();
            assert(scene.draw(white, {}, masked, colors::white, 17));
            const auto cut = shoot(renderer, r3d, view, scene);
            const auto hit = r3d.pick(view, {80, 60});
            assert(hit && hit->hit == (cutoff == 0));
            assert(hit->hit ? hit->id == 17 && cut[at] > 250 : cut[at] < 3);
        }

        const auto sphere = r3d.create_mesh(meshes::sphere(1, 32, 16), {.clusters = true}).value_or({});
        assert(sphere && sphere.cluster_count() > 1);
        for (const bool gpu_cut : {false, true}) {
            scene.clear();
            scene.debug.gpu_culling = gpu_cut;
            assert(scene.draw(sphere, {}, {.unlit = true}));
            scene.lod.enabled = false;
            const auto complete = shoot(renderer, r3d, view, scene);
            scene.lod.enabled = true;
            for (const u32 budget : {0u, 1u}) {
                scene.lod.max_cluster_triangles = budget;
                assert(shoot(renderer, r3d, view, scene) == complete);
                assert(r3d.debug_stats().cluster_budget_fallbacks == 1 && r3d.debug_stats().cluster_overflow == 0);
            }
            scene.lod.max_cluster_triangles = sphere.leaf_triangles() - 1;
            (void)shoot(renderer, r3d, view, scene);
            assert(r3d.debug_stats().cluster_budget_fallbacks == 1);
            scene.lod.max_cluster_triangles = sphere.leaf_triangles();
            (void)shoot(renderer, r3d, view, scene);
            assert(r3d.debug_stats().cluster_budget_fallbacks == 0);
        }
        if (linear && r3d.capabilities().global_illumination) {
            scene.clear();
            scene.lod.enabled = false;
            scene.global_illumination = {.enabled = true,
                                         .area = {{-2, -2, -2}, {2, 2, 2}},
                                         .cell = .25f,
                                         .levels = 1,
                                         .side = 32,
                                         .height = 32,
                                         .probes = {.enabled = false}};
            material = {.color = Color::rgb(0, 0, 255), .double_sided = true};
            material.set_emission({.6f, .2f, .05f}, 2);
            const auto record = [&] {
                scene.clear();
                assert(scene.draw(mesh, {}, material, Color::rgb(0, 0, 255)));
                assert(r3d.render(view, scene));
                renderer.present();
                return r3d.debug_stats().gi_built;
            };
            const auto emitted = [&](LinearRgb expected) {
                GiScene3D voxels;
                assert(r3d.read_gi_scene(view, voxels).value_or(false));
                std::array<f32, 3> peak{};
                for (std::size_t i = 0; i < voxels.emission.size(); ++i)
                    peak[i % 3] = std::max(peak[i % 3], voxels.emission[i]);
                assert(std::abs(peak[0] - expected.r) < .01f && std::abs(peak[1] - expected.g) < .01f &&
                       std::abs(peak[2] - expected.b) < .01f);
            };
            assert(record());
            emitted({1.2f, .4f, .1f});
            material.emissive = 4;
            assert(!record()); // intensity-only changes retain voxel attributes
            emitted({2.4f, .8f, .2f});
            const u8 green_pixel[]{0, 255, 0, 255}, red_pixel[]{255, 0, 0, 255};
            material.emissive_texture = renderer.create_texture_from_rgba(green_pixel, {1, 1});
            assert(material.emissive_texture);
            const auto settle = [&] {
                bool changed = false;
                for (int i = 0; i < 8; ++i)
                    changed = record() || changed;
                return changed;
            };
            assert(settle());
            emitted({0, .8f, 0});
            assert(renderer.update_texture(material.emissive_texture, {}, {1, 1}, red_pixel));
            assert(settle()); // same image handle, new pixels: voxel attributes must be refreshed
            emitted({2.4f, 0, 0});
            material.emission_color = {0, 0, 0};
            bool rebuilt = false;
            for (int i = 0; i < 8; ++i)
                rebuilt = record() || rebuilt;
            assert(rebuilt);
            emitted({0, 0, 0});
        }
        std::cout << "composition: cross-batch meshes, particles and additive behind alpha; complete cluster budget "
                     "fallback\n";
    }
#if KIN_ENABLE_IMAGE_IO
    Scratch scratch;
    std::filesystem::copy_file(std::filesystem::path{KIN_TEST_MODELS} / "shared pixel.png",
                               scratch.path / "shared pixel.png");
    std::ifstream input(std::filesystem::path{KIN_TEST_MODELS} / "shared-a.gltf");
    const std::string text{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    const auto parsed = parse_json(text);
    assert(parsed.ok());
    auto root = parsed.value->members();
    root["materials"] = *parse_json(R"([{"pbrMetallicRoughness":{"baseColorFactor":[0,0,1,1],
        "baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":0}},
        "emissiveFactor":[0.6,0.2,0.05],"emissiveTexture":{"index":1},"occlusionTexture":{"index":1},
        "extensions":{"KHR_materials_emissive_strength":{"emissiveStrength":3}}}])")
                             .value;
    root["extensionsUsed"] = *parse_json(R"(["KHR_materials_emissive_strength"])").value;
    root["textures"] = *parse_json(R"([{"source":0,"sampler":0},{"source":0,"sampler":1}])").value;
    u32 cases = 0;
    for (const int min : {9728, 9729, 9984, 9985, 9986, 9987})
        for (const int mag : {9728, 9729})
            for (const int u : {33071, 10497, 33648})
                for (const int v : {33071, 10497, 33648}) {
                    root["samplers"] =
                        *parse_json("[{\"minFilter\":" + std::to_string(min) + ",\"magFilter\":" + std::to_string(mag) +
                                    ",\"wrapS\":" + std::to_string(u) + ",\"wrapT\":" + std::to_string(v) +
                                    "},{\"wrapS\":33071,\"wrapT\":33071}]")
                             .value;
                    const auto path = scratch.path / "sample.gltf";
                    {
                        std::ofstream stream(path);
                        JsonWriter json{stream};
                        write_json(json, JsonValue{root});
                    }
                    auto model = r3d.load_model(path);
                    if (!model)
                        throw std::runtime_error(diagnostics3d_text(r3d.diagnostics()));
                    const auto& m = model->parts[0].material;
                    assert(m.emission_mode == EmissionMode3D::Independent && m.emissive == 3 &&
                           m.emission_color == (LinearRgb{.6f, .2f, .05f}));
                    assert(m.texture == m.emissive_texture && m.metallic_roughness == m.occlusion &&
                           m.texture != m.occlusion);
                    const auto s = *m.texture_samplers[0];
                    assert(s.mag == (mag == 9728 ? TextureFilter3D::Nearest : TextureFilter3D::Linear));
                    assert(s.min == (min == 9728 || min == 9984 || min == 9986 ? TextureFilter3D::Nearest
                                                                               : TextureFilter3D::Linear));
                    assert(s.mip == (min == 9728 || min == 9729   ? MipFilter3D::None
                                     : min == 9984 || min == 9985 ? MipFilter3D::Nearest
                                                                  : MipFilter3D::Linear));
                    const auto wrap = [](int w) {
                        return w == 33071 ? Wrap3D::Clamp : w == 33648 ? Wrap3D::Mirror : Wrap3D::Repeat;
                    };
                    assert(s.wrap_u == wrap(u) && s.wrap_v == wrap(v));
                    assert(m.texture_samplers[4]->wrap_u == Wrap3D::Clamp &&
                           m.texture_samplers[4]->mip == MipFilter3D::Linear);
                    ++cases;
                }
    std::cout << "material fidelity: " << cases << " imported sampler combinations, RGB emission and shared images\n";
    root["materials"] = *parse_json(R"([{"pbrMetallicRoughness":{"baseColorFactor":[0.2,0.4,0.6,1]},
        "emissiveFactor":[1,0,0],"extensions":{"KHR_materials_unlit":{}}}])")
                             .value;
    root["extensionsUsed"] = *parse_json(R"(["KHR_materials_unlit"])").value;
    const auto path = scratch.path / "unlit.gltf";
    {
        std::ofstream stream(path);
        JsonWriter json{stream};
        write_json(json, JsonValue{root});
    }
    const auto unlit_model = r3d.load_model(path);
    assert(unlit_model && unlit_model->parts[0].material.unlit && unlit_model->parts[0].material.emissive == 0);
    // Diffuse transmission through a volume as kin's subsurface scattering: the factor the share, the thickness, the
    // radius distance / -ln(colour) / 3.5 a channel; without a volume, none.
    const auto load = [&](const char* material) {
        root["materials"] = *parse_json(material).value;
        root["extensionsUsed"] = *parse_json(R"(["KHR_materials_diffuse_transmission", "KHR_materials_volume"])").value;
        const auto file = scratch.path / "subsurface.gltf";
        {
            std::ofstream stream(file);
            JsonWriter json{stream};
            write_json(json, JsonValue{root});
        }
        auto model = r3d.load_model(file);
        assert(model);
        return model->parts[0].material;
    };
    const Material3D disabled = load(R"([{"normalTexture":{"index":0,"scale":0},
        "occlusionTexture":{"index":0,"strength":0}}])");
    assert(disabled.normal && disabled.normal_scale == 0 && disabled.occlusion && disabled.occlusion_strength == 0);
    const Material3D wax = load(R"([{"extensions":{"KHR_materials_diffuse_transmission":{
        "diffuseTransmissionFactor":0.75},"KHR_materials_volume":{"thicknessFactor":0.02,"attenuationDistance":0.01,
        "attenuationColor":[0.5,0.25,0.125]}}}])");
    const auto near = [](f32 a, f32 b) { return std::abs(a - b) < 1e-6f; };
    assert(near(wax.subsurface, 0.75f) && wax.subsurface_transmission && near(wax.subsurface_thickness, 0.02f));
    assert(near(wax.subsurface_radius.r, 0.01f / std::log(2.0f) / 3.5f) &&
           near(wax.subsurface_radius.b, 0.01f / std::log(8.0f) / 3.5f));
    const Material3D thin =
        load(R"([{"extensions":{"KHR_materials_diffuse_transmission":{"diffuseTransmissionFactor":0.75}}}])");
    assert(thin.subsurface == 0.0f && !thin.subsurface_transmission);
#endif
}
} // namespace
int main(int argc, char** argv) {
    const std::string_view selected = argc == 2 ? argv[1] : "";
    if (argc > 2 || (!selected.empty() && selected != "--particle-capacity" && selected != "--cluster-reservations" &&
                     selected != "--frame-cost")) {
        std::cerr << "usage: kin_render3d_fidelity_tests [--particle-capacity|--cluster-reservations|--frame-cost]\n";
        return 2;
    }
    cpu();
    bool ready = false;
    const char* require = std::getenv("KIN_REQUIRE_GPU_TESTS");
    try {
        App app;
        auto& window = app.create_window({.title = "material fidelity", .width = 160, .height = 120, .hidden = true});
        auto backend = make_render_backend(window, false, true);
        if (!backend || backend->name() != "SDL_GPU")
            throw std::runtime_error("SDL_GPU unavailable");
        Renderer2D renderer{std::move(backend)};
        ready = true;
        if (selected.empty() || selected == "--frame-cost")
            frame_cost(renderer, selected == "--frame-cost");
        if (selected.empty() || selected == "--particle-capacity")
            particle_capacity_composition(renderer);
        if (selected.empty() || selected == "--cluster-reservations")
            cluster_shadow_reservations(renderer);
        if (selected.empty()) {
            check_gpu(renderer);
            stock_graph_parity(renderer);
            output_sequence(renderer);
            temporal_edges(renderer);
        }
        return 0;
    } catch (const std::exception& e) {
        const bool fail = ready || (require && require[0] && require[0] != '0');
        std::cerr << (fail ? "[FAIL] " : "[SKIP] ") << e.what() << '\n';
        return fail ? 1 : 77;
    }
}
