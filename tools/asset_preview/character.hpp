#pragma once

// The character of --animator: played by its .kinanimator as in a game, its parameters on sliders and its actions on
// buttons, going over the ground at the speed its blend is told.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <kin/core/json.hpp>
#include <kin/ecs/render3d.hpp>
#include <kin/ecs/scene3d.hpp>
#include <kin/ecs/world.hpp>
#include <kin/render3d/clip_library3d.hpp>
#include <kin/render3d/retarget3d.hpp>
#include <kin/ui2/context.hpp>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace kin::asset_preview {
// The panels' text: the system's, or without one the pixel font, larger.
inline ui2::TextStyle words(Color color = colors::white) {
    const auto font = ui2::system_ui_font(13);
    return {.font = font, .scale = font.identity() == ui2::bitmap_font().identity() ? 1.5f : 1.f, .color = color};
}

#if KIN_ENABLE_PHYSICS3D // (the ECS that plays an animator is built with it)
class Character {
    // What the animator asks of the game, and how far its slider goes.
    struct Parameter {
        enum class Kind { Number, Flag, Trigger };
        std::string name;
        Kind kind = Kind::Number;
        float low = 0, high = 0;
    };
    EcsWorld _world;
    WorldRenderState3D _state{_world};
    EcsEntity _entity;
    std::shared_ptr<const Model3D> _model;
    std::vector<std::filesystem::path> _files;
    std::vector<Parameter> _parameters;
    std::vector<std::string> _events; // the last few, the newest first
    Quatf _facing{};                  // from ahead being +Z to the way the model faces
    int _skeleton = 0;
    float _heading = 0;

    Parameter& parameter(const std::string& name, Parameter::Kind kind) {
        for (auto& known : _parameters)
            if (known.name == name)
                return known;
        return _parameters.emplace_back(Parameter{.name = name, .kind = kind});
    }
    void find_parameters(const Animator3D& a) {
        const auto number = [&](const std::string& name, float at) {
            auto& p = parameter(name, Parameter::Kind::Number);
            p.low = std::min(p.low, at);
            p.high = std::max(p.high, at);
        };
        if (a.machine)
            for (const auto& transition : a.machine->transitions)
                for (const auto& condition : transition.when)
                    switch (condition.op) {
                    case CondOp::IsTrue:
                    case CondOp::IsFalse:
                        parameter(condition.param, Parameter::Kind::Flag);
                        break;
                    case CondOp::TriggerSet:
                        parameter(condition.param, Parameter::Kind::Trigger);
                        break;
                    case CondOp::Finished:
                        break;
                    default:
                        number(condition.param, condition.threshold);
                    }
        for (const auto& [state, space] : a.blend_spaces)
            for (const auto& entry : space.entries) {
                const auto point = blend_point3d(space, entry, find_clip3d(_entity, entry.clip));
                number(space.parameter, point.position);
                if (!space.across.empty())
                    number(space.across, point.across);
            }
        for (const auto& layer : a.layers)
            if (!layer.parameter.empty())
                parameter(layer.parameter, Parameter::Kind::Number);
        for (auto& p : _parameters) {
            const float room = p.high > p.low ? .25f * (p.high - p.low) : 1;
            p.high += room;
            if (p.low < 0)
                p.low -= room;
        }
        std::ranges::sort(_parameters, {}, &Parameter::name);
    }
    // The blend that says how fast it goes: its state's, or in a state with none (a jump) the first that does.
    static const Animator3D::BlendSpace* pace(const Animator3D& a) {
        if (const auto own = a.blend_spaces.find(a.state); own != a.blend_spaces.end() && own->second.matches_speed())
            return &own->second;
        const std::pair<const std::string, Animator3D::BlendSpace>* first = nullptr;
        for (const auto& space : a.blend_spaces)
            if (space.second.matches_speed() && (!first || space.first < first->first))
                first = &space;
        return first ? &first->second : nullptr;
    }

    // A blend of two parameters from above: its clips at their places, and a dot to drag among them.
    void blend_map(ui2::Context& ui, Animator3D& a, const Animator3D::BlendSpace& space, Rectf map) {
        const auto& up = parameter(space.parameter, Parameter::Kind::Number);
        const auto& right = parameter(space.across, Parameter::Kind::Number);
        ui2::Panel back{.bounds = map, .color = Color::rgb(24, 31, 42)};
        ui2::run(ui, back);
        const auto place = [&](float ahead, float across) {
            return Vec2f{map.x + map.w * (across - right.low) / (right.high - right.low),
                         map.y + map.h * (up.high - ahead) / (up.high - up.low)};
        };
        for (const auto& entry : space.entries) {
            const auto point = blend_point3d(space, entry, find_clip3d(_entity, entry.clip));
            const Vec2f at = place(point.position, point.across);
            ui.renderer()->fill_circle(at, 3.5f, Color::rgb(155, 225, 205));
            const float room = std::min(90.f, map.x + map.w - at.x - 8);
            ui2::Label name{.bounds = {at.x + 6, at.y - 9, room, 18},
                            .text = entry.clip,
                            .text_style = words(Color::rgb(130, 142, 165)),
                            .overflow = ui2::TextOverflow::Ellipsis};
            ui2::run(ui, name);
        }
        if (ui.region(ui2::make_id("character map"), map).active) {
            const Vec2f to = ui.pointer();
            const float along = std::clamp((to.x - map.x) / map.w, 0.f, 1.f);
            const float down = std::clamp((to.y - map.y) / map.h, 0.f, 1.f);
            a.params.set_float(space.across, right.low + along * (right.high - right.low));
            a.params.set_float(space.parameter, up.high - down * (up.high - up.low));
        }
        ui.renderer()->fill_circle(place(a.params.get_float(space.parameter), a.params.get_float(space.across)), 5,
                                   Color::rgb(255, 205, 90));
    }

public:
    float turn = 0;                     // degrees a second, to its left
    float rate = 1;                     // of its time to ours
    static constexpr float width = 300; // of its panel

    // Paths are in `root`. Throws what is wrong with the file, or with the two together.
    Character(const std::filesystem::path& root, const std::filesystem::path& animator,
              std::shared_ptr<const Model3D> model, const std::string& clip)
        : _model(std::move(model)) {
        if (_model->skeletons.empty())
            throw std::runtime_error("the model has no joints for an animator to move");
        const bool skinned = _model->node_skeleton != 0;
        _entity = EcsEntity{_world.raw().entity("character")};
        _entity.set(Transform3D{});
        if (skinned)
            _entity.set(SkinnedMeshRenderer3D{.model = _model});
        else
            _entity.set(ModelRenderer3D{.model = _model});
        _entity.set(Animator3D{.clip = clip});
        _entity.set(AnimatorAsset3D{.asset = {animator.generic_string()}});
        if (const auto bound = resolve_animator3d_assets(_world, root); !bound)
            throw std::runtime_error(diagnostics3d_text(bound.diagnostics));
        const auto& configuration = *_entity.get<AnimatorAsset3D>()->configuration;
        _files.push_back(root / animator);
        if (!configuration.machine_asset.empty())
            _files.push_back(root / configuration.machine_asset);
        if (configuration.library)
            for (const auto& file : configuration.library->source_files())
                _files.push_back(file);
        auto& a = *_entity.get_mut<Animator3D>();
        if (!clip.empty() && !a.machine && !find_clip3d(_entity, clip))
            throw std::runtime_error("animation clip not found: " + clip);
        for (auto& constraint : a.ik_constraints)
            if (constraint.kind == IKKind3D::FootPlacer)
                constraint.ground = [](Vec3f from, Vec3f to) -> std::optional<GroundHit3D> { // a floor at height 0
                    if (from.y < 0 || to.y > 0 || from.y <= to.y)
                        return std::nullopt;
                    return GroundHit3D{.position = from + (to - from) * (from.y / (from.y - to.y))};
                };
        _facing = find_humanoid(_model->skeletons[0]).facing;
        find_parameters(a);
    }

    // Goes on from where `other`, the same character before a change to its files, was.
    void go_on_from(const Character& other) {
        turn = other.turn;
        rate = other.rate;
        _heading = other._heading;
        *_entity.get_mut<Transform3D>() = *other._entity.get<Transform3D>();
        auto& params = _entity.get_mut<Animator3D>()->params;
        params = other._entity.get<Animator3D>()->params;
        params.triggers.clear();
    }
    void set(const std::string& name, float value) {
        const auto found = std::ranges::find(_parameters, name, &Parameter::name);
        if (found == _parameters.end())
            throw std::runtime_error("the animator has no parameter '" + name + "'");
        auto& params = _entity.get_mut<Animator3D>()->params;
        if (found->kind == Parameter::Kind::Flag)
            params.set_bool(name, value != 0);
        else if (found->kind == Parameter::Kind::Number)
            params.set_float(name, value);
        else if (value != 0)
            params.set_trigger(name);
    }
    void play_action(std::size_t index) {
        const auto actions = _entity.get<Animator3D>()->actions;
        if (actions && index < actions->size())
            play_action3d(_entity, (*actions)[index].name, ActionStart3D::Replace);
    }
    void step(float dt) {
        dt *= rate;
        if (dt <= 0)
            return;
        {
            const auto& a = *_entity.get<Animator3D>();
            auto& place = *_entity.get_mut<Transform3D>();
            _heading = std::remainder(_heading + turn * dt, 360.f);
            place.rotation = Quatf::axis_angle({0, 1, 0}, _heading);
            if (const auto* space = a.apply_root_motion ? nullptr : pace(a)) {
                const float right = space->across.empty() ? 0 : a.params.get_float(space->across);
                place.position +=
                    place.rotation.rotate(_facing.rotate({-right, 0, a.params.get_float(space->parameter)})) * dt;
            }
        }
        _state.propagate_transforms();
        _state.animate(dt);
        _state.propagate_transforms();
        _state.apply_ik();
        for (const auto* event : _entity.get<Animator3D>()->events.events())
            _events.insert(_events.begin(), event->name + (event->value.empty() ? "" : " " + event->value));
        _events.resize(std::min<std::size_t>(_events.size(), 4));
    }

    // What to watch for changes, next to the model's own files.
    std::span<const std::filesystem::path> files() const { return _files; }
    int skeleton() const { return _skeleton; }
    const Pose3D& pose() const {
        const auto& a = *_entity.get<Animator3D>();
        return a.ik_pose.joints.empty() ? a.player.pose() : a.ik_pose;
    }
    Vec3f position() const { return _entity.get<Transform3D>()->position; }
    Mat4f placement() const { return _entity.get<Transform3D>()->matrix(); }

    // Its sliders and buttons, down the right edge of a window `size` big.
    void panel(ui2::Context& ui, Vec2f size) {
        auto& a = *_entity.get_mut<Animator3D>();
        const std::size_t actions = a.actions ? a.actions->size() : 0;
        const auto space = a.blend_spaces.find(a.state);
        const bool two_ways = space != a.blend_spaces.end() && !space->second.across.empty();
        const float x = size.x - width - 8, inner = width - 20, row = 24, map_height = two_ways ? 168 : 0;
        const std::size_t rows = 4 + _parameters.size() + (actions + 1) / 2 + (_events.empty() ? 0 : 1);
        float y = 8;
        ui2::Panel back{.id = ui2::make_id("character"),
                        .bounds = {x, y, width, row * float(rows) + map_height + 14},
                        .color = Color::rgba(15, 20, 28, 225),
                        .block_input = true};
        ui2::run(ui, back);
        y += 7;
        const auto text = [&](float left, float wide, std::string what, Color color = colors::white) {
            ui2::Label label{.bounds = {x + 10 + left, y, wide, row - 4},
                             .text = std::move(what),
                             .text_style = words(color),
                             .overflow = ui2::TextOverflow::Ellipsis};
            ui2::run(ui, label);
        };
        const auto slider = [&](const std::string& name, float value, float low, float high) {
            text(0, 96, name);
            ui2::Slider knob{.id = ui2::make_id("character", name),
                             .bounds = {x + 110, y, 120, row - 6},
                             .value = value,
                             .min = low,
                             .max = high};
            ui2::run(ui, knob);
            char number[24];
            std::snprintf(number, sizeof(number), "%.2f", double(knob.value));
            text(228, inner - 228, number, Color::rgb(155, 225, 205));
            y += row;
            return knob.value;
        };
        const auto button = [&](float left, float wide, const std::string& name) {
            ui2::Button press{.id = ui2::make_id("character button", name),
                              .bounds = {x + 10 + left, y, wide, row - 4},
                              .label = name,
                              .text_style = words(),
                              .style = {.padding = {8, 2, 8, 2}},
                              .overflow = ui2::TextOverflow::Ellipsis};
            ui2::run(ui, press);
            return press.clicked;
        };
        text(0, inner, a.machine ? "state " + a.state : a.clip.empty() ? "no clip" : a.clip, Color::rgb(155, 225, 205));
        y += row;
        std::string shown;
        for (const auto& [clip, weight] : a.player.base_clips()) {
            char share[16];
            std::snprintf(share, sizeof(share), " %.0f%%  ", double(weight * 100));
            shown += clip->name + share;
        }
        text(0, inner, shown, Color::rgb(175, 185, 205));
        y += row;
        if (two_ways) {
            blend_map(ui, a, space->second, {x + 10, y, inner, map_height - 8});
            y += map_height;
        }
        for (const auto& p : _parameters) {
            if (p.kind == Parameter::Kind::Number) {
                a.params.set_float(p.name, slider(p.name, a.params.get_float(p.name), p.low, p.high));
                continue;
            }
            if (p.kind == Parameter::Kind::Trigger) {
                if (button(0, inner, p.name))
                    a.params.set_trigger(p.name);
            } else {
                ui2::Toggle flag{.id = ui2::make_id("character", p.name),
                                 .bounds = {x + 10, y, inner, row - 4},
                                 .label = p.name,
                                 .text_style = words(),
                                 .value = a.params.get_bool(p.name)};
                ui2::run(ui, flag);
                a.params.set_bool(p.name, flag.value);
            }
            y += row;
        }
        turn = slider("turning", turn, -180, 180);
        rate = slider("time", rate, 0, 2);
        for (std::size_t i = 0; i < actions; ++i) {
            const float half = inner / 2;
            if (button(i % 2 ? half + 2 : 0, half - 2, (*a.actions)[i].name))
                play_action(i);
            if (i % 2 || i + 1 == actions)
                y += row;
        }
        if (!_events.empty()) {
            std::string list;
            for (const auto& event : _events)
                list += event + "   ";
            text(0, inner, list, Color::rgb(175, 185, 205));
        }
    }

    void write_report(JsonWriter& json) const {
        const auto& a = *_entity.get<Animator3D>();
        const auto place = position();
        json.key("animator").begin_object().field("state", a.state).field("actions_playing", [&] {
            u32 playing = 0;
            for (u32 slot = 0; slot < ActionPlayback3D::slots; ++slot)
                playing += a.player.action_busy(slot);
            return playing;
        }());
        json.key("position").begin_array().value(place.x).value(place.y).value(place.z).end_array();
        json.key("clips").begin_object();
        for (const auto& [clip, weight] : a.player.base_clips())
            json.field(clip->name, weight);
        json.end_object().key("parameters").begin_object();
        for (const auto& p : _parameters)
            if (p.kind == Parameter::Kind::Number)
                json.field(p.name, a.params.get_float(p.name));
            else if (p.kind == Parameter::Kind::Flag)
                json.field(p.name, a.params.get_bool(p.name));
        json.end_object().end_object();
    }
};
#else
class Character {
public:
    float turn = 0;
    static constexpr float width = 0;
    Character(const std::filesystem::path&, const std::filesystem::path&, std::shared_ptr<const Model3D>,
              const std::string&) {
        throw std::runtime_error("--animator needs a build with KIN_ENABLE_PHYSICS3D");
    }
    void go_on_from(const Character&) {}
    void set(const std::string&, float) {}
    void play_action(std::size_t) {}
    void step(float) {}
    std::span<const std::filesystem::path> files() const { return {}; }
    int skeleton() const { return -1; }
    Pose3D pose() const { return {}; }
    Vec3f position() const { return {}; }
    Mat4f placement() const { return {}; }
    void panel(ui2::Context&, Vec2f) {}
    void write_report(JsonWriter&) const {}
};
#endif
} // namespace kin::asset_preview
