#pragma once

// Skeletal animation for kin's experimental 3D (docs/3d_plan.md, P1a): clips of keyframed joints (glTF's step, linear
// and cubic-spline interpolation), sampling a clip into a Pose3D, blending, additive clips, masks, root motion, and a
// small player with transitions and layers. Plain data and maths on the CPU. Not kin/anim (the engine's general
// animation of registered properties, whose state machines can choose the clips and weights fed to this).
//
//     kin::AnimationPlayer3D player{&skeleton};
//     player.play(&walk);
//     player.transition_to(&run, 0.25f);
//     player.update(dt);
//     player.joint_matrices(matrices);
//     scene.draw_skinned(mesh, matrices, transform);

#include <array>
#include <kin/anim/event.hpp>
#include <kin/core/math3d.hpp>
#include <kin/core/types.hpp>
#include <kin/render3d/skeleton3d.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace kin {

// How a track runs between its keyframes (glTF's sampler interpolation).
enum class Interpolation3D : u8 {
    Step,        // the value of the key before
    Linear,      // lerp (slerp for rotations)
    CubicSpline, // a Hermite spline; each key has an in-tangent, a value and an out-tangent (glTF's cubic spline)
};

// A joint property over time. `times` rise; there is a value for each (for a cubic spline, three: in-tangent, value and
// out-tangent, in that order). No keys: the property is not animated, and the joint keeps its rest value.
template <typename T> struct Track3D {
    Interpolation3D interpolation = Interpolation3D::Linear;
    std::vector<f32> times;
    std::vector<T> values;

    bool empty() const { return times.empty(); }
    // Whether times and values agree in number (values = times, or three times that for a cubic spline).
    bool valid() const {
        return values.size() == times.size() * (interpolation == Interpolation3D::CubicSpline ? 3u : 1u);
    }
};

// One joint's tracks.
struct JointChannels3D {
    Track3D<Vec3f> translation;
    Track3D<Quatf> rotation;
    Track3D<Vec3f> scale;
};

// glTF's morph target weights over time (an animation channel of a node's "weights"): the weights of the parts
// (Model3D::parts) made from that node's mesh, `targets` of them a key. Applied with apply_clip_morphs (model3d.hpp)
// or sampled with sample_morph_channel and given to Renderer3D::set_morph_weights.
struct MorphChannel3D {
    std::vector<u32> parts;
    u32 targets = 0;
    Interpolation3D interpolation = Interpolation3D::Linear;
    std::vector<f32> times;
    // `targets` a key; for a cubic spline three times that (in-tangents, values, out-tangents, each `targets` long).
    std::vector<f32> values;

    bool valid() const {
        return targets > 0 &&
               values.size() == times.size() * targets * (interpolation == Interpolation3D::CubicSpline ? 3u : 1u);
    }
};

// How a clip that repeats walks: which way and how fast its feet carry the character, and when each is on the ground.
// Told from how the feet move (measure_gait in kin/render3d/retarget3d.hpp).
struct ClipGait3D {
    // A foot on the ground, from one phase of the clip to another (through the clip's end when `up` is before `down`).
    struct Step {
        u32 foot = 0; // 0 left, 1 right
        f32 down = 0.0f, up = 0.0f;
    };
    // Over the ground as the clip is made, in the model's space: a planted foot stays put at it.
    Vec3f velocity{};
    // The same as the body sees it: the way it faces (below 0: backwards), and to its right.
    f32 ahead = 0.0f, across = 0.0f;
    // How often each foot comes down in the clip; 0: it does not walk (it stands, jumps, waves).
    u32 strides = 0;
    std::vector<Step> steps; // by when they come down
    // How far the clip carries the body itself from its start to its end, in the model's space (a root joint's or the
    // hips' travel); none for one that walks on the spot.
    Vec3f travel{};
    // The joints of the left leg and the right one: hip, knee and ankle.
    std::array<std::array<i32, 3>, 2> legs{{{-1, -1, -1}, {-1, -1, -1}}};

    f32 speed() const { return length(velocity); }
    explicit operator bool() const { return strides > 0; }
};

// A keyframed animation of one skeleton's joints.
struct AnimClip3D {
    std::string name;
    f32 duration = 0.0f; // seconds: the last key of any track (the loader sets it)
    // Which of the model's skeletons (Model3D::skeletons) the clip animates.
    u32 skeleton = 0;
    // By joint index; shorter than the skeleton's joints is allowed (the rest are not animated).
    std::vector<JointChannels3D> channels;
    // And the morph target weights the same animation moves (glTF's "weights" channels), on the same timeline. A file's
    // animation that moves only weights is a clip with no joint channels.
    std::vector<MorphChannel3D> morphs;
    // Its steps. Files' clips of human rigs come with it, and retarget_clip's; for one made or changed by code, set it.
    ClipGait3D gait;

    // The duration from the keys (the latest time of any track).
    f32 key_duration() const;
};

// What a foot does next by the clips that play (AnimationPlayer3D::foot_step): what it takes to put it down on ground
// that is not the flat floor they were made on (plan_foot_placement in kin/render3d/ik3d.hpp).
struct FootStep3D {
    bool down = true; // it is on the ground
    // Until it leaves the ground, or for one in the air until it comes down. A foot that is stood on stays.
    f32 seconds = std::numeric_limits<f32>::infinity();
    // For one in the air: where it comes down in the model's space, with the body going on the spot.
    Vec3f place{};
};

// A speed without its bumps: a character's capsule stops at each stair and catches up, and its steps should not.
// Changes that undo each other are bumps. That of a character that starts, stops or turns shows at once, or a little
// later where it bumps along.
struct SteadySpeed3D {
    Vec3f now{};
    Vec3f mean{};            // of late
    Vec3f last{}, changed{}; // what it was given last, and by how much that has changed of late
    f32 bumped = 0.0f;       // the same, back and forth
    Vec3f ahead{};           // how far one that goes steadily has got ahead
    void follow(Vec3f speed, f32 dt);
};

// Bounded action slots. Tokens identify a playback, never an entity/world;
// retain the owning entity's checked handle separately. Only the latest token's
// result in each slot is retained; older tokens report Superseded. No queue or history.
struct ActionToken3D {
    u64 value = 0;
    explicit operator bool() const { return value != 0; }
    friend bool operator==(ActionToken3D, ActionToken3D) = default;
};
enum class ActionStatus3D : u8 { None, Playing, Finishing, Completed, Cancelled, Superseded };
enum class ActionStart3D : u8 { IfIdle, Replace };
struct ActionPlayback3D {
    f32 speed = 1, weight = 1, fade_in = .08f, fade_out = .08f;
    i32 mask_joint = -1; // -1: all joints; otherwise subtree in this skeleton
    bool include_root = true, additive = false, base_events = true;
    // Actions in different slots play at the same time (a reload, a flinch), a higher one over a lower one.
    u32 slot = 0;
    static constexpr u32 slots = 4;
};
enum class MarkerSource3D : u8 { Base, Action, Both };

// Shared marker data, separate from immutable imported clips. Phases are [0,1),
// independent of clip duration. Only the incoming base (dominant blend clip,
// upper clip wins a 50/50 tie) emits; outgoing fades and pose layers stay silent.
struct AnimationMarker3D {
    f32 phase = 0;
    AnimationEvent event;
};
struct ClipEventTrack3D {
    std::string clip;
    std::vector<AnimationMarker3D> markers;
    MarkerSource3D source = MarkerSource3D::Base;
    // Instead of at their phases, the markers are given as feet come down (AnimClip3D::gait): the first by the left
    // foot, the second by the right. For every clip that walks, when `clip` is empty.
    bool footsteps = false;
};
using AnimationEventTracks3D = std::vector<ClipEventTrack3D>;

// Replaced on each update, never accumulated. References borrow the track data;
// keep it alive until consumption. Earliest 16 crossings in playback order win.
// dropped saturates at UINT32_MAX, including huge multi-loop steps.
struct AnimationEventBatch3D {
    static constexpr size_t capacity = 16;
    std::array<const AnimationEvent*, capacity> entries{};
    std::array<ActionToken3D, capacity> actions{}; // zero: base, else owning playback
    u32 count = 0, dropped = 0;
    std::span<const AnimationEvent* const> events() const { return {entries.data(), count}; }
    void clear() {
        count = dropped = 0;
        _owner.reset();
    }

private:
    // ECS batches retain only their small marker table, never the model/world.
    // Standalone update() still borrows the caller's tracks.
    std::shared_ptr<const AnimationEventTracks3D> _owner;
    friend class WorldRenderState3D;
};

// A track's value at `time`, as glTF's spec has it: before the first key the first value, after the last the last;
// between two keys by the interpolation. Rotations are normalised. `fallback` when the track is empty.
Vec3f sample_track(const Track3D<Vec3f>& track, f32 time, Vec3f fallback);
// The weights of `channel` at `time` (held at its first and last keys outside them), into `out` (resized to
// channel.targets; all 0 for an invalid channel). Cubic-spline results are not clamped.
void sample_morph_channel(const MorphChannel3D& channel, f32 time, std::vector<f32>& out);
Quatf sample_track(const Track3D<Quatf>& track, f32 time, Quatf fallback);

// The time to sample a clip at for a player's `time`: wrapped into [0, duration) when `loop` (always 0 for a clip with
// no duration), else held in [0, duration].
f32 clip_time(const AnimClip3D& clip, f32 time, bool loop);

// `clip` at `time` into `out` (sized to the skeleton): animated properties from the keys, the rest from the rest pose.
void sample_clip(const AnimClip3D& clip, const Skeleton3D& skeleton, f32 time, bool loop, Pose3D& out);

// --- combining poses ------------------------------------------------------------------------------------------------

// Between `a` (weight 0) and `b` (weight 1): translations and scales lerped, rotations slerped the short way.
Pose3D blend_poses(const Pose3D& a, const Pose3D& b, f32 weight);
// The same into `out`, which may be `a` or `b`: no allocation once `out` has the room (the player blends every frame).
void blend_poses(const Pose3D& a, const Pose3D& b, f32 weight, Pose3D& out);
// Normalised lerp of rotations: cheaper than slerp, the same path to within rounding for small angles.
Quatf nlerp(Quatf a, Quatf b, f32 t);
// `base` moved toward `layer` joint by joint, each by `mask` times `weight` (mask empty: all 1).
void blend_masked(Pose3D& base, const Pose3D& layer, const PoseMask3D& mask, f32 weight);
// `base` plus what `additive` changes from `reference` (an additive clip's first frame, usually: sample it at time 0),
// scaled by `weight` and `mask`: translations add the difference, rotations are turned by the one from `reference` to
// `additive` (its fraction of it by weight), scales add the difference.
void apply_additive(Pose3D& base, const Pose3D& additive, const Pose3D& reference, const PoseMask3D& mask, f32 weight);

// --- root motion ----------------------------------------------------------------------------------------------------

// Which parts of the root joint's motion a clip carries as motion of the character instead of a movement of the joint.
struct RootMotionAxes3D {
    bool x = true, y = false, z = true; // translation (the root's parent space, Y up: a walk moves in x and z)
    bool rotation = false;              // its rotation (a turn)
};

struct RootMotion3D {
    Vec3f translation{};
    Quatf rotation{};
};

// How far the root joint moved between `from` and `to` seconds of `clip`, in the chosen axes, in the root's parent
// space. With `loop`, a step that crosses the clip's end is taken as having wrapped once: forward (`to` after `from`)
// the end's motion from `from` plus the start's to `to`, backward (a negative speed) the start's from `from` plus the
// end's to `to`; times beyond the duration wrap.
RootMotion3D extract_root_motion(const AnimClip3D& clip, const Skeleton3D& skeleton, f32 from, f32 to, bool loop,
                                 const RootMotionAxes3D& axes = {});
// `pose` with the root's motion removed: the chosen axes of its translation put back to the rest pose's (and its
// rotation to the rest rotation), so that the character moves by the extracted motion and not by the root joint.
void remove_root_motion(Pose3D& pose, const Skeleton3D& skeleton, const RootMotionAxes3D& axes = {});

// --- the player
// -------------------------------------------------------------------------------------------------------

// A point of a blend (a walk at speed 1, a run at speed 4): `clip` plays when the blend's parameter is at `position`,
// and between two neighbouring points their two clips are blended by how far the parameter is between them. A walk that
// is at the speed its feet go (AnimClip3D::gait) does not slide there. A blend can have a second parameter: walks ahead
// by `position` and to the right by `across`, and between them the three around the parameters.
struct BlendPoint3D {
    const AnimClip3D* clip = nullptr;
    f32 position = 0.0f, across = 0.0f;
};

// How a blend plays.
struct BlendPlayback3D {
    f32 parameter = 0.0f, across = 0.0f;
    bool loop = true;
    f32 phase = 0.0f; // where it starts: see AnimationPlayer3D::in_step
    // The parameters are the character's speed over the ground, and the clips play at the pace that keeps their feet
    // from sliding: faster past the last point, and with shorter and slower steps between a clip that stands and one
    // that walks, the standing one going on at its own pace.
    bool match_speed = false;
    // How far the picture is behind the parameters, which jump when a character stops, or bumps into a stair: it eases
    // to where they are. (The pace of match_speed goes by what they are now.)
    f32 ease_seconds = 0.0f;
};

// A small animation player: a base layer with a clip and a transition to the next, and layers above it. Pointers to the
// skeleton and clips are not owned: they must outlive the player (a Model3D's, usually; its vectors do not move unless
// the Model3D is copied or changed).
class AnimationPlayer3D {
public:
    // The member defaults already describe an unbound player. Registering an optional
    // Animator3D query with Flecs should not link playback just to construct one.
    AnimationPlayer3D() = default;
    explicit AnimationPlayer3D(const Skeleton3D* skeleton);

    void set_skeleton(const Skeleton3D* skeleton);
    const Skeleton3D* skeleton() const { return _skeleton; }
    // Set after binding the skeleton, before playback. Missing tracks use the mesh's initial weights
    // (zero by default). Animator3D supplies them automatically. Rebinding clears them.
    void set_morph_rest(u32 part, std::span<const f32> weights);

    // --- the base layer
    // Starts `clip` at `time` at once (no fade), replacing what played.
    void play(const AnimClip3D* clip, bool loop = true, f32 time = 0.0f);
    // Switches to `clip` at once and lets what the old picture differed by, and how fast it was moving, die away over
    // `seconds` (inertialization). Only the new clip plays, so its feet keep their own steps, and nothing is held
    // still: a transition begun in the middle of another carries on from the picture and the speed of that moment. This
    // is what Animator3D uses. Zero seconds: play().
    void transition_to(const AnimClip3D* clip, f32 seconds, bool loop = true, f32 time = 0.0f);
    // Fades to `clip` over `seconds`, both playing and mixed by a linear weight (a fade begun in the middle of another
    // fades from the picture of the last update, held still, so a quick sequence of fades does not jump). For a long,
    // even mix of two clips; transition_to() is the better change of clip. Zero seconds: play().
    void crossfade_to(const AnimClip3D* clip, f32 seconds, bool loop = true, f32 time = 0.0f);
    // A blend as the base: the clips of `points` (sorted by position here; a null clip is dropped) either side of its
    // parameter, held at the first and last. With two parameters, the three clips around them; outside all the points
    // the nearest ones the same way from the middle (0, 0). Their phases are kept together: the base's time() is then a
    // phase from 0 to 1, advanced by speed / (the blended duration), so a walk and a run step in time whatever their
    // lengths; and with the same foot, whichever each of them starts with (AnimClip3D::gait: the phase is that of the
    // first one that walks).
    void play_blend(std::span<const BlendPoint3D> points, const BlendPlayback3D& playback);
    void play_blend(std::span<const BlendPoint3D> points, f32 parameter, bool loop = true, f32 phase = 0.0f) {
        play_blend(points, BlendPlayback3D{.parameter = parameter, .loop = loop, .phase = phase});
    }
    // The same from what plays now (a clip, a blend, a fade or a transition in progress), as transition_to and
    // crossfade_to are.
    void transition_to_blend(std::span<const BlendPoint3D> points, const BlendPlayback3D& playback, f32 seconds);
    void transition_to_blend(std::span<const BlendPoint3D> points, f32 parameter, f32 seconds, bool loop = true,
                             f32 phase = 0.0f) {
        transition_to_blend(points, BlendPlayback3D{.parameter = parameter, .loop = loop, .phase = phase}, seconds);
    }
    void crossfade_to_blend(std::span<const BlendPoint3D> points, f32 parameter, f32 seconds, bool loop = true,
                            f32 phase = 0.0f);
    // Where to start a clip (its time) or a blend (its phase) for it to go on with the foot the base is on; 0 when the
    // base or the new one does not walk.
    f32 in_step(const AnimClip3D* clip) const;
    f32 in_step(std::span<const BlendPoint3D> points) const;
    // Moves the base blend's parameters (the speed of a character): takes effect from the next update, over the
    // blend's `ease_seconds`. Nothing for a plain clip.
    void set_blend_parameter(f32 parameter, f32 across = 0.0f);
    f32 blend_parameter() const { return _base.parameter; }
    f32 blend_across() const { return _base.across; }
    bool blending() const { return !_base.blend.empty(); }
    void set_speed(f32 speed) { _base.speed = speed; }
    f32 speed() const { return _base.speed; }
    // Changes base wrapping without restarting its clock or an action.
    void set_loop(bool loop);
    // The base clip's time (a blend's: its phase, 0 to 1) and the clip (null: none, or a blend), and the one it is
    // crossfading from (null when not, or when that is a blend; a transition plays only the new clip).
    f32 time() const { return _base.time; }
    void set_time(f32 time) { _base.time = time; }
    const AnimClip3D* clip() const { return _base.clip; }
    // The base's clips in the picture, a blend's at its parameters now, and how much of each: 1 in all. (To show.)
    struct ClipShare {
        const AnimClip3D* clip = nullptr;
        f32 weight = 0.0f;
    };
    std::vector<ClipShare> base_clips() const;
    // What the foot with this ankle does, `ago` seconds before now, and where its joint `ball` comes down (the ankle
    // again for a foot without toes). Nothing when the base does not walk by its clips' steps (AnimClip3D::gait), or a
    // layer or an action over it has the leg.
    std::optional<FootStep3D> foot_step(i32 ankle, i32 ball, f32 ago = 0.0f) const;
    const AnimClip3D* fading_from() const { return _fading ? _from.clip : nullptr; }
    // How far the crossfade or transition is, 0 to 1 (1 when there is none).
    f32 fade_progress() const {
        if (_fading)
            return _fade_seconds > 0.0f ? _fade_elapsed / _fade_seconds : 1.0f;
        return _base_carry.seconds > 0.0f ? _base_carry.elapsed / _base_carry.seconds : 1.0f;
    }
    bool finished() const; // a non-looping base has reached its end in the playback direction

    // --- layers above the base, in order (index 0 first)
    // A layer plays `clip` over the pose below it, joint by joint by `mask` times `weight`; additive layers add the
    // clip's change from its first frame instead. A layer with no clip does nothing.
    struct Layer {
        const AnimClip3D* clip = nullptr;
        f32 time = 0.0f;
        f32 speed = 1.0f;
        f32 weight = 1.0f;
        bool loop = true;
        bool additive = false;
        PoseMask3D mask; // empty: all joints
    };
    // The layer `index` (made as needed), to set its fields.
    Layer& layer(u32 index);
    u32 layer_count() const { return static_cast<u32>(_layers.size()); }
    void clear_layers() { _layers.clear(); }

    // Between the two, layers can be given other clips, masks and weights: what the picture differs by afterwards dies
    // away over `seconds`, as in transition_to.
    void begin_change();
    void end_change(f32 seconds);

    // --- one-shot actions over base and pose layers (before IK), one in each slot
    // Clip/skeleton borrow the model. Positive speed, finite weights/fades and a
    // valid subtree are required; failure leaves the current action untouched.
    // Replace (or restart) goes straight from the old action's picture to the new one over `fade_in` (0.2 s at least),
    // as transition_to does: the new action is at full weight at once. A `fade_in` of zero is a cut.
    ActionToken3D play_action(const AnimClip3D* clip, const ActionPlayback3D& options = {},
                              ActionStart3D start = ActionStart3D::IfIdle);
    bool cancel_action(ActionToken3D token, f32 fade_seconds = -1); // -1: configured fade-out
    ActionStatus3D action_status(ActionToken3D token) const;
    ActionToken3D current_action(u32 slot = 0) const { return _actions.at(slot).token; }
    bool action_busy(u32 slot = 0) const { return _actions.at(slot).busy(); }
    f32 action_time(u32 slot = 0) const { return _actions.at(slot).time; }
    f32 action_weight(u32 slot = 0) const { return _actions.at(slot).weight; }
    bool action_event_valid(ActionToken3D token) const;

    // --- root motion
    // With it on, the base layer's root joint is held at rest in the chosen axes, and the motion it would have made is
    // reported by root_motion() after each update.
    void set_root_motion(bool on, const RootMotionAxes3D& axes = {}) {
        _root_motion = on;
        _axes = axes;
    }
    // What the last update() moved the root by (zero when off).
    const RootMotion3D& root_motion() const { return _delta; }

    // Advances every clip by `dt` seconds (times its speed) and makes the pose.
    void update(f32 dt);
    // Crossing intervals: (before,after] forward, [after,before) backward.
    // play/restart/seek do not emit skipped markers or a marker at the initial
    // time. Loop boundaries can emit phase zero. Invalid/nonpositive dt freezes
    // the player and clears output; negative speed plays events in reverse.
    void update(f32 dt, std::span<const ClipEventTrack3D> tracks, AnimationEventBatch3D& events);
    // The pose of the last update (the rest pose before the first).
    const Pose3D& pose() const { return _pose; }
    // The pose of the update before it, to draw between two steps (blend_poses of the two). The same as pose() after
    // the first update, or the first since a play(): a cut has nothing before it.
    const Pose3D& previous_pose() const { return _previous; }
    // The morph target weights the clips playing give (AnimClip3D::morphs), blended as the pose is: transitions,
    // blends, layers by their weight (additive ones add their change from their first frame) and actions. By model
    // part (Model3D::parts): an empty entry is a part no playing clip moves. Empty when no clip has morph channels.
    // Made by update(); apply them with Renderer3D::set_morph_weights (or WorldRenderState3D::apply_morphs).
    const std::vector<std::vector<f32>>& morph_weights() const {
        return _morph_rest.empty() ? _morphs : _morph_absolute;
    }
    // The matrices of that pose (compute_joint_matrices).
    void joint_matrices(std::vector<Mat4f>& out) const;
    void joint_matrices(std::span<Mat4f> out) const;

private:
    struct Playing {
        const AnimClip3D* clip = nullptr;
        f32 time = 0.0f; // seconds; for a blend its phase (0 to 1)
        f32 speed = 1.0f;
        bool loop = true;
        std::vector<BlendPoint3D> blend{}; // a blend (then `clip` is null), sorted by position
        f32 parameter = 0.0f, across = 0.0f;
        Vec2f shown{}, easing{}; // the parameters in the picture (x across, y along), and how fast they go to those
        f32 ease_seconds = 0.0f;
        SteadySpeed3D pace{}; // the parameters again (x across, z along), as the speed that `match_speed` keeps to
        // Which of its points are blended with which: triangles between them, or the pairs side by side on a line (the
        // second twice).
        std::vector<std::array<u32, 3>> triangles{};
        bool match_speed = false;
        f32 standing = 0.0f; // the seconds a clip that stands has played, in a blend that matches the speed
        u32 strides = 0;     // that the blend's phase goes through, by its clips' gaits; 0: none walks
        f32 lead = 0.0f;     // when in the first of them the left foot comes down
    };
    // Where a playing is: its `time` and `standing`.
    struct Clock {
        f32 time = 0.0f, standing = 0.0f;
    };
    // The clips of a blend around its parameters, and how much of each is in the picture (1 in all).
    struct Mix {
        std::array<ClipShare, 3> shares{};
        u32 count = 0;
        f32 cycle = 0.0f; // the seconds its phase takes from 0 to 1
        std::span<ClipShare> shown() { return {shares.data(), count}; }
        std::span<const ClipShare> shown() const { return {shares.data(), count}; }
    };
    using Morphs = std::vector<std::vector<f32>>; // by model part
    // What is left of a picture that was switched away from: how far it was from the new one, and how fast that was
    // changing, brought to nothing over `seconds`. In closed form, so it does not depend on the length of the steps.
    struct Carry {
        struct Joint {
            Vec3f translation{}, rotation{}, scale{}; // the rotation as axis times angle (radians), before the pose's
        };
        Pose3D left;                     // the picture itself
        std::vector<Joint> offset, rate; // of it from the new one, and how fast that changed (a second)
        Morphs morphs;
        Vec3f travel{}, turn{};             // of the root motion, a second
        f32 elapsed = 0.0f, seconds = 0.0f; // seconds 0: nothing is carried
        // `was` (taken) and `is` are the two pictures now, `was_next` and `is_next` where both would be `over` seconds
        // on.
        void measure(Pose3D& was, const Pose3D& is);
        void measure_rate(const Pose3D& was_next, const Pose3D& is_next, f32 over);
        void measure_morphs(const Morphs& was, const Morphs& is);
        void apply(Pose3D& pose, f32 ahead) const;
        void apply(Morphs& weights) const;
        // What it carries of the root motion over the next `dt` seconds.
        void add_motion(RootMotion3D& motion, f32 dt) const;
        void advance(f32 dt);
    };
    static Mix mix_of(const Playing& p);
    // How many times through itself `clip`, one of `p`'s blend, is at `at`: not wrapped, and below 0 for one that
    // starts later in its stride than the others.
    static f64 loops_into(const Playing& p, const AnimClip3D& clip, Clock at);
    static Clock now(const Playing& p) { return {p.time, p.standing}; }
    // Takes the parameters that `p` shows on toward those that it has.
    static void ease(Playing& p, f32 dt);
    // Where `p` is `dt` seconds on.
    static Clock after(const Playing& p, f32 dt);
    static void advance(Playing& p, f32 dt) {
        const Clock at = after(p, dt);
        p.time = at.time;
        p.standing = at.standing;
    }
    // `p` at `at`; `second` is the room for the other clips of a blend.
    void sample(const Playing& p, Clock at, Pose3D& out, Pose3D& second) const;
    // The root motion of `p` over the `dt` seconds from `at`; and of the base layer, its fade included.
    RootMotion3D motion(const Playing& p, Clock at, f32 dt) const;
    RootMotion3D base_motion(Clock base, Clock from, f32 dt) const;
    // When in its stride the base is: 0 as the left foot comes down, up to 1. Nothing when it does not walk.
    std::optional<f32> stride() const;
    // The base layer `ahead` seconds from now, its fade and transition included; then the whole picture, layers and
    // actions over it.
    void sample_base(f32 ahead, Pose3D& out);
    void sample_picture(f32 ahead, Pose3D& out);
    f32 fade_weight(f32 ahead) const; // the crossfade's
    void cut_base(Playing next);
    void switch_base(Playing next, f32 seconds);
    // The whole picture before a change of something in it, and what `carry` has to take over `seconds` after it.
    void look_before();
    void look_after(Carry& carry, f32 seconds);
    // Offsets from the mesh's rest weights, by part, into `out` (cleared first).
    void sample_morphs(const Playing& p, Morphs& out) const;
    void sample_base_morphs(Morphs& out);
    void compose_morphs();
    Playing blend_of(std::span<const BlendPoint3D> points, const BlendPlayback3D& playback) const;

    struct Action {
        const AnimClip3D* clip = nullptr;
        ActionPlayback3D options;
        ActionToken3D token;
        ActionStatus3D status = ActionStatus3D::None;
        f32 time = 0, elapsed = 0, weight = 0, fade_elapsed = 0, fade_weight = 0;
        PoseMask3D mask;
        Carry carry; // of the one it took over from
        bool shown() const { return clip && weight > 0; }
        bool busy() const {
            return status == ActionStatus3D::Playing || status == ActionStatus3D::Finishing ||
                   (status == ActionStatus3D::Cancelled && clip);
        }
        void advance(f32 dt);
    };
    std::array<Action, ActionPlayback3D::slots> _actions; // a higher one over a lower one
    // The slot of the playback `token` is of; none: another has taken its place.
    const Action* find_action(ActionToken3D token) const;

    const Skeleton3D* _skeleton = nullptr;
    Playing _base;
    Playing _from;
    bool _fading = false;
    f32 _fade_elapsed = 0.0f;
    f32 _fade_seconds = 0.0f;
    // A fade begun while another runs: the picture at that moment, faded out in place of the clips.
    Pose3D _frozen;
    bool _from_frozen = false;
    Carry _base_carry, _layer_carry; // transitions of the base layer, and of the layers over it
    bool _cut = true;                // the next picture has nothing before it
    std::vector<Layer> _layers;
    bool _root_motion = false;
    RootMotionAxes3D _axes;
    RootMotion3D _delta;
    Pose3D _pose, _previous;
    Pose3D _scratch, _scratch2, _reference, _was, _was_next, _is;
    Morphs _morphs, _frozen_morphs, _morph_scratch, _morph_reference, _morph_was;
    Morphs _morph_rest, _morph_absolute;
};

} // namespace kin
