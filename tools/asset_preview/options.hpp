#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <kin/assets/content.hpp>
#include <kin/core/json_value.hpp>
#include <kin/platform/input.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kin::asset_preview {
inline constexpr std::string_view modes[] = {"lit",      "base",      "normals", "uv",
                                             "metallic", "roughness", "alpha",   "wireframe"};
inline constexpr int max_action_keys = 9; // 1 to 9 play the animator's actions
struct Options {
    std::filesystem::path root, model, materials, animator;
    std::string variant, clip, shape;
    std::vector<std::pair<std::string, float>> parameters; // --set NAME=VALUE, for the animator
    int width = 960, height = 640, mode = 0, part = -1;
    float yaw = 35, pitch = 25, turntable = 0, time = 0, turn = 0;
    bool hud = false, bounds = false, ground = true, shadows = true, ao = false, orthographic = false, help = false,
         inspect = false, watch = false, skeleton = false, panel = true;
    std::vector<char*> runtime;
};
inline int integer(std::string_view text, int low, int high) {
    int value{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < low || value > high)
        throw std::invalid_argument("invalid integer: " + std::string(text));
    return value;
}
inline float number(std::string_view text) {
    float value{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !std::isfinite(value) ||
        std::abs(value) > 100000)
        throw std::invalid_argument("invalid finite number: " + std::string(text));
    return value;
}
// The files that a .kinanimator names: its machine's and its clips'.
inline std::vector<std::filesystem::path> named_in(const std::filesystem::path& animator) {
    std::vector<std::filesystem::path> files;
    const auto json = parse_json(read_content_text(animator).value_or(""));
    if (!json.ok() || !json.value->is_object())
        return files;
    const auto add = [&](const JsonValue& named) {
        const auto* asset = named.is_object() ? named.find("asset") : &named;
        if (asset && asset->is_string() && !asset->as_string().empty())
            files.emplace_back(asset->as_string());
    };
    if (const auto* machine = json.value->find("machine"))
        add(*machine);
    if (const auto* clips = json.value->find("clips"); clips && clips->is_array())
        for (const auto& clip : clips->items())
            add(clip);
    return files;
}
inline Options parse(int argc, char** argv) {
    Options o;
    o.runtime.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        const auto equals = arg.find('=');
        const auto key = arg.substr(0, equals);
        auto value = [&]() -> std::string_view {
            if (equals != arg.npos)
                return arg.substr(equals + 1);
            if (i + 1 >= argc)
                throw std::invalid_argument("missing value for " + std::string(key));
            return argv[++i];
        };
        if (key == "--root")
            o.root = value();
        else if (key == "--model")
            o.model = value();
        else if (key == "--materials")
            o.materials = value();
        else if (key == "--shape") {
            o.shape = value();
            if (o.shape != "sphere" && o.shape != "cube" && o.shape != "plane")
                throw std::invalid_argument("--shape expects sphere, cube or plane");
        } else if (arg == "--watch")
            o.watch = true;
        else if (key == "--variant")
            o.variant = value();
        else if (key == "--clip")
            o.clip = value();
        else if (key == "--time")
            o.time = number(value());
        else if (key == "--animator")
            o.animator = value();
        else if (key == "--set") {
            const auto pair = value();
            const auto at = pair.find('=');
            if (at == pair.npos || at == 0)
                throw std::invalid_argument("--set takes NAME=VALUE, not " + std::string(pair));
            const auto what = pair.substr(at + 1);
            o.parameters.emplace_back(pair.substr(0, at), what == "true" ? 1.f : what == "false" ? 0.f : number(what));
        } else if (key == "--turn")
            o.turn = number(value());
        else if (key == "--width")
            o.width = integer(value(), 320, 3840);
        else if (key == "--height")
            o.height = integer(value(), 180, 2160);
        else if (key == "--yaw")
            o.yaw = number(value());
        else if (key == "--pitch")
            o.pitch = std::clamp(number(value()), -85.f, 85.f);
        else if (key == "--turntable")
            o.turntable = number(value());
        else if (key == "--part")
            o.part = integer(value(), 0, 255);
        else if (key == "--mode") {
            const auto name = value();
            const auto it = std::find(std::begin(modes), std::end(modes), name);
            if (it == std::end(modes))
                throw std::invalid_argument("unknown inspection mode: " + std::string(name));
            o.mode = int(it - std::begin(modes));
        } else if (arg == "--hud")
            o.hud = true;
        else if (arg == "--bounds")
            o.bounds = true;
        else if (arg == "--skeleton")
            o.skeleton = true;
        else if (arg == "--no-panel")
            o.panel = false;
        else if (arg == "--ao")
            o.ao = true;
        else if (arg == "--ortho")
            o.orthographic = true;
        else if (arg == "--no-ground")
            o.ground = false;
        else if (arg == "--no-shadows")
            o.shadows = false;
        else if (arg == "--inspect")
            o.inspect = true;
        else if (arg == "--help")
            o.help = true;
        else
            o.runtime.push_back(argv[i]); // standard Kin headless/server/profile arguments
    }
    if (o.help)
        return o;
    if (!o.model.empty() && !o.shape.empty())
        throw std::invalid_argument("choose --model or --shape");
    if (o.model.empty()) {
        if (o.materials.empty())
            throw std::invalid_argument("provide --model FILE or --materials FILE");
        if (o.shape.empty())
            o.shape = "sphere";
        if (!o.clip.empty())
            throw std::invalid_argument("--clip requires a model");
        if (!o.animator.empty())
            throw std::invalid_argument("--animator requires a model");
    }
    if (o.root.empty()) {
        auto& source = o.model.empty() ? o.materials : o.model;
        source = std::filesystem::absolute(source).lexically_normal();
        o.root = source.parent_path();
        if (!o.animator.empty()) {
            // The animator names its files from the game's root: the nearest folder over both that has them.
            o.animator = std::filesystem::absolute(o.animator).lexically_normal();
            const auto holds = [&] {
                return std::mismatch(o.root.begin(), o.root.end(), o.animator.begin(), o.animator.end()).first ==
                       o.root.end();
            };
            while (!holds() && o.root.has_relative_path())
                o.root = o.root.parent_path();
            const auto files = named_in(o.animator);
            for (auto root = o.root;; root = root.parent_path()) {
                std::error_code none;
                if (std::ranges::all_of(files,
                                        [&](const auto& f) { return std::filesystem::exists(root / f, none); })) {
                    o.root = root;
                    break;
                }
                if (!root.has_relative_path())
                    break; // none has: what is missing is said as it loads
            }
        }
    }
    o.root = std::filesystem::absolute(o.root).lexically_normal();
    return o;
}
inline InputMap input_map() {
    InputMap map;
    map.bind("preview.quit", Key::Escape);
    map.bind("preview.mode", Key::Tab);
    map.bind("preview.bounds", Key::B);
    map.bind("preview.ground", Key::G);
    map.bind("preview.shadows", Key::S);
    map.bind("preview.ao", Key::A);
    map.bind("preview.projection", Key::O);
    map.bind("preview.freeze", Key::Space);
    map.bind("preview.reload", Key::R);
    map.bind("preview.home", Key::Home);
    map.bind("preview.part", Key::Period);
    map.bind("preview.hud", Key::H);
    map.bind("preview.skeleton", Key::K);
    map.bind("preview.step", Key::Right);
    for (int i = 0; i < max_action_keys; ++i)
        map.bind("preview.action" + std::to_string(i + 1), Key(int(Key::Num1) + i));
    return map;
}
} // namespace kin::asset_preview
