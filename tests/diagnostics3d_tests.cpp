#include "../tools/asset_preview/options.hpp"

#include <cassert>
#include <iostream>
#include <kin/ecs/scene3d.hpp>
#include <kin/render3d/debug_diagnostics3d.hpp>
#include <kin/render3d/graphics3d.hpp>
#include <map>

namespace {
void graphics_presets() {
    using namespace kin;
    using Preset = GraphicsPreset3D;
    for (auto preset : {Preset::Auto, Preset::Low, Preset::Medium, Preset::High})
        assert(parse_graphics_preset3d(graphics_preset_name3d(preset)) == preset);
    assert(!parse_graphics_preset3d("ultra") && !parse_graphics_preset3d(""));

    RendererCapabilities3D can;
    can.max_samples = 8;
    can.max_samples_hdr = 2;
    can.max_anisotropy = 16;
    can.ambient_occlusion = can.contact_shadows = can.global_illumination = true;
    SceneEnvironment3D authored;
    authored.view.pick = true;
    authored.view.exposure = 1.5f;
    authored.view.bloom = .5f;
    authored.lights.shadow_resolution = 4096;
    authored.ambient_occlusion.enabled = authored.contact_shadows.enabled = authored.global_illumination.enabled = true;
    auto scene = authored;
    const auto normal = apply_graphics_preset3d(Preset::Auto, can, scene);
    assert(normal.selected == Preset::Medium && scene.view.samples == 2 && scene.anisotropy == 4);
    assert(scene.ambient_occlusion.half_resolution && !scene.contact_shadows.enabled &&
           scene.global_illumination.enabled);
    assert(scene.lights.shadow_resolution == 1024 && scene.lights.local_shadow_resolution == 512);

    can.software = true;
    scene = authored;
    const auto low = apply_graphics_preset3d(Preset::Auto, can, scene);
    assert(low.selected == Preset::Low && low.samples == 1 && low.anisotropy == 1);
    assert(!scene.ambient_occlusion.enabled && !scene.contact_shadows.enabled && !scene.global_illumination.enabled);
    assert(low.reductions.count == 3 && scene.lights.shadow_resolution == 512);
    assert(scene.view.pick && scene.view.bloom == .5f && scene.view.exposure == 1.5f);

    scene = authored;
    const auto high = apply_graphics_preset3d(Preset::High, can, scene);
    assert(high.selected == Preset::High && high.target_samples == 4 && high.samples == 2); // bloom uses HDR
    assert(scene.anisotropy == 8 && scene.lights.shadow_resolution == 2048);
    assert(scene.contact_shadows.enabled && !scene.ambient_occlusion.half_resolution && high.reductions.count == 0);

    can = {};
    can.max_samples = 4;
    scene = authored;
    assert(apply_graphics_preset3d(Preset::Auto, can, scene).selected == Preset::Low);
    scene = authored;
    scene.taa.enabled = true;
    scene.view.render_scale = .75f;
    scene.view.temporal_history_scale = 2;
    const auto limited = apply_graphics_preset3d(Preset::High, can, scene);
    assert(limited.samples == 1 && limited.anisotropy == 1 && limited.reductions.count == 5);
    assert(!scene.taa.enabled && scene.view.render_scale == 1 && scene.view.temporal_history_scale == 1);

    Scene3D native;
    ViewOptions3D view;
    native.lights.shadow_resolution = 256;
    assert(apply_graphics_preset3d(Preset::High, can, native, view).samples == 4);
    assert(native.lights.shadow_resolution == 256 && !native.ambient_occlusion.enabled);
    can.temporal_aa = can.temporal_upscaling = native.taa.enabled = true;
    view.render_scale = .75f;
    apply_graphics_preset3d(Preset::High, can, native, view);
    assert(view.samples == 1 && view.render_scale == .75f && native.taa.enabled);
}
} // namespace

int main() {
    using namespace kin;
    graphics_presets();
    RenderDebugStats3D stats;
    stats.cpu_ms = 1.25;
    stats.draws = 7;
    stats.triangles = 12345;
    stats.shadow_cached = true;
    stats.feature_bytes = 4096;
    stats.local_shadow_bytes = 8192;
    // Disabled sinks accept arbitrary stats without touching resources/state.
    record_render3d_debug_diagnostics(nullptr, stats);
    RuntimeDebugOptions debug;
    record_render3d_debug_diagnostics(&debug, stats);
    std::map<std::string, std::string> rows;
    std::map<std::string, double> timings;
    std::map<std::string, int> calls;
    debug.record_status = [&](std::string_view name, std::string value) {
        ++calls[std::string(name)];
        rows[std::string(name)] = std::move(value);
    };
    debug.record_timing = [&](std::string_view name, double value) { timings[std::string(name)] = value; };
    stats.triangles_complete = false;
    record_render3d_diagnostics(&debug, stats, {1920, 1080});
    assert(rows.at("3D main").find("partial") != std::string::npos);
    assert(!rows.contains("3D uploads/frame") && !rows.contains("3D dispatches"));
    stats.triangles_complete = true;
    calls.clear();
    record_render3d_debug_diagnostics(&debug, stats, {1920, 1080});
    for (const auto& [name, count] : calls)
        assert(count == 1);
    assert(timings.at("render3d.cpu") == 1.25);
    assert(rows.at("3D main").find("12345 triangles") != std::string::npos);
    assert(rows.at("3D shadows").find("cached") != std::string::npos);
    assert(rows.at("3D feature targets") == "4 KiB");
    assert(rows.at("3D local shadows") == "8 KiB");
    const auto count = rows.size();
    stats.draws = 9;
    stats.cpu_ms = 2;
    record_render3d_debug_diagnostics(&debug, stats, {640, 480});
    assert(rows.size() == count && timings.size() == 1 && timings.at("render3d.cpu") == 2);
    assert(rows.at("3D main").starts_with("9 draws"));
    // Reject bad CLI modes, dimensions and NaNs before creating an app/device.
    auto parse = [](std::initializer_list<const char*> args) {
        std::vector<char*> raw;
        for (const auto* arg : args)
            raw.push_back(const_cast<char*>(arg));
        return asset_preview::parse(int(raw.size()), raw.data());
    };
    auto options = parse({"preview", "--root", ".", "--model", "crate.glb", "--mode=normals", "--width=1920",
                          "--headless", "--frames=2"});
    assert(options.mode == 2 && options.width == 1920 && options.runtime.size() == 3);
    assert(parse({"preview", "--help"}).help);
    for (const auto* bad : {"--mode=unknown", "--width=999999", "--yaw=nan", "--part=-1", "--time=1junk"}) {
        bool refused = false;
        try {
            parse({"preview", "--model", "crate.glb", bad});
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        assert(refused);
    }
    std::cout << "3D diagnostics sinks and asset-preview argument validation passed\n";
}
