#include <algorithm>
#include <cmath>
#include <kin/anim/anim_format.hpp>
#include <kin/anim/binding.hpp>
#include <kin/assets/content.hpp>
#include <kin/ecs/animator.hpp>
#include <kin/ecs/scene3d.hpp>
#include <stdexcept>
#include <unordered_set>

namespace kin {
namespace {

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}
void fields(const JsonValue& value, std::initializer_list<std::string_view> names) {
    require(value.is_object(), "expected object");
    for (const auto& [key, ignored] : value.members()) {
        (void)ignored;
        require(std::find(names.begin(), names.end(), key) != names.end(), "unknown field '" + key + "'");
    }
}
std::string string(const JsonValue& value, std::string_view key, std::string_view fallback = {}) {
    const auto* member = value.find(key);
    require(!member || member->is_string(), "expected string '" + std::string(key) + "'");
    return member ? member->as_string() : std::string(fallback);
}
f32 number(const JsonValue& value, std::string_view key, f32 fallback, f32 min, f32 max) {
    const auto* member = value.find(key);
    require(!member || (member->is_number() && std::isfinite(member->as_number()) && member->as_number() >= min &&
                        member->as_number() <= max),
            "invalid number '" + std::string(key) + "'");
    return member ? f32(member->as_number()) : fallback;
}
bool boolean(const JsonValue& value, std::string_view key, bool fallback) {
    const auto* member = value.find(key);
    require(!member || member->is_bool(), "expected bool '" + std::string(key) + "'");
    return member ? member->as_bool() : fallback;
}
const JsonValue::Array& array(const JsonValue& value, std::string_view key, size_t maximum) {
    const auto* member = value.find(key);
    static const JsonValue::Array empty;
    require(!member || (member->is_array() && member->items().size() <= maximum),
            "invalid/oversized array '" + std::string(key) + "'");
    return member ? member->items() : empty;
}
std::vector<std::string> names(const JsonValue& value, std::string_view key) {
    std::vector<std::string> result;
    for (const auto& name : array(value, key, 256)) {
        require(name.is_string() && !name.as_string().empty(), "expected a name in '" + std::string(key) + "'");
        result.push_back(name.as_string());
    }
    return result;
}
Vec3f vector(const JsonValue& value, std::string_view key, Vec3f fallback) {
    const auto* member = value.find(key);
    if (!member)
        return fallback;
    std::string error;
    const auto parsed = component_field_value_from_json(ComponentFieldKind::Vec3f, *member, error);
    require(parsed.has_value(), "invalid vector '" + std::string(key) + "': " + error);
    return std::get<Vec3f>(*parsed);
}
Vec3f axis(const JsonValue& value, std::string_view key, Vec3f fallback) {
    const Vec3f v = vector(value, key, fallback);
    require(length(v) > 1e-6f, "'" + std::string(key) + "' has no direction");
    return v;
}

std::shared_ptr<const AnimatorConfiguration3D> load(const std::filesystem::path& path,
                                                    const std::filesystem::path& root) {
    const auto bytes = content_file_size(path);
    require(bytes && *bytes <= 1024 * 1024, "configuration missing or exceeds 1 MiB");
    auto text = read_content_text(path);
    require(text.has_value(), "cannot read configuration");
    require(text->size() <= 1024 * 1024, "configuration exceeds 1 MiB");
    auto parsed = parse_json(*text);
    require(parsed.ok(), "invalid JSON: " + parsed.error);
    const auto& json = *parsed.value;
    fields(json, {"schema", "clips", "machine", "blend_spaces", "once", "layers", "fades", "ik", "lean", "springs",
                  "events", "footsteps", "actions"});
    require(string(json, "schema") == "kin.animator3d/1", "unsupported animator schema");
    auto config = std::make_shared<AnimatorConfiguration3D>();
    config->source = std::move(*text);
    std::vector<ClipLibrary3D::Source> lent;
    for (const auto& value : array(json, "clips", 64)) {
        if (!value.is_string())
            fields(value, {"asset", "names", "joints"});
        const auto asset = value.is_string() ? value.as_string() : string(value, "asset");
        require(!asset.empty(), "'clips' lists files: each needs an asset");
        ClipLibrary3D::Source& source = lent.emplace_back(ClipLibrary3D::Source{.file = root / asset});
        // {the name here: the file's}
        const auto pairs = [&](std::string_view key, const auto& add) {
            const auto* member = value.is_string() ? nullptr : value.find(key);
            require(!member || (member->is_object() && member->members().size() <= 256),
                    "expected an object of at most 256 names in '" + std::string(key) + "'");
            if (member)
                for (const auto& [ours, theirs] : member->members()) {
                    require(!ours.empty() && theirs.is_string() && !theirs.as_string().empty(),
                            "expected a name in '" + std::string(key) + "'");
                    add(ours, theirs.as_string());
                }
        };
        pairs("names", [&](const auto& ours, const auto& theirs) { source.names.emplace_back(ours, theirs); });
        pairs("joints", [&](const auto& ours, const auto& theirs) { source.options.joints.push_back({theirs, ours}); });
    }
    if (!lent.empty()) {
        auto library = ClipLibrary3D::load(std::move(lent));
        require(bool(library), diagnostics3d_text(library.diagnostics));
        config->library = std::move(*library);
    }
    if (const auto* machine = json.find("machine")) {
        fields(*machine, {"asset", "name"});
        const auto asset = string(*machine, "asset");
        require(!asset.empty(), "machine requires an asset");
        const auto machine_bytes = content_file_size(root / asset);
        require(machine_bytes && *machine_bytes <= 1024 * 1024, "machine missing or exceeds 1 MiB: '" + asset + "'");
        auto machine_text = read_content_text(root / asset);
        config->machine_asset = (root / asset).lexically_normal();
        require(machine_text.has_value(), "cannot read machine '" + asset + "'");
        require(machine_text->size() <= 1024 * 1024, "machine exceeds 1 MiB");
        AnimationRegistryFragment fragment;
        std::string error;
        const bool parsed_machine = parse_animation_registry_fragment(*machine_text, fragment, error);
        require(parsed_machine, "machine '" + asset + "': " + error);
        auto name = string(*machine, "name");
        if (name.empty() && fragment.state_machines.size() == 1)
            name = fragment.state_machines.begin()->first;
        require(fragment.state_machines.contains(name), "machine name '" + name + "' not found in '" + asset + "'");
        config->machine = std::make_shared<AnimationStateMachine>(std::move(fragment.state_machines.at(name)));
        config->machine_source = std::move(*machine_text);
        const auto& graph = *config->machine;
        require(!graph.states.empty() && graph.states.contains(graph.initial), "machine initial state is undefined");
        for (const auto& transition : graph.transitions) {
            require((transition.from.empty() || graph.states.contains(transition.from)) &&
                        graph.states.contains(transition.to),
                    "machine transition has undefined state");
            require(transition.mode == TransitionMode::ReplaceBase, "3D machines support replace transitions only");
            for (const auto& condition : transition.when)
                require((condition.op == CondOp::Finished || !condition.param.empty()) &&
                            std::isfinite(condition.threshold),
                        "invalid machine condition");
        }
    }
    config->once = names(json, "once");
    require(config->machine || config->once.empty(), "'once' lists states of a machine, and there is none");
    for (const auto& state : config->once)
        require(config->machine->states.contains(state), "'once' has undefined state '" + state + "'");
    if (config->machine)
        for (const auto& t : config->machine->transitions) {
            const bool ends =
                t.from.empty() ? !config->once.empty() : std::ranges::find(config->once, t.from) != config->once.end();
            require(ends || std::ranges::find(t.when, CondOp::Finished, &Condition::op) == t.when.end(),
                    "transition " + (t.from.empty() ? std::string("any") : t.from) + " -> " + t.to +
                        " waits for 'finished', but a state that repeats never does: list it in 'once'");
        }
    if (const auto* spaces = json.find("blend_spaces")) {
        require(spaces->is_object() && spaces->members().size() <= 64, "invalid/oversized blend_spaces");
        for (const auto& [state, value] : spaces->members()) {
            fields(value, {"parameter", "across", "match_speed", "ease_seconds", "entries"});
            require(!config->machine || config->machine->states.contains(state),
                    "blend space has undefined state '" + state + "'");
            Animator3D::BlendSpace space{.parameter = string(value, "parameter"), .across = string(value, "across")};
            require(!space.parameter.empty(), "blend space requires a parameter");
            // (Which clips are blended with which is looked for among all of them when there are two parameters.)
            for (const auto& entry : array(value, "entries", space.across.empty() ? 256 : 32)) {
                fields(entry, {"clip", "position", "across"});
                auto& point = space.entries.emplace_back(Animator3D::BlendEntry{string(entry, "clip")});
                require(!point.clip.empty(), "blend entry requires a clip");
                if (entry.find("position"))
                    point.position = number(entry, "position", 0, -1e6f, 1e6f);
                require(!entry.find("across") || !space.across.empty(),
                        "blend entry has a place 'across', and its blend space no such parameter");
                if (entry.find("across"))
                    point.across = number(entry, "across", 0, -1e6f, 1e6f);
            }
            require(!space.entries.empty(), "blend space requires entries");
            if (value.find("match_speed"))
                space.match_speed = boolean(value, "match_speed", false);
            space.ease_seconds = number(value, "ease_seconds", space.ease_seconds, 0, 3600);
            std::ranges::stable_sort(space.entries, {}, &Animator3D::BlendEntry::position);
            const auto place = [](const Animator3D::BlendEntry& e) {
                return std::pair{e.position.value_or(0), e.across.value_or(0)};
            };
            for (const auto& a : space.entries)
                for (const auto& b : space.entries)
                    require(&a == &b || !(a.position || a.across) || !(b.position || b.across) || place(a) != place(b),
                            "duplicate blend positions");
            config->blend_spaces.emplace(state, std::move(space));
        }
    }
    for (const auto& value : array(json, "layers", 64)) {
        fields(value, {"clip", "mask_joint", "include_root", "weight", "speed", "loop", "additive", "parameter",
                       "fade_seconds"});
        config->layers.push_back({.clip = string(value, "clip"),
                                  .mask_joint = string(value, "mask_joint"),
                                  .include_root = boolean(value, "include_root", true),
                                  .weight = number(value, "weight", 1, 0, 1),
                                  .speed = number(value, "speed", 1, -1000, 1000),
                                  .loop = boolean(value, "loop", true),
                                  .additive = boolean(value, "additive", false),
                                  .parameter = string(value, "parameter"),
                                  .fade_seconds = number(value, "fade_seconds", .2f, 0, 3600)});
        require(!config->layers.back().clip.empty(), "layer requires a clip");
    }
    for (const auto& value : array(json, "fades", 256)) {
        fields(value, {"from", "to", "seconds"});
        Animator3D::Fade fade{string(value, "from"), string(value, "to"), number(value, "seconds", .2f, 0, 3600)};
        require(!config->machine || ((fade.from.empty() || config->machine->states.contains(fade.from)) &&
                                     (fade.to.empty() || config->machine->states.contains(fade.to))),
                "fade has undefined state");
        config->fades.push_back(std::move(fade));
    }
    auto event_tracks = std::make_shared<AnimationEventTracks3D>();
    size_t marker_count = 0;
    std::unordered_set<std::string> event_clips;
    for (const auto& value : array(json, "events", 64)) {
        fields(value, {"clip", "markers", "source"});
        ClipEventTrack3D track{.clip = string(value, "clip")};
        const auto source = string(value, "source", "base");
        if (source == "action")
            track.source = MarkerSource3D::Action;
        else if (source == "both")
            track.source = MarkerSource3D::Both;
        else
            require(source == "base", "unknown event source");
        require(!track.clip.empty() && event_clips.insert(track.clip + "|" + source).second,
                "event clip/source missing or duplicated");
        for (const auto& marker : array(value, "markers", 256)) {
            fields(marker, {"phase", "channel", "name", "value"});
            AnimationMarker3D key{.phase = number(marker, "phase", -1, 0, 1),
                                  .event = {.channel = string(marker, "channel"),
                                            .name = string(marker, "name"),
                                            .value = string(marker, "value")}};
            require(marker.find("phase") && key.phase >= 0 && key.phase < 1, "event phase must be in [0,1)");
            require(!key.event.channel.empty() && !key.event.name.empty(), "event requires channel and name");
            require(key.event.channel.size() <= 95 && key.event.name.size() <= 95 && key.event.value.size() <= 255,
                    "event string exceeds limit");
            require(++marker_count <= 256, "animator exceeds 256 markers");
            track.markers.push_back(std::move(key));
        }
        std::stable_sort(track.markers.begin(), track.markers.end(),
                         [](const auto& a, const auto& b) { return a.phase < b.phase; });
        event_tracks->push_back(std::move(track));
    }
    if (const auto* feet = json.find("footsteps")) {
        fields(*feet, {"channel", "name"});
        ClipEventTrack3D track;
        track.footsteps = true;
        const auto channel = string(*feet, "channel"), name = string(*feet, "name");
        require(!channel.empty() && !name.empty() && channel.size() <= 95 && name.size() <= 95,
                "footsteps require a channel and a name of at most 95 characters");
        for (const std::string_view side : {"left", "right"})
            track.markers.push_back({.event = {.channel = channel, .name = name, .value = std::string(side)}});
        event_tracks->push_back(std::move(track));
    }
    if (!event_tracks->empty())
        config->events = std::move(event_tracks);
    auto actions = std::make_shared<CharacterActions3D>();
    std::unordered_set<std::string> action_names;
    for (const auto& value : array(json, "actions", 32)) {
        fields(value, {"name", "clip", "mask_joint", "include_root", "speed", "weight", "fade_in", "fade_out",
                       "additive", "base_events", "slot"});
        CharacterAction3D action{
            .name = string(value, "name"), .clip = string(value, "clip"), .mask_joint = string(value, "mask_joint")};
        require(!action.name.empty() && action.name.size() <= 95 && action_names.insert(action.name).second,
                "action name missing, oversized or duplicated");
        require(!action.clip.empty() && action.clip.size() <= 95 && action.mask_joint.size() <= 95,
                "action clip/joint missing or oversized");
        auto& o = action.playback;
        o.speed = number(value, "speed", 1, .001f, 1000);
        o.weight = number(value, "weight", 1, .001f, 1);
        o.fade_in = number(value, "fade_in", .08f, 0, 3600);
        o.fade_out = number(value, "fade_out", .08f, 0, 3600);
        o.include_root = boolean(value, "include_root", true);
        o.additive = boolean(value, "additive", false);
        o.base_events = boolean(value, "base_events", true);
        const f32 slot = number(value, "slot", 0, 0, f32(ActionPlayback3D::slots - 1));
        require(slot == std::floor(slot), "action slot must be a whole number");
        o.slot = u32(slot);
        actions->push_back(std::move(action));
    }
    if (!actions->empty())
        config->actions = std::move(actions);
    std::unordered_set<std::string> constraints;
    for (const auto& value : array(json, "ik", 64)) {
        fields(value,
               {"name", "kind", "joints", "weight", "fade_seconds", "pole", "max_stretch", "foot_heights", "toe_joints",
                "toe_heights", "foot_smooth_seconds", "toe_max_tilt_degrees",
                // two_bone, and the knees of a foot_placer
                "hinge_axis", "min_bend_degrees", "max_bend_degrees", "max_twist_degrees",
                "bend_swing_degrees_per_second",
                // foot_placer
                "max_pelvis_drop", "max_pelvis_raise", "lock_feet", "lock_height", "lock_release_height",
                "lock_release_distance", "lock_release_degrees", "lock_replant_seconds", "step_seconds", "step_height",
                // look_at
                "look_links", "aim_axis", "up_axis", "eye_offset", "look_smooth_seconds", "look_max_speed_degrees",
                "look_release_degrees"});
        IKConstraint3D ik;
        ik.name = string(value, "name");
        require(!ik.name.empty() && constraints.insert(ik.name).second, "IK name missing or duplicated");
        const auto kind = string(value, "kind");
        if (kind == "two_bone")
            ik.kind = IKKind3D::TwoBone;
        else if (kind == "foot_placer")
            ik.kind = IKKind3D::FootPlacer;
        else if (kind == "fabrik")
            ik.kind = IKKind3D::Fabrik;
        else if (kind == "look_at")
            ik.kind = IKKind3D::LookAt;
        else
            require(false, "unknown IK kind '" + kind + "'");
        ik.joints = names(value, "joints");
        if (ik.kind == IKKind3D::FootPlacer && !value.find("joints"))
            for (const auto part :
                 {HumanJoint3D::Hips, HumanJoint3D::LeftUpperLeg, HumanJoint3D::LeftLowerLeg, HumanJoint3D::LeftFoot,
                  HumanJoint3D::RightUpperLeg, HumanJoint3D::RightLowerLeg, HumanJoint3D::RightFoot})
                ik.joints.emplace_back(human_joint_name(part));
        require((ik.kind == IKKind3D::TwoBone && ik.joints.size() == 3) ||
                    (ik.kind == IKKind3D::FootPlacer && ik.joints.size() >= 4 && (ik.joints.size() - 1) % 3 == 0) ||
                    (ik.kind == IKKind3D::Fabrik && ik.joints.size() >= 2) ||
                    (ik.kind == IKKind3D::LookAt && !ik.joints.empty()),
                "invalid IK chain size");
        ik.weight = number(value, "weight", 1, 0, 1);
        ik.fade_seconds = number(value, "fade_seconds", 0, 0, 3600);
        ik.two_bone.max_stretch = number(value, "max_stretch", 1, 1, 10);
        if (value.find("pole")) {
            ik.pole = IKConstraint3D::Pole::ModelDirection;
            ik.pole_vector = vector(value, "pole", {});
        }
        ik.toe_joints = names(value, "toe_joints");
        const auto heights = [&](std::string_view key, std::vector<f32>& out) {
            for (const auto& height : array(value, key, 256)) {
                require(height.is_number() && std::isfinite(height.as_number()) && height.as_number() >= 0 &&
                            height.as_number() <= 10,
                        "invalid IK height");
                out.push_back(f32(height.as_number()));
            }
        };
        heights("foot_heights", ik.foot_heights);
        heights("toe_heights", ik.toe_heights);
        ik.foot.smooth_seconds = number(value, "foot_smooth_seconds", ik.foot.smooth_seconds, 0, 3600);
        ik.foot.toe_max_tilt_degrees = number(value, "toe_max_tilt_degrees", ik.foot.toe_max_tilt_degrees, 0, 180);
        const auto only_for = [&](bool applies, std::initializer_list<std::string_view> options) {
            for (const auto option : options)
                require(applies || !value.find(option),
                        "'" + std::string(option) + "' does nothing for IK kind '" + kind + "'");
        };
        only_for(ik.kind == IKKind3D::TwoBone || ik.kind == IKKind3D::FootPlacer,
                 {"hinge_axis", "min_bend_degrees", "max_bend_degrees", "max_twist_degrees",
                  "bend_swing_degrees_per_second"});
        auto& bones = ik.two_bone;
        bones.hinge = value.find("hinge_axis") != nullptr;
        bones.hinge_axis = axis(value, "hinge_axis", bones.hinge_axis);
        bones.min_bend_degrees = number(value, "min_bend_degrees", bones.min_bend_degrees, 0, 180);
        bones.max_bend_degrees = number(value, "max_bend_degrees", bones.max_bend_degrees, 0, 180);
        require(bones.min_bend_degrees <= bones.max_bend_degrees, "'min_bend_degrees' exceeds 'max_bend_degrees'");
        bones.max_twist_degrees = number(value, "max_twist_degrees", bones.max_twist_degrees, 0, 180);
        bones.bend_swing_degrees_per_second =
            number(value, "bend_swing_degrees_per_second", bones.bend_swing_degrees_per_second, 0, 1e6f);
        only_for(ik.kind == IKKind3D::FootPlacer,
                 {"max_pelvis_drop", "max_pelvis_raise", "lock_feet", "lock_height", "lock_release_height",
                  "lock_release_distance", "lock_release_degrees", "lock_replant_seconds", "step_seconds",
                  "step_height"});
        auto& foot = ik.foot;
        foot.max_pelvis_drop = number(value, "max_pelvis_drop", foot.max_pelvis_drop, 0, 10);
        foot.max_pelvis_raise = number(value, "max_pelvis_raise", foot.max_pelvis_raise, 0, 10);
        foot.lock_feet = boolean(value, "lock_feet", foot.lock_feet);
        foot.lock_height = number(value, "lock_height", foot.lock_height, 0, 10);
        foot.lock_release_height = number(value, "lock_release_height", foot.lock_release_height, 0, 10);
        require(foot.lock_height <= foot.lock_release_height, "'lock_height' exceeds 'lock_release_height'");
        foot.lock_release_distance = number(value, "lock_release_distance", foot.lock_release_distance, 0, 10);
        foot.lock_release_degrees = number(value, "lock_release_degrees", foot.lock_release_degrees, 0, 180);
        foot.lock_replant_seconds = number(value, "lock_replant_seconds", foot.lock_replant_seconds, 0, 3600);
        foot.step_seconds = number(value, "step_seconds", foot.step_seconds, 0, 3600);
        foot.step_height = number(value, "step_height", foot.step_height, 0, 10);
        only_for(ik.kind == IKKind3D::LookAt, {"look_links", "aim_axis", "up_axis", "eye_offset", "look_smooth_seconds",
                                               "look_max_speed_degrees", "look_release_degrees"});
        auto& look = ik.look_at;
        look.aim_axis = axis(value, "aim_axis", look.aim_axis);
        look.up_axis = axis(value, "up_axis", look.up_axis);
        look.eye_offset = vector(value, "eye_offset", look.eye_offset);
        look.smooth_seconds = number(value, "look_smooth_seconds", look.smooth_seconds, 0, 3600);
        look.max_speed_degrees = number(value, "look_max_speed_degrees", look.max_speed_degrees, 0, 1e6f);
        look.release_degrees = number(value, "look_release_degrees", look.release_degrees, 0, 180);
        for (const auto& item : array(value, "look_links", 256)) {
            fields(item, {"weight", "max_yaw_degrees", "max_pitch_up_degrees", "max_pitch_down_degrees"});
            LookAtJoint3D link;
            link.weight = number(item, "weight", link.weight, 0, 1e6f);
            link.max_yaw_degrees = number(item, "max_yaw_degrees", link.max_yaw_degrees, 0, 180);
            link.max_pitch_up_degrees = number(item, "max_pitch_up_degrees", link.max_pitch_up_degrees, 0, 180);
            link.max_pitch_down_degrees = number(item, "max_pitch_down_degrees", link.max_pitch_down_degrees, 0, 180);
            ik.look_links.push_back(link);
        }
        require(ik.look_links.empty() || ik.look_links.size() == ik.joints.size(),
                "'look_links' needs one entry for each of 'joints'");
        config->ik.push_back(std::move(ik));
    }
    if (const auto* value = json.find("lean")) {
        fields(*value, {"amount", "max_degrees", "seconds", "level_head"});
        auto& lean = config->lean.emplace();
        lean.amount = number(*value, "amount", lean.amount, 0, 10);
        lean.max_degrees = number(*value, "max_degrees", lean.max_degrees, 0, 60);
        lean.seconds = number(*value, "seconds", lean.seconds, 0, 3600);
        lean.level_head = number(*value, "level_head", lean.level_head, 0, 1);
    }
    for (const auto& value : array(json, "springs", 32)) {
        fields(value, {"joints", "frequency", "damping", "drag", "gravity", "max_degrees", "radius", "colliders"});
        SpringJoints3D springs{.joints = names(value, "joints")};
        require(!springs.joints.empty(), "'springs' need the joints that swing");
        springs.frequency = number(value, "frequency", springs.frequency, .01f, 100);
        springs.damping = number(value, "damping", springs.damping, 0, 1);
        springs.drag = number(value, "drag", springs.drag, 0, 1);
        springs.gravity = number(value, "gravity", springs.gravity, -100, 100);
        springs.max_degrees = number(value, "max_degrees", springs.max_degrees, 0, 179);
        springs.radius = number(value, "radius", springs.radius, 0, 1000);
        for (const auto& item : array(value, "colliders", 32)) {
            fields(item, {"joint", "to", "offset", "radius"});
            SpringCollider3D ball{.joint = string(item, "joint"), .to = string(item, "to")};
            require(!ball.joint.empty(), "a spring's collider needs a joint");
            ball.offset = vector(item, "offset", {});
            ball.radius = number(item, "radius", ball.radius, 0, 1000);
            springs.colliders.push_back(std::move(ball));
        }
        config->springs.push_back(std::move(springs));
    }
    return config;
}

void validate_model(const AnimatorConfiguration3D& config, const Model3D& model) {
    const auto find = [&](const std::string& name, std::string* why) {
        const AnimClip3D* own = model.find_clip(name);
        return own || !config.library || model.skeletons.empty() ? own
                                                                 : config.library->find(name, model.skeletons[0], why);
    };
    const auto clip = [&](const std::string& name) {
        std::string why;
        if (name.empty() || find(name, &why))
            return;
        auto known = config.library ? config.library->names() : std::vector<std::string>{};
        for (const AnimClip3D& own : model.clips)
            known.push_back(own.name);
        std::string message = "missing model clip '" + name + "'";
        if (std::ranges::find(known, name) != known.end()) {
            message += ": " + why; // a file has it, for a skeleton it can't be fitted from
        } else {
            for (std::size_t i = 0; i < known.size() && i < 64; ++i)
                message += (i ? ", " : "; there are ") + known[i];
        }
        require(false, message);
    };
    bool walks = false; // one of the clips that footsteps are given for
    const auto base = [&](const std::string& name) {
        clip(name);
        const AnimClip3D* found = name.empty() ? nullptr : find(name, nullptr);
        walks = walks || (found && found->gait);
        return found;
    };
    if (config.machine)
        for (const auto& [state, name] : config.machine->states)
            if (!config.blend_spaces.contains(state))
                base(name);
    for (const auto& [state, space] : config.blend_spaces) {
        std::vector<std::pair<std::pair<f32, f32>, std::string>> points;
        for (const auto& entry : space.entries) {
            const BlendPoint3D point = blend_point3d(space, entry, base(entry.clip));
            points.push_back({{point.position, point.across}, entry.clip});
        }
        std::ranges::sort(points);
        for (std::size_t i = 1; i < points.size(); ++i)
            require(points[i - 1].first != points[i].first,
                    "'" + points[i - 1].second + "' and '" + points[i].second + "' are both at " +
                        std::to_string(points[i].first.first) +
                        (space.across.empty() ? "" : ", " + std::to_string(points[i].first.second)) +
                        " in blend space '" + state +
                        "': a clip without a position is at the speed of its steps, 0 when it has none that kin can "
                        "tell. Give them positions");
    }
    const auto joint = [&](const std::string& name) {
        require(name.empty() || (!model.skeletons.empty() && find_joint(model.skeletons[0], name) >= 0),
                "missing model joint '" + name + "'");
    };
    if (config.events)
        for (const auto& track : *config.events) {
            clip(track.clip);
            require(!track.footsteps || walks || !config.machine,
                    "'footsteps' has none to give: kin finds no steps in the clips of the machine's states");
        }
    if (config.actions)
        for (const auto& action : *config.actions) {
            clip(action.clip);
            joint(action.mask_joint);
            require(find(action.clip, nullptr)->duration > 0, "action clip has no duration");
        }
    for (const auto& layer : config.layers) {
        clip(layer.clip);
        joint(layer.mask_joint);
    }
    for (const auto& ik : config.ik) {
        for (const auto& name : ik.joints)
            joint(name);
        for (const auto& name : ik.toe_joints)
            joint(name);
    }
    for (const auto& springs : config.springs) {
        for (const auto& name : springs.joints)
            joint(name);
        for (const auto& ball : springs.colliders) {
            joint(ball.joint);
            joint(ball.to);
        }
    }
}

} // namespace

static std::vector<std::string> resolve_animator3d_assets_impl(EcsWorld& world,
                                                               const std::filesystem::path& content_root,
                                                               std::span<const EcsId> selected) {
    std::vector<EcsEntity> entities;
    if (selected.empty())
        world.each([&](flecs::entity entity, const AnimatorAsset3D&) { entities.emplace_back(entity); });
    else
        for (auto id : selected)
            if (auto e = world.entity_by_id(id); e && e.has<AnimatorAsset3D>())
                entities.push_back(e);
    std::ranges::sort(entities, {}, &EcsEntity::id);
    std::unordered_map<std::string, std::shared_ptr<const AnimatorConfiguration3D>> loaded;
    std::vector<std::string> errors;
    for (auto entity : entities) {
        const auto asset = entity.get<AnimatorAsset3D>()->asset.id;
        if (asset.empty())
            continue;
        try {
            const auto path = (content_root / asset).lexically_normal();
            auto& config = loaded[path.string()];
            if (!config)
                config = load(path, content_root);
            if (const auto* skin = entity.get<SkinnedMeshRenderer3D>(); skin && skin->model)
                validate_model(*config, *skin->model);
            const auto previous = entity.get<AnimatorAsset3D>()->configuration;
            if (previous && previous->source == config->source && previous->machine_source == config->machine_source &&
                previous->library == config->library) {
                config = previous;
                continue;
            }
            Animator3D animator;
            if (const auto* old = entity.get<Animator3D>())
                animator = *old;
            animator.library = config->library;
            animator.machine = config->machine;
            animator.blend_spaces = config->blend_spaces;
            animator.layers = config->layers;
            animator.fades = config->fades;
            animator.once = config->once;
            animator.event_tracks = config->events;
            animator.events.clear();
            animator.actions = config->actions;
            auto constraints = config->ik;
            for (auto& constraint : constraints)
                for (const auto& old : animator.ik_constraints)
                    if (constraint.name == old.name)
                        constraint.ground = old.ground;
            animator.ik_constraints = std::move(constraints);
            animator.springs = config->springs;
            animator.lean = config->lean;
            animator.player = AnimationPlayer3D{};
            animator.bound = nullptr;
            animator.applied.clear();
            animator.applied_layers.clear();
            animator.ik_pose = {};
            animator.ik_world.clear();
            animator.pose_override = {};
            animator.state.clear();
            entity.set(static_cast<const Animator3D&>(animator));
            entity.get_mut<AnimatorAsset3D>()->configuration = config;
        } catch (const std::exception& error) {
            errors.push_back("AnimatorAsset3D entity '" + entity.name() + "' (" + std::to_string(entity.id()) +
                             ") asset '" + asset + "': " + error.what());
        }
    }
    return errors;
}
Status3D resolve_animator3d_assets(EcsWorld& world, const std::filesystem::path& content_root,
                                   std::span<const EcsId> selected) {
    auto diagnostics = resolve_animator3d_assets_impl(world, content_root, selected);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}

namespace {

// A world's animation files as its Animators were given them (by path: the text read, and what it made), and the
// fields their tracks can set: kept on the world, as Animators point at them.
struct AnimatorFiles3D {
    struct File {
        std::string text;
        std::shared_ptr<AnimationAssetLibrary> library;
    };
    std::unordered_map<std::string, File> files;
    std::shared_ptr<PropertyRegistry> properties;
    std::size_t described = 0; // the world's described components, when they were made
};

} // namespace

Status3D resolve_animators3d(EcsWorld& world, const std::filesystem::path& content_root,
                             std::span<const EcsId> selected) {
    std::vector<EcsEntity> entities;
    if (selected.empty())
        world.each([&](flecs::entity entity, const Animator&) { entities.emplace_back(entity); });
    else
        for (auto id : selected)
            if (auto e = world.entity_by_id(id); e && e.has<Animator>())
                entities.push_back(e);
    std::vector<std::string> errors;
    if (entities.empty())
        return status3d(true, std::move(errors));
    std::ranges::sort(entities, {}, &EcsEntity::id);
    flecs::world& raw = world.raw();
    if (!raw.has<AnimatorFiles3D>())
        raw.set<AnimatorFiles3D>({});
    auto& kept = *raw.get_mut<AnimatorFiles3D>();
    const std::size_t described = world.components().descriptor_count();
    if (!kept.properties || kept.described != described) {
        kept.properties = std::make_shared<PropertyRegistry>();
        register_described_properties(*kept.properties, world);
        kept.described = described;
    }
    // Made outside the walk below: set on an entity, an Animator moves to another table.
    const std::shared_ptr<PropertyRegistry> properties = kept.properties;
    std::unordered_map<std::string, std::shared_ptr<AnimationAssetLibrary>> read; // this time, by path
    for (auto entity : entities) {
        const std::string asset = entity.get<Animator>()->asset.id;
        std::shared_ptr<AnimationAssetLibrary> library;
        if (!asset.empty()) {
            const auto path = (content_root / asset).lexically_normal();
            const std::string key = path.generic_string();
            if (const auto found = read.find(key); found != read.end()) {
                library = found->second;
            } else {
                try {
                    const std::optional<std::string> text = read_content_text(path);
                    if (!text)
                        throw std::runtime_error("can't be read");
                    auto& file = kept.files[key];
                    if (!file.library || file.text != *text) {
                        AnimationRegistryFragment fragment;
                        std::string error;
                        if (!parse_animation_registry_fragment(*text, fragment, error))
                            throw std::runtime_error(error);
                        fragment.source_path = path;
                        auto made = std::make_shared<AnimationAssetLibrary>();
                        made->merge(fragment);
                        file = {*text, std::move(made)};
                    }
                    library = file.library;
                } catch (const std::exception& error) {
                    errors.push_back("Animator entity '" + entity.name() + "' (" + std::to_string(entity.id()) +
                                     ") asset '" + asset + "': " + error.what());
                    const auto found = kept.files.find(key);
                    library = found != kept.files.end() ? found->second.library : nullptr;
                }
                read[key] = library;
            }
        }
        const Animator& now = *entity.get<Animator>();
        if (now.library == library && now.properties == properties.get())
            continue;
        Animator& animator = *entity.get_mut<Animator>(); // one from a prefab gets its own copy first
        animator.library = std::move(library);
        animator.properties = properties.get();
    }
    return status3d(errors.empty(), std::move(errors));
}

} // namespace kin
