#include "limb3d.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <kin/render3d/animation3d.hpp>
#include <limits>
#include <numbers>
#include <numeric>
#include <tuple>
#include <utility>

namespace kin {

namespace {

// The key at or before `time` (the index k with times[k] <= time < times[k + 1]), for a track with at least two keys
// and a time inside it.
std::size_t key_before(const std::vector<f32>& times, f32 time) {
    const auto it = std::upper_bound(times.begin(), times.end(), time);
    // (Clamped: times that are not numbers compare as nothing and could end the search at either end.)
    return std::clamp<std::size_t>(static_cast<std::size_t>(it - times.begin()), 1, times.size() - 1) - 1;
}

Quatf negated(Quatf q) {
    return {-q.x, -q.y, -q.z, -q.w};
}

Vec3f mix(Vec3f a, Vec3f b, f32 t) {
    return a + (b - a) * t;
}

// glTF's cubic spline between the keys k and k + 1 (spec, appendix C): the Hermite basis, the tangents scaled by the
// time between the keys. `at(key, part)` gives part 0 the in-tangent, 1 the value, 2 the out-tangent.
template <typename T, typename Add, typename Scale>
T cubic(const Track3D<T>& track, std::size_t k, f32 t, const Add& add, const Scale& scale) {
    const f32 dt = track.times[k + 1] - track.times[k];
    const f32 s = dt > 0.0f ? (t - track.times[k]) / dt : 0.0f;
    const f32 s2 = s * s, s3 = s2 * s;
    const T& v0 = track.values[k * 3 + 1];
    const T& b0 = track.values[k * 3 + 2];   // out-tangent of the key before
    const T& a1 = track.values[(k + 1) * 3]; // in-tangent of the key after
    const T& v1 = track.values[(k + 1) * 3 + 1];
    return add(add(scale(v0, 2.0f * s3 - 3.0f * s2 + 1.0f), scale(b0, (s3 - 2.0f * s2 + s) * dt)),
               add(scale(v1, -2.0f * s3 + 3.0f * s2), scale(a1, (s3 - s2) * dt)));
}

// A mask's weight for joint `j`: all 1 when it is empty, 0 past its end.
f32 mask_weight(const PoseMask3D& mask, std::size_t j) {
    return mask.weights.empty() ? 1.0f : j < mask.weights.size() ? mask.weights[j] : 0.0f;
}

template <typename T> bool usable(const Track3D<T>& track) {
    return !track.times.empty() && track.valid();
}

} // namespace

f32 AnimClip3D::key_duration() const {
    f32 d = 0.0f;
    for (const JointChannels3D& c : channels) {
        for (const auto* times : {&c.translation.times, &c.rotation.times, &c.scale.times}) {
            if (!times->empty()) {
                d = std::max(d, times->back());
            }
        }
    }
    for (const MorphChannel3D& m : morphs) {
        if (!m.times.empty()) {
            d = std::max(d, m.times.back());
        }
    }
    return d;
}

void sample_morph_channel(const MorphChannel3D& channel, f32 time, std::vector<f32>& out) {
    const std::size_t n = channel.targets;
    out.assign(n, 0.0f);
    if (!channel.valid() || channel.times.empty()) {
        return;
    }
    const bool spline = channel.interpolation == Interpolation3D::CubicSpline;
    // Key k's values (part 1 of a spline's three), in-tangents (part 0) and out-tangents (part 2).
    const auto at = [&](std::size_t k, std::size_t part) {
        return channel.values.data() + (spline ? (k * 3 + part) * n : k * n);
    };
    const std::size_t last = channel.times.size() - 1;
    const auto copy = [&](std::size_t k) { std::copy_n(at(k, 1), n, out.begin()); };
    if (channel.times.size() == 1 || !(time > channel.times.front())) {
        return copy(0);
    }
    if (time >= channel.times[last]) {
        return copy(last);
    }
    const std::size_t k = key_before(channel.times, time);
    const f32 dt = channel.times[k + 1] - channel.times[k];
    const f32 s = dt > 0.0f ? (time - channel.times[k]) / dt : 0.0f;
    switch (channel.interpolation) {
    case Interpolation3D::Step:
        return copy(k);
    case Interpolation3D::Linear: {
        const f32 *a = at(k, 1), *b = at(k + 1, 1);
        for (std::size_t t = 0; t < n; ++t)
            out[t] = a[t] + (b[t] - a[t]) * s;
        return;
    }
    case Interpolation3D::CubicSpline: {
        const f32 s2 = s * s, s3 = s2 * s;
        const f32 *v0 = at(k, 1), *b0 = at(k, 2), *a1 = at(k + 1, 0), *v1 = at(k + 1, 1);
        for (std::size_t t = 0; t < n; ++t)
            out[t] = v0[t] * (2.0f * s3 - 3.0f * s2 + 1.0f) + b0[t] * (s3 - 2.0f * s2 + s) * dt +
                     v1[t] * (-2.0f * s3 + 3.0f * s2) + a1[t] * (s3 - s2) * dt;
        return;
    }
    }
}

Vec3f sample_track(const Track3D<Vec3f>& track, f32 time, Vec3f fallback) {
    if (!usable(track)) {
        return fallback;
    }
    const bool spline = track.interpolation == Interpolation3D::CubicSpline;
    const std::size_t last = track.times.size() - 1;
    const auto value_at = [&](std::size_t k) { return track.values[spline ? k * 3 + 1 : k]; };
    if (track.times.size() == 1 || !(time > track.times.front())) {
        return value_at(0);
    }
    if (time >= track.times[last]) {
        return value_at(last);
    }
    const std::size_t k = key_before(track.times, time);
    switch (track.interpolation) {
    case Interpolation3D::Step:
        return track.values[k];
    case Interpolation3D::Linear: {
        const f32 dt = track.times[k + 1] - track.times[k];
        return mix(track.values[k], track.values[k + 1], dt > 0.0f ? (time - track.times[k]) / dt : 0.0f);
    }
    case Interpolation3D::CubicSpline:
        return cubic(track, k, time, [](Vec3f a, Vec3f b) { return a + b; }, [](Vec3f a, f32 s) { return a * s; });
    }
    return fallback;
}

Quatf sample_track(const Track3D<Quatf>& track, f32 time, Quatf fallback) {
    if (!usable(track)) {
        return fallback;
    }
    const bool spline = track.interpolation == Interpolation3D::CubicSpline;
    const std::size_t last = track.times.size() - 1;
    const auto value_at = [&](std::size_t k) { return track.values[spline ? k * 3 + 1 : k].normalized(); };
    if (track.times.size() == 1 || !(time > track.times.front())) {
        return value_at(0);
    }
    if (time >= track.times[last]) {
        return value_at(last);
    }
    const std::size_t k = key_before(track.times, time);
    switch (track.interpolation) {
    case Interpolation3D::Step:
        return track.values[k].normalized();
    case Interpolation3D::Linear: {
        const f32 dt = track.times[k + 1] - track.times[k];
        return slerp(track.values[k].normalized(), track.values[k + 1].normalized(),
                     dt > 0.0f ? (time - track.times[k]) / dt : 0.0f);
    }
    case Interpolation3D::CubicSpline: {
        // The same Hermite sum over the four components, then normalised (glTF: the result of the spline is).
        const auto add = [](Quatf a, Quatf b) { return Quatf{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w}; };
        const auto scale = [](Quatf a, f32 s) { return Quatf{a.x * s, a.y * s, a.z * s, a.w * s}; };
        return cubic(track, k, time, add, scale).normalized();
    }
    }
    return fallback;
}

f32 clip_time(const AnimClip3D& clip, f32 time, bool loop) {
    if (!(clip.duration > 0.0f) || !std::isfinite(time)) {
        return 0.0f;
    }
    if (loop) {
        f32 t = std::fmod(time, clip.duration);
        if (t < 0.0f) {
            t += clip.duration;
        }
        return t >= clip.duration ? 0.0f : t;
    }
    return std::clamp(time, 0.0f, clip.duration);
}

void sample_clip(const AnimClip3D& clip, const Skeleton3D& skeleton, f32 time, bool loop, Pose3D& out) {
    out.joints = skeleton.rest;
    const f32 t = clip_time(clip, time, loop);
    const std::size_t n = std::min<std::size_t>(clip.channels.size(), out.joints.size());
    for (std::size_t j = 0; j < n; ++j) {
        const JointChannels3D& c = clip.channels[j];
        JointPose3D& p = out.joints[j];
        p.translation = sample_track(c.translation, t, p.translation);
        p.rotation = sample_track(c.rotation, t, p.rotation);
        p.scale = sample_track(c.scale, t, p.scale);
    }
}

// --- combining -------------------------------------------------------------------------------------------------------

Quatf nlerp(Quatf a, Quatf b, f32 t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) {
        b = negated(b); // the short way round
    }
    return Quatf{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t}
        .normalized();
}

void blend_poses(const Pose3D& a, const Pose3D& b, f32 weight, Pose3D& out) {
    const std::size_t n = std::min(a.joints.size(), b.joints.size());
    out.joints.resize(n);
    for (std::size_t j = 0; j < n; ++j) {
        // Each joint is read before it is written: `out` may be `a` or `b`. (Read field by field: a copy of the whole
        // joint is a wide load over what sample_clip stored narrow, and stalls.)
        const JointPose3D& x = a.joints[j];
        const JointPose3D& y = b.joints[j];
        const Vec3f translation = mix(x.translation, y.translation, weight);
        const Quatf rotation = slerp(x.rotation, y.rotation, weight);
        const Vec3f scale = mix(x.scale, y.scale, weight);
        out.joints[j].translation = translation;
        out.joints[j].rotation = rotation;
        out.joints[j].scale = scale;
    }
}

Pose3D blend_poses(const Pose3D& a, const Pose3D& b, f32 weight) {
    Pose3D out;
    blend_poses(a, b, weight, out);
    return out;
}

void blend_masked(Pose3D& base, const Pose3D& layer, const PoseMask3D& mask, f32 weight) {
    const std::size_t n = std::min(base.joints.size(), layer.joints.size());
    for (std::size_t j = 0; j < n; ++j) {
        const f32 w = std::clamp(mask_weight(mask, j) * weight, 0.0f, 1.0f);
        if (w <= 0.0f) {
            continue;
        }
        JointPose3D& b = base.joints[j];
        const JointPose3D& l = layer.joints[j];
        b.translation = mix(b.translation, l.translation, w);
        b.rotation = slerp(b.rotation, l.rotation, w);
        b.scale = mix(b.scale, l.scale, w);
    }
}

void apply_additive(Pose3D& base, const Pose3D& additive, const Pose3D& reference, const PoseMask3D& mask, f32 weight) {
    const std::size_t n = std::min({base.joints.size(), additive.joints.size(), reference.joints.size()});
    for (std::size_t j = 0; j < n; ++j) {
        const f32 w = mask_weight(mask, j) * weight;
        if (w == 0.0f) {
            continue;
        }
        JointPose3D& b = base.joints[j];
        const JointPose3D& a = additive.joints[j];
        const JointPose3D& r = reference.joints[j];
        b.translation = b.translation + (a.translation - r.translation) * w;
        // The turn from the reference to the additive key, a fraction w of it, applied after the base's own.
        const Quatf delta = (a.rotation * r.rotation.conjugate()).normalized();
        b.rotation = (slerp(Quatf{}, delta, w) * b.rotation).normalized();
        b.scale = b.scale + (a.scale - r.scale) * w;
    }
}

// --- root motion -----------------------------------------------------------------------------------------------------

namespace {

JointPose3D root_at(const AnimClip3D& clip, const Skeleton3D& skeleton, f32 time, bool loop) {
    const i32 root = skeleton.root_joint();
    if (root < 0) {
        return {};
    }
    JointPose3D p = skeleton.rest[static_cast<std::size_t>(root)];
    if (static_cast<std::size_t>(root) < clip.channels.size()) {
        const JointChannels3D& c = clip.channels[static_cast<std::size_t>(root)];
        const f32 t = clip_time(clip, time, loop);
        p.translation = sample_track(c.translation, t, p.translation);
        p.rotation = sample_track(c.rotation, t, p.rotation);
    }
    return p;
}

Vec3f masked(Vec3f v, const RootMotionAxes3D& axes) {
    return {axes.x ? v.x : 0.0f, axes.y ? v.y : 0.0f, axes.z ? v.z : 0.0f};
}

} // namespace

RootMotion3D extract_root_motion(const AnimClip3D& clip, const Skeleton3D& skeleton, f32 from, f32 to, bool loop,
                                 const RootMotionAxes3D& axes) {
    RootMotion3D motion;
    if (skeleton.root_joint() < 0 || !(clip.duration > 0.0f) || !std::isfinite(clip.duration) || !std::isfinite(from) ||
        !std::isfinite(to)) {
        return motion;
    }
    if (!loop) {
        const JointPose3D a = root_at(clip, skeleton, clip_time(clip, from, false), false);
        const JointPose3D b = root_at(clip, skeleton, clip_time(clip, to, false), false);
        motion.translation = masked(b.translation - a.translation, axes);
        if (axes.rotation) {
            motion.rotation = (b.rotation * a.rotation.conjugate()).normalized();
        }
        return motion;
    }
    // Looping: the clip's cycle each time is in (floor(time / duration)), and the times within it. The ends a step
    // crosses, going forward, are the end of the clip then its start, as many times as it crosses: from `a` to the end,
    // whole cycles from the start to the end, and from the start to `b`. Backward (a negative speed) the same the other
    // way round. A step within one cycle, forward or backward, is just the motion between its two times.
    const f64 cycle0 = std::floor(static_cast<f64>(from) / clip.duration);
    const f64 cycle1 = std::floor(static_cast<f64>(to) / clip.duration);
    const auto within = [&](f32 time) {
        f64 value = std::fmod(static_cast<f64>(time), clip.duration);
        if (value < 0.0)
            value += clip.duration;
        return std::min(static_cast<f32>(value), clip.duration);
    };
    const f32 t0 = within(from), t1 = within(to);
    const JointPose3D a = root_at(clip, skeleton, t0, false);
    const JointPose3D b = root_at(clip, skeleton, t1, false);
    if (cycle1 == cycle0) {
        motion.translation = masked(b.translation - a.translation, axes);
        if (axes.rotation) {
            motion.rotation = (b.rotation * a.rotation.conjugate()).normalized();
        }
        return motion;
    }
    const bool forward = cycle1 > cycle0;
    const f64 crossings = std::fabs(cycle1 - cycle0); // ends crossed: whole cycles in between are one fewer
    const JointPose3D end = root_at(clip, skeleton, clip.duration, false);
    const JointPose3D start = root_at(clip, skeleton, 0.0f, false);
    // Where the root leaves the clip and where it comes back in.
    const JointPose3D& leave = forward ? end : start;
    const JointPose3D& enter = forward ? start : end;
    const f64 whole = crossings - 1.0;
    motion.translation =
        masked((leave.translation - a.translation) + (leave.translation - enter.translation) * static_cast<f32>(whole) +
                   (b.translation - enter.translation),
               axes);
    if (axes.rotation) {
        // The whole cycles' turn, repeated by squaring (a step of many cycles stays cheap).
        const Quatf cycle = (leave.rotation * enter.rotation.conjugate()).normalized();
        Quatf turned{};
        Quatf power = cycle;
        for (f64 n = whole; n >= 1.0; n = std::floor(n * 0.5)) {
            if (std::fmod(n, 2.0) >= 1.0) {
                turned = (power * turned).normalized();
            }
            power = (power * power).normalized();
        }
        motion.rotation =
            ((b.rotation * enter.rotation.conjugate()) * turned * (leave.rotation * a.rotation.conjugate()))
                .normalized();
    }
    return motion;
}

void remove_root_motion(Pose3D& pose, const Skeleton3D& skeleton, const RootMotionAxes3D& axes) {
    const i32 root = skeleton.root_joint();
    if (root < 0 || static_cast<std::size_t>(root) >= pose.joints.size()) {
        return;
    }
    JointPose3D& p = pose.joints[static_cast<std::size_t>(root)];
    const JointPose3D& rest = skeleton.rest[static_cast<std::size_t>(root)];
    if (axes.x)
        p.translation.x = rest.translation.x;
    if (axes.y)
        p.translation.y = rest.translation.y;
    if (axes.z)
        p.translation.z = rest.translation.z;
    if (axes.rotation)
        p.rotation = rest.rotation;
}

// --- the player ------------------------------------------------------------------------------------------------------

AnimationPlayer3D::AnimationPlayer3D(const Skeleton3D* skeleton) {
    set_skeleton(skeleton);
}

void AnimationPlayer3D::set_skeleton(const Skeleton3D* skeleton) {
    // Rebinding must also revoke a completed token and stop an already
    // cancelling fade, whose borrowed clip may belong to the old model.
    for (Action& action : _actions) {
        action.clip = nullptr;
        action.weight = 0;
        action.status = action.token ? ActionStatus3D::Cancelled : ActionStatus3D::None;
        action.carry.seconds = 0.0f;
    }
    _skeleton = skeleton;
    _morph_rest.clear();
    _morphs.clear();
    _morph_absolute.clear();
    _pose = skeleton ? skeleton->rest_pose() : Pose3D{};
    _previous = _pose;
    _base_carry.seconds = _layer_carry.seconds = 0.0f;
    _cut = true;
}

void AnimationPlayer3D::set_morph_rest(u32 part, std::span<const f32> weights) {
    if (part >= _morph_rest.size()) {
        if (std::ranges::all_of(weights, [](f32 w) { return w == 0; }))
            return;
        _morph_rest.resize(std::size_t(part) + 1);
    }
    _morph_rest[part].assign(weights.begin(), weights.end());
}

namespace {

f32 wrapped(f32 x) {
    return x - std::floor(x);
}

// When in its stride a clip's left foot comes down, 0 up to 1.
f32 lead_of(const ClipGait3D& gait) {
    for (const ClipGait3D::Step& step : gait.steps)
        if (step.foot == 0)
            return wrapped(step.down * f32(gait.strides));
    return 0.0f;
}

// The strides that a phase of a blend goes through for each of its clips to repeat whole, and the lead of the first one
// that walks. 0: none does.
std::pair<u32, f32> steps_of(std::span<const BlendPoint3D> points) {
    const AnimClip3D* first = nullptr;
    f32 position = 0.0f;
    u32 strides = 0;
    for (const BlendPoint3D& point : points) {
        if (!point.clip || !point.clip->gait)
            continue;
        strides = std::lcm(std::max(1u, strides), point.clip->gait.strides);
        if (!first || point.position < position) {
            first = point.clip;
            position = point.position;
        }
    }
    return {strides, first ? lead_of(first->gait) : 0.0f};
}

// The fastest a blend that matches a speed plays, in times its clips' own pace.
constexpr f32 most_pace = 3.0f;

// Where in a step a blend that stands waits to walk, of the time that the foot is in the air: it is on its way up, and
// the body over the other one.
constexpr f32 first_step = 0.25f;

// A leg in a pose: where its hip joint, knee and ankle are in the model's space, and how they are turned there.
struct LegPose {
    std::array<Vec3f, 3> at{};
    std::array<Quatf, 3> turn{};
};
LegPose leg_in(const Skeleton3D& skeleton, const Pose3D& pose, const std::array<i32, 3>& leg) {
    std::array<i32, 32> path{};
    u32 n = 0;
    for (i32 j = leg[2]; j >= 0 && n < path.size(); j = skeleton.parents[static_cast<std::size_t>(j)])
        path[n++] = j;
    LegPose out;
    Vec3f at{}, scale{1.0f, 1.0f, 1.0f};
    Quatf turn{};
    while (n-- > 0) {
        const JointPose3D& p = pose.joints[static_cast<std::size_t>(path[n])];
        at = at + turn.rotate({scale.x * p.translation.x, scale.y * p.translation.y, scale.z * p.translation.z});
        turn = turn * p.rotation;
        scale = {scale.x * p.scale.x, scale.y * p.scale.y, scale.z * p.scale.z};
        for (u32 i = 0; i < 3; ++i)
            if (path[n] == leg[i]) {
                out.at[i] = at;
                out.turn[i] = turn;
            }
    }
    return out;
}

// Bends a leg for its ankle to be where `to` has it, its knee on the side where `to` has it and its foot turned as
// there.
void bend_leg(const Skeleton3D& skeleton, Pose3D& pose, const std::array<i32, 3>& leg, const LegPose& to) {
    const LegPose is = leg_in(skeleton, pose, leg);
    const Vec3f upper = is.at[1] - is.at[0], lower = is.at[2] - is.at[1];
    const Vec3f thigh = to.at[1] - is.at[0], shin = to.at[2] - to.at[1];
    if (!(length(thigh) > 0.0f) || !(length(shin) > 0.0f))
        return;
    const auto [a, b] = bones_to(to.at[2] - is.at[0], thigh * (length(upper) / length(thigh)),
                                 shin * (length(lower) / length(shin)), upper);
    const Quatf swing = rotation_between(upper, a), fold = rotation_between(lower, b);
    const auto rotation = [&](u32 i) -> Quatf& { return pose.joints[static_cast<std::size_t>(leg[i])].rotation; };
    // How each one's parent is turned: the thigh carries the knee's, and the shin the ankle's.
    const Quatf over_hip = is.turn[0] * rotation(0).conjugate(),
                over_knee = swing * is.turn[1] * rotation(1).conjugate(),
                over_ankle = fold * is.turn[2] * rotation(2).conjugate();
    rotation(0) = (over_hip.conjugate() * swing * is.turn[0]).normalized();
    rotation(1) = (over_knee.conjugate() * fold * is.turn[1]).normalized();
    rotation(2) = (over_ankle.conjugate() * to.turn[2]).normalized();
}

// Which points of a blend, sorted by position, are blended with which: Delaunay's triangles between them, or the pairs
// next to each other when they are all on one line (the second twice).
std::vector<std::array<u32, 3>> triangles_of(std::span<const BlendPoint3D> points) {
    std::vector<std::array<u32, 3>> triangles;
    const u32 n = static_cast<u32>(points.size());
    f64 reach = 0.0;
    for (const BlendPoint3D& p : points)
        reach = std::max({reach, std::fabs(f64(p.position)), std::fabs(f64(p.across))});
    // Each point lifted by how far out it is, squared: the triangles are the underside of that bowl. (And by a hair of
    // its own, which decides how four on one circle are split.)
    const auto lifted = [&](u32 i) {
        const f64 x = points[i].across / reach, y = points[i].position / reach;
        return std::array<f64, 3>{x, y, x * x + y * y + 1e-5 * std::fmod(0.618 * i, 1.0)};
    };
    for (u32 i = 0; i < n && reach > 0.0; ++i)
        for (u32 j = i + 1; j < n; ++j)
            for (u32 k = j + 1; k < n; ++k) {
                const auto a = lifted(i), b = lifted(j), c = lifted(k);
                const std::array<f64, 3> u{b[0] - a[0], b[1] - a[1], b[2] - a[2]},
                    v{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
                const f64 area = u[0] * v[1] - u[1] * v[0];
                if (std::fabs(area) < 1e-3)
                    continue;
                bool under = true;
                for (u32 l = 0; l < n && under; ++l) {
                    const auto d = lifted(l);
                    const f64 x = d[0] - a[0], y = d[1] - a[1];
                    const f64 s = (x * v[1] - y * v[0]) / area, t = (u[0] * y - u[1] * x) / area;
                    under = l == i || l == j || l == k || a[2] + s * u[2] + t * v[2] <= d[2];
                }
                if (under)
                    triangles.push_back({i, j, k});
            }
    if (!triangles.empty())
        return triangles;
    std::vector<u32> along(n);
    std::iota(along.begin(), along.end(), 0u);
    std::ranges::stable_sort(along, {}, [&](u32 i) { return std::pair{points[i].position, points[i].across}; });
    for (u32 i = 0; i < std::max(n, 2u) - 1 && n > 0; ++i)
        triangles.push_back({along[i], along[std::min(i + 1, n - 1)], along[std::min(i + 1, n - 1)]});
    return triangles;
}

} // namespace

AnimationPlayer3D::Mix AnimationPlayer3D::mix_of(const Playing& p) {
    Mix mix;
    const auto add = [&](u32 point, f32 weight) {
        if (weight > 0.0f)
            mix.shares[mix.count++] = {p.blend[point].clip, weight};
    };
    // The points around the parameters. (x across, y along.)
    const auto cross2 = [](Vec2f a, Vec2f b) { return a.x * b.y - a.y * b.x; };
    const auto between = [&](u32 from, u32 to) {
        return Vec2f{p.blend[to].across - p.blend[from].across, p.blend[to].position - p.blend[from].position};
    };
    const Vec2f at = p.shown;
    const auto from = [&](u32 point) { return Vec2f{at.x - p.blend[point].across, at.y - p.blend[point].position}; };
    for (const auto& [i, j, k] : p.triangles) {
        const Vec2f u = between(i, j), v = between(i, k), w = from(i);
        const f32 whole = cross2(u, v);
        if (whole == 0.0f)
            continue;
        const f32 s = cross2(w, v) / whole, t = cross2(u, w) / whole;
        if (s >= -1e-5f && t >= -1e-5f && s + t <= 1.0f + 1e-5f) {
            add(i, 1.0f - s - t);
            add(j, s);
            add(k, t);
            break;
        }
    }
    if (mix.count == 0) {
        // Outside them all: where the way there from the middle leaves the last of them, and never having been in one,
        // the nearest place on their sides.
        f32 furthest = 0.0f, nearest = std::numeric_limits<f32>::max(), share = 0.0f;
        std::array<u32, 2> side{};
        for (const auto& triangle : p.triangles)
            for (u32 e = 0; e < 3; ++e) {
                const u32 i = triangle[e], j = triangle[(e + 1) % 3];
                const Vec2f edge = between(i, j), w = from(i), start{at.x - w.x, at.y - w.y};
                if (const f32 slant = cross2(at, edge); slant != 0.0f) {
                    const f32 way = cross2(start, edge) / slant, along = cross2(start, at) / slant;
                    if (way > furthest && way <= 1.0f && along >= 0.0f && along <= 1.0f) {
                        furthest = way;
                        side = {i, j};
                        share = along;
                    }
                }
                if (furthest > 0.0f)
                    continue;
                const f32 size = edge.x * edge.x + edge.y * edge.y;
                const f32 along = size > 0.0f ? std::clamp((w.x * edge.x + w.y * edge.y) / size, 0.0f, 1.0f) : 0.0f;
                const f32 distance = std::hypot(w.x - edge.x * along, w.y - edge.y * along);
                if (distance < nearest) {
                    nearest = distance;
                    side = {i, j};
                    share = along;
                }
            }
        // (In the order of the points, whichever way round it was found.)
        if (side[0] > side[1]) {
            std::swap(side[0], side[1]);
            share = 1.0f - share;
        }
        if (!p.triangles.empty()) {
            add(side[0], 1.0f - share);
            add(side[1], share);
        }
    }

    // The seconds each takes for the blend's phase.
    const auto seconds = [&](const AnimClip3D& clip) {
        return p.strides && clip.gait ? clip.duration * f32(p.strides) / f32(clip.gait.strides) : clip.duration;
    };
    f32 stands = 0.0f, walks = 0.0f, own = 0.0f;
    for (const ClipShare& s : mix.shown()) {
        const f32 takes = s.weight * seconds(*s.clip);
        mix.cycle += takes;
        (s.clip->gait ? walks : stands) += s.weight;
        own += s.clip->gait ? takes : 0.0f;
    }
    if (!p.match_speed || !(walks > 0.0f))
        return mix;
    // Slower than a walk, people take both shorter steps and fewer of them, each with the root of the speed: so much of
    // the walk is in the picture, and it plays that much slower.
    const f32 shown = std::min(std::sqrt(walks), 1.0f);
    Vec3f stride{}; // that the feet go in a phase
    for (ClipShare& s : mix.shown()) {
        s.weight *= !s.clip->gait ? (1.0f - shown) / stands : stands > 0.0f ? shown / walks : 1.0f;
        if (s.clip->gait)
            stride = stride + s.clip->gait.velocity * (s.weight * seconds(*s.clip));
    }
    const f32 way = length(stride), speed = length(p.pace.now);
    own /= walks;
    mix.cycle = !(way > 0.0f)  ? own
                : speed > 0.0f ? std::max(way / speed, own / most_pace)
                               : std::numeric_limits<f32>::infinity(); // (nothing to stand in: it waits in its step)
    return mix;
}

f64 AnimationPlayer3D::loops_into(const Playing& p, const AnimClip3D& clip, Clock at) {
    if (p.match_speed && p.strides && !clip.gait)
        return clip.duration > 0.0f ? f64(at.standing) / clip.duration : 0.0;
    if (!p.strides || !clip.gait)
        return at.time;
    return (f64(at.time) * p.strides + (lead_of(clip.gait) - p.lead)) / clip.gait.strides;
}

AnimationPlayer3D::Playing AnimationPlayer3D::blend_of(std::span<const BlendPoint3D> points,
                                                       const BlendPlayback3D& playback) const {
    Playing p{.time = playback.phase,
              .speed = _base.speed,
              .loop = playback.loop,
              .parameter = playback.parameter,
              .across = playback.across,
              .shown = {playback.across, playback.parameter},
              .ease_seconds = playback.ease_seconds};
    for (const BlendPoint3D& point : points)
        if (point.clip)
            p.blend.push_back(point);
    std::ranges::stable_sort(p.blend, {}, &BlendPoint3D::position);
    p.triangles = triangles_of(p.blend);
    p.match_speed = playback.match_speed;
    p.pace.now = p.pace.mean = p.pace.last = {p.across, 0.0f, p.parameter};
    if (playback.loop) // (Once through, each clip starts at its start.)
        std::tie(p.strides, p.lead) = steps_of(p.blend);
    return p;
}

void AnimationPlayer3D::set_loop(bool loop) {
    if (_base.loop == loop)
        return;
    _base.loop = loop;
    if (loop) {
        std::tie(_base.strides, _base.lead) = steps_of(_base.blend);
    } else {
        _base.strides = 0;
        _base.lead = 0.0f;
    }
}

std::vector<AnimationPlayer3D::ClipShare> AnimationPlayer3D::base_clips() const {
    if (_base.blend.empty())
        return _base.clip ? std::vector<ClipShare>{{_base.clip, 1.0f}} : std::vector<ClipShare>{};
    const Mix mix = mix_of(_base);
    return {mix.shown().begin(), mix.shown().end()};
}

std::optional<f32> AnimationPlayer3D::stride() const {
    f32 at = 0.0f;
    if (!_base.blend.empty()) {
        if (!_base.strides)
            return std::nullopt;
        at = _base.time * f32(_base.strides) - _base.lead;
    } else if (_base.clip && _base.clip->gait && _base.clip->duration > 0.0f) {
        at = _base.time / _base.clip->duration * f32(_base.clip->gait.strides) - lead_of(_base.clip->gait);
    } else {
        return std::nullopt;
    }
    return at - std::floor(at);
}

f32 AnimationPlayer3D::in_step(const AnimClip3D* clip) const {
    const std::optional<f32> now = stride();
    if (!now || !clip || !clip->gait)
        return 0.0f;
    const f32 phase = (*now + lead_of(clip->gait)) / f32(clip->gait.strides);
    return (phase - std::floor(phase)) * clip->duration;
}

f32 AnimationPlayer3D::in_step(std::span<const BlendPoint3D> points) const {
    const std::optional<f32> now = stride();
    const auto [strides, lead] = steps_of(points);
    if (!now || !strides)
        return 0.0f;
    const f32 phase = (*now + lead) / f32(strides);
    return phase - std::floor(phase);
}

namespace {

// Where a joint is in a clip, in the model's space.
Vec3f place_in(const AnimClip3D& clip, const Skeleton3D& skeleton, i32 joint, f32 time) {
    Vec3f at{};
    for (i32 j = joint; j >= 0; j = skeleton.parents[static_cast<std::size_t>(j)]) {
        const std::size_t i = static_cast<std::size_t>(j);
        JointPose3D pose = skeleton.rest[i];
        if (i < clip.channels.size()) {
            const JointChannels3D& keys = clip.channels[i];
            pose = {sample_track(keys.translation, time, pose.translation),
                    sample_track(keys.rotation, time, pose.rotation), sample_track(keys.scale, time, pose.scale)};
        }
        at = pose.translation + pose.rotation.rotate({at.x * pose.scale.x, at.y * pose.scale.y, at.z * pose.scale.z});
    }
    return skeleton.root_transform.apply(at);
}

} // namespace

std::optional<FootStep3D> AnimationPlayer3D::foot_step(i32 ankle, i32 ball, f32 ago) const {
    const auto is_joint = [&](i32 joint) {
        return joint >= 0 && _skeleton && joint < static_cast<i32>(_skeleton->joint_count());
    };
    if (!is_joint(ankle) || !is_joint(ball) || !_base.loop || !(_base.speed > 0.0f))
        return std::nullopt;
    // Whose foot it is, by the clips that walk.
    std::optional<u32> foot;
    const auto look = [&](const AnimClip3D* clip) {
        for (u32 f = 0; f < 2 && clip && clip->gait; ++f)
            if (clip->gait.legs[f][2] == ankle)
                foot = f;
    };
    look(_base.clip);
    for (const BlendPoint3D& point : _base.blend)
        look(point.clip);
    const auto covers = [&](const PoseMask3D& mask, f32 weight) {
        return weight * mask_weight(mask, static_cast<std::size_t>(ankle)) > 0.5f;
    };
    if (!foot ||
        std::ranges::any_of(_layers,
                            [&](const Layer& l) { return l.clip && !l.additive && covers(l.mask, l.weight); }) ||
        std::ranges::any_of(
            _actions, [&](const Action& a) { return a.shown() && !a.options.additive && covers(a.mask, a.weight); }))
        return std::nullopt;

    // The clips in the picture and the seconds a stride takes.
    const bool blends = !_base.blend.empty();
    Mix mix;
    if (blends)
        mix = mix_of(_base);
    else
        mix.shares[mix.count++] = {_base.clip, 1.0f};
    const ClipShare* most = nullptr;
    for (const ClipShare& s : mix.shown())
        if (s.clip->gait && s.weight > 0.0f && (!most || s.weight > most->weight))
            most = &s;
    const f32 stride =
        (blends ? mix.cycle / f32(_base.strides) : _base.clip->duration / f32(_base.clip->gait.strides)) / _base.speed;
    if (!most || !std::isfinite(stride))
        return FootStep3D{}; // it stands, or waits in its step
    Clock at = now(_base);
    at.time -= blends ? ago / (stride * f32(_base.strides)) : ago * _base.speed;

    // When the foot next leaves the ground in each of them and when it comes down before that, in strides from now:
    // each clip by the step that goes with the strongest one's.
    struct Step {
        f32 down = 0.0f, up = std::numeric_limits<f32>::max(), weight = 0.0f;
    };
    const auto phase_in = [&](const AnimClip3D& clip) {
        return blends ? f32(loops_into(_base, clip, at)) : at.time / clip.duration;
    };
    std::array<Step, std::tuple_size_v<decltype(mix.shares)>> steps;
    std::size_t walks = 0;
    const auto next = [&](const ClipShare& s) {
        const ClipGait3D& gait = s.clip->gait;
        const f32 phase = phase_in(*s.clip);
        Step first;
        for (const ClipGait3D::Step& step : gait.steps)
            if (const f32 up = wrapped(step.up - phase) * f32(gait.strides); step.foot == *foot && up < first.up)
                first = {up - wrapped(step.up - step.down) * f32(gait.strides), up, s.weight};
        return first;
    };
    const Step lead = next(*most);
    for (const ClipShare& s : mix.shown())
        if (s.clip->gait && s.weight > 0.0f) {
            Step step = next(s);
            if (!(step.weight > 0.0f))
                return std::nullopt; // its steps leave this foot out
            const f32 off = std::round(step.up - lead.up);
            step.down -= off, step.up -= off;
            steps[walks++] = step;
        }
    // The picture has it in the air from soon after the first of them lifts it until just before the last puts it down,
    // for less long the more of it stands: `barely` is how long one alone takes to have it as high as they do together
    // then.
    constexpr f32 barely = 0.015f;
    const auto together = [&](f32 Step::*when, f32 sign) {
        f32 soonest = std::numeric_limits<f32>::max();
        for (std::size_t i = 0; i < walks; ++i) {
            f32 sum = barely, weight = 0.0f;
            for (std::size_t k = 0; k < walks; ++k)
                if (steps[k].*when * sign <= steps[i].*when * sign) {
                    sum += steps[k].*when * sign * steps[k].weight;
                    weight += steps[k].weight;
                }
            soonest = std::min(soonest, sum / weight - barely);
        }
        return soonest * sign;
    };
    f32 up = together(&Step::up, 1.0f), down = together(&Step::down, -1.0f);
    if (up >= down + 1.0f)
        return FootStep3D{}; // it hardly leaves the ground
    if (up > 1.0f)
        up -= 1.0f, down -= 1.0f;
    if (up <= 0.0f)
        down += 1.0f;
    FootStep3D out{.down = down <= 0.0f, .seconds = (down <= 0.0f ? up : down) * stride};
    for (const ClipShare& s : mix.shown()) {
        // (A clip that stands: where it is now.)
        const ClipGait3D& gait = s.clip->gait;
        const f32 lands = wrapped(phase_in(*s.clip) + (gait ? down / f32(gait.strides) : 0.0f));
        out.place = out.place +
                    (place_in(*s.clip, *_skeleton, ball, lands * s.clip->duration) - gait.travel * lands) * s.weight;
    }
    return out;
}

namespace {

// The turn `q` as its axis times its angle in radians, the short way round; and back.
Vec3f rotation_vector(Quatf q) {
    if (q.w < 0.0f)
        q = negated(q);
    const Vec3f v{q.x, q.y, q.z};
    const f32 n = length(v);
    return n > 1e-6f ? v * (2.0f * std::atan2(n, q.w) / n) : v * 2.0f;
}
Quatf turned_by(Vec3f v) {
    const f32 angle = length(v);
    const f32 s = angle > 1e-6f ? std::sin(angle * 0.5f) / angle : 0.5f;
    return {v.x * s, v.y * s, v.z * s, std::cos(angle * 0.5f)};
}

constexpr f32 pi = std::numbers::pi_v<f32>;

// How far ahead both pictures of a transition are looked at for their speed.
constexpr f32 moment = 1.0f / 60.0f;
// The longest the old picture's speed goes on, however long the transition: a limb's own momentum. (Over 0.4 s and more
// it would carry a running leg past straight.)
constexpr f32 momentum_seconds = 0.2f;
// The shortest an action that replaces another takes to leave its picture. Its fade_in is for coming in over the base:
// often a few steps, in which an arm that goes from one action's reach to another's would snap.
constexpr f32 replace_seconds = 0.2f;

// How much of the offset is left at `s` of the way (0 to 1): 1 and level at the start, and at the end 0 with no speed,
// acceleration or jerk.
f32 carried(f32 s) {
    const f32 left = (1.0f - s) * (1.0f - s);
    return left * left * (1.0f + 4.0f * s);
}
// How far a speed of 1 has gone after `t` of `span` seconds: it starts at that speed and comes back to 0 as smoothly.
f32 drifted(f32 t, f32 span) {
    const f32 left = t < span ? (1.0f - t / span) * (1.0f - t / span) : 0.0f;
    return t * left * left;
}
// Its integral from `s` to the end.
f32 carried_after(f32 s) {
    const f32 u = 1.0f - s;
    return u * u * u * u * u * (1.0f - u * (2.0f / 3.0f));
}

} // namespace

void AnimationPlayer3D::Carry::measure(Pose3D& was, const Pose3D& is) {
    left.joints.swap(was.joints);
    const std::size_t n = std::min(left.joints.size(), is.joints.size());
    offset.resize(n);
    for (std::size_t j = 0; j < n; ++j) {
        const JointPose3D &a = left.joints[j], &b = is.joints[j];
        offset[j] = {a.translation - b.translation, rotation_vector(a.rotation * b.rotation.conjugate()),
                     a.scale - b.scale};
    }
}

void AnimationPlayer3D::Carry::measure_rate(const Pose3D& was_next, const Pose3D& is_next, f32 over) {
    const std::size_t n = std::min({offset.size(), was_next.joints.size(), is_next.joints.size()});
    rate.assign(offset.size(), Joint{});
    for (std::size_t j = 0; j < n; ++j) {
        const JointPose3D &a = was_next.joints[j], &b = is_next.joints[j];
        const Joint& now = offset[j];
        Vec3f next = rotation_vector(a.rotation * b.rotation.conjugate());
        // An offset of nearly half a turn can come out the other way round the next time: it is the same turn.
        const f32 angle = length(next);
        if (dot(next, now.rotation) < 0.0f && angle > pi * 0.5f)
            next = next * ((angle - 2.0f * pi) / angle);
        rate[j] = {(a.translation - b.translation - now.translation) * (1.0f / over),
                   (next - now.rotation) * (1.0f / over), (a.scale - b.scale - now.scale) * (1.0f / over)};
    }
}

void AnimationPlayer3D::Carry::measure_morphs(const Morphs& was, const Morphs& is) {
    // A part that a side does not move counts as 0 on that side.
    morphs.resize(std::max(was.size(), is.size()));
    for (std::size_t p = 0; p < morphs.size(); ++p) {
        const std::size_t a = p < was.size() ? was[p].size() : 0, b = p < is.size() ? is[p].size() : 0;
        morphs[p].assign(std::max(a, b), 0.0f);
        for (std::size_t t = 0; t < morphs[p].size(); ++t)
            morphs[p][t] = (t < a ? was[p][t] : 0.0f) - (t < b ? is[p][t] : 0.0f);
    }
}

void AnimationPlayer3D::Carry::apply(Pose3D& pose, f32 ahead) const {
    const f32 t = elapsed + ahead;
    if (!(seconds > 0.0f) || t >= seconds)
        return;
    const f32 keep = carried(t / seconds), drift = drifted(t, std::min(seconds, momentum_seconds));
    const std::size_t n = std::min(offset.size(), pose.joints.size());
    for (std::size_t j = 0; j < n; ++j) {
        const Joint &o = offset[j], &r = rate[j];
        JointPose3D& p = pose.joints[j];
        p.translation = p.translation + o.translation * keep + r.translation * drift;
        p.scale = p.scale + o.scale * keep + r.scale * drift;
        Vec3f by = r.rotation * drift;
        if (const f32 angle = length(o.rotation); angle > 1e-5f) {
            // Never past the pose that was left. The new clip may have moved to that side by itself since: with all of
            // the offset still on it, a knee would bend backwards.
            const Vec3f axis = o.rotation * (1.0f / angle);
            f32 gap = dot(rotation_vector(left.joints[j].rotation * p.rotation.conjugate()), axis);
            if (gap < angle - pi)
                gap += 2.0f * pi; // more than half a turn, seen from the other side
            by = by + axis * std::clamp(gap, 0.0f, angle * keep);
        }
        p.rotation = (turned_by(by) * p.rotation).normalized();
    }
}

void AnimationPlayer3D::Carry::apply(Morphs& weights) const {
    if (!(seconds > 0.0f) || morphs.empty())
        return;
    const f32 keep = carried(elapsed / seconds);
    if (weights.size() < morphs.size())
        weights.resize(morphs.size());
    for (std::size_t p = 0; p < morphs.size(); ++p) {
        if (weights[p].empty())
            weights[p].assign(morphs[p].size(), 0.0f);
        for (std::size_t t = 0; t < std::min(weights[p].size(), morphs[p].size()); ++t)
            weights[p][t] += morphs[p][t] * keep;
    }
}

void AnimationPlayer3D::Carry::add_motion(RootMotion3D& motion, f32 dt) const {
    if (!(seconds > 0.0f))
        return;
    const f32 from = elapsed / seconds, to = std::min((elapsed + dt) / seconds, 1.0f);
    const f32 share = seconds * (carried_after(from) - carried_after(to));
    motion.translation = motion.translation + travel * share;
    motion.rotation = (turned_by(turn * share) * motion.rotation).normalized();
}

void AnimationPlayer3D::Carry::advance(f32 dt) {
    elapsed += dt;
    if (elapsed >= seconds)
        elapsed = seconds = 0.0f;
}

void AnimationPlayer3D::cut_base(Playing next) {
    _base = std::move(next);
    _fading = false;
    _from_frozen = false;
    _base_carry.seconds = 0.0f;
    _cut = true;
}

void AnimationPlayer3D::switch_base(Playing next, f32 seconds) {
    if (!_skeleton || !(seconds > 0.0f) ||
        (!_base.clip && _base.blend.empty() && !_fading && !(_base_carry.seconds > 0.0f))) {
        cut_base(std::move(next));
        return;
    }
    // Both pictures now, and a moment later were each to play on: how far apart they are, and how that changes. Taken
    // from the clips and not from the last poses shown, so that a cut just before is not mistaken for speed.
    const auto root = [&] {
        RootMotion3D m = base_motion(now(_base), now(_from), moment);
        _base_carry.add_motion(m, moment);
        return m;
    };
    sample_base(0.0f, _was);
    sample_base(moment, _was_next);
    sample_base_morphs(_morph_was);
    const RootMotion3D was = _root_motion ? root() : RootMotion3D{};
    _base = std::move(next);
    _fading = false;
    _from_frozen = false;
    _base_carry.elapsed = _base_carry.seconds = 0.0f;
    sample_base(0.0f, _is);
    _base_carry.measure(_was, _is);
    sample_base(moment, _is);
    _base_carry.measure_rate(_was_next, _is, moment);
    sample_base_morphs(_morph_reference);
    _base_carry.measure_morphs(_morph_was, _morph_reference);
    const RootMotion3D is = _root_motion ? root() : RootMotion3D{};
    _base_carry.travel = (was.translation - is.translation) * (1.0f / moment);
    _base_carry.turn = (rotation_vector(was.rotation) - rotation_vector(is.rotation)) * (1.0f / moment);
    _base_carry.seconds = seconds;
}

void AnimationPlayer3D::play(const AnimClip3D* clip, bool loop, f32 time) {
    cut_base(Playing{clip, time, _base.speed, loop, {}, 0.0f});
}

void AnimationPlayer3D::play_blend(std::span<const BlendPoint3D> points, const BlendPlayback3D& playback) {
    cut_base(blend_of(points, playback));
}

void AnimationPlayer3D::transition_to(const AnimClip3D* clip, f32 seconds, bool loop, f32 time) {
    switch_base(Playing{clip, time, _base.speed, loop, {}, 0.0f}, seconds);
}

void AnimationPlayer3D::transition_to_blend(std::span<const BlendPoint3D> points, const BlendPlayback3D& playback,
                                            f32 seconds) {
    switch_base(blend_of(points, playback), seconds);
}

void AnimationPlayer3D::crossfade_to(const AnimClip3D* clip, f32 seconds, bool loop, f32 time) {
    if (!(seconds > 0.0f) || ((!_base.clip && _base.blend.empty()) && !_fading)) {
        play(clip, loop, time);
        return;
    }
    if (_fading) {
        // A fade in the middle of another: the picture now, held, fades out, so nothing jumps.
        _frozen = _pose;
        _frozen_morphs = _morphs;
        _from_frozen = true;
        _base_carry.seconds = 0.0f; // it is in that picture
    } else {
        _from = _base;
        _from_frozen = false;
    }
    _base = Playing{clip, time, _base.speed, loop, {}, 0.0f};
    _fading = true;
    _fade_elapsed = 0.0f;
    _fade_seconds = seconds;
}

void AnimationPlayer3D::crossfade_to_blend(std::span<const BlendPoint3D> points, f32 parameter, f32 seconds, bool loop,
                                           f32 phase) {
    if (!(seconds > 0.0f) || ((!_base.clip && _base.blend.empty()) && !_fading)) {
        play_blend(points, parameter, loop, phase);
        return;
    }
    if (_fading) {
        _frozen = _pose;
        _frozen_morphs = _morphs;
        _from_frozen = true;
        _base_carry.seconds = 0.0f; // it is in that picture
    } else {
        _from = _base;
        _from_frozen = false;
    }
    _base = blend_of(points, {.parameter = parameter, .loop = loop, .phase = phase});
    _fading = true;
    _fade_elapsed = 0.0f;
    _fade_seconds = seconds;
}

void AnimationPlayer3D::set_blend_parameter(f32 parameter, f32 across) {
    if (!_base.blend.empty()) {
        _base.parameter = parameter;
        _base.across = across;
    }
}

bool AnimationPlayer3D::finished() const {
    if (_base.loop || (!_base.clip && _base.blend.empty()))
        return false;
    const f32 end = _base.blend.empty() ? _base.clip->duration : 1.0f;
    return _base.speed < 0.0f ? _base.time <= 0.0f : _base.time >= end;
}

AnimationPlayer3D::Layer& AnimationPlayer3D::layer(u32 index) {
    if (_layers.size() <= index) {
        _layers.resize(index + 1);
    }
    return _layers[index];
}

void SteadySpeed3D::follow(Vec3f speed, f32 dt) {
    const f32 fades = std::exp(-dt / 0.4f);
    changed = changed * fades + (speed - last);
    bumped = bumped * fades + length(speed - last);
    last = speed;
    // The more of its changes are undone again, the more it goes by its mean, and that by what was longer ago.
    const f32 share = bumped > 1e-6f ? std::clamp(1.0f - length(changed) / bumped, 0.0f, 1.0f) : 0.0f;
    const f32 undone = share * share * (3.0f - 2.0f * share);
    mean = speed + (mean - speed) * std::exp(-dt / (0.05f + 0.25f * undone));
    now = speed + (mean - speed) * undone;
    ahead = ahead * fades + (now - speed) * dt;
    if (length(ahead) > 0.2f) { // (no stair makes as much of a difference)
        mean = speed;
        ahead = {};
    }
    // (All of it when it is next to that: at a pace of next to nothing, a foot would hang in the air for good.)
    if (length(mean - speed) * undone < 0.05f)
        now = speed;
}

void AnimationPlayer3D::ease(Playing& p, f32 dt) {
    // A spring that does not swing: what it shows is an average of what the parameters were, never beyond them.
    const f32 pull = p.ease_seconds > 0.0f ? 2.0f / p.ease_seconds : 0.0f, left = std::exp(-pull * dt);
    bool there = true;
    const auto follow = [&](f32& shown, f32& pace, f32 to) {
        const f32 off = shown - to, push = pace + off * pull;
        shown = to + (off + push * dt) * left;
        pace = (pace - push * pull * dt) * left;
        there = there && std::fabs(shown - to) < 1e-5f && std::fabs(pace) < 1e-4f;
    };
    if (pull > 0.0f) {
        follow(p.shown.x, p.easing.x, p.across);
        follow(p.shown.y, p.easing.y, p.parameter);
    }
    if (there) {
        p.shown = {p.across, p.parameter};
        p.easing = {};
    }
    if (p.match_speed)
        p.pace.follow({p.across, 0.0f, p.parameter}, dt);
}

AnimationPlayer3D::Clock AnimationPlayer3D::after(const Playing& p, f32 dt) {
    if (!p.blend.empty()) {
        // A blend's time is a phase: it advances by the time over the duration blended at the parameter now.
        const Mix mix = mix_of(p);
        Clock at = now(p);
        for (const ClipShare& s : mix.shown())
            if (p.match_speed && !s.clip->gait) {
                at.standing = clip_time(*s.clip, p.standing + dt * p.speed, p.loop);
                break;
            }
        if (!(mix.cycle > 0.0f)) {
            at.time = 0.0f;
            return at;
        }
        if (p.match_speed && p.strides && p.loop &&
            std::ranges::none_of(mix.shown(), [](const ClipShare& s) { return bool(s.clip->gait); })) {
            // It stands, and the next to walk of its clips waits where it starts a step.
            const AnimClip3D* walk = nullptr;
            for (const BlendPoint3D& point : p.blend)
                if (point.clip->gait && (!walk || point.clip->gait.speed() < walk->gait.speed()))
                    walk = point.clip;
            constexpr f32 hair = 1e-4f; // (of a loop of it, for it to stay there)
            const f32 now = f32(loops_into(p, *walk, at)), loop = f32(walk->gait.strides) / f32(p.strides);
            f32 wait = 1.0f;
            for (const ClipGait3D::Step& s : walk->gait.steps)
                wait = std::min(wait, wrapped(s.up + first_step * wrapped(s.down - s.up) - now + hair));
            at.time = wrapped(p.time + (wait - hair) * loop);
            return at;
        }
        const f32 phase = p.time + dt * p.speed / mix.cycle;
        at.time = p.loop ? phase - std::floor(phase) : std::clamp(phase, 0.0f, 1.0f);
        return at;
    }
    if (!p.clip)
        return now(p);
    if (!(p.clip->duration > 0.0f))
        return {};
    const f32 time = p.time + dt * p.speed;
    return {p.loop ? clip_time(*p.clip, time, true) : std::clamp(time, 0.0f, p.clip->duration)};
}

void AnimationPlayer3D::sample(const Playing& p, Clock at, Pose3D& out, Pose3D& second) const {
    if (!p.blend.empty()) {
        // Each clip at the same phase of its own length, or of its own stride; (for a looped phase of exactly 1 the
        // clip's end, as the wrap leaves 0).
        const Mix shares = mix_of(p);
        // Turning joints half way between two clips' does not put the feet half way between theirs: a leg that is ahead
        // in one and behind in the other comes out straight, through the ground. So each leg is bent to where its
        // ankle, knee and foot are on average, and a foot on the ground in both clips is on the ground.
        const AnimClip3D* walks = nullptr;
        for (const ClipShare& s : shares.shown())
            if (shares.count > 1 && s.clip->gait && std::ranges::min(s.clip->gait.legs[0]) >= 0 &&
                std::ranges::min(s.clip->gait.legs[1]) >= 0)
                walks = s.clip;
        std::array<LegPose, 2> legs;
        f32 weight = 0.0f;
        for (const ClipShare& s : shares.shown()) {
            Pose3D& to = weight > 0.0f ? second : out;
            const f32 time = f32(loops_into(p, *s.clip, at) * s.clip->duration);
            sample_clip(*s.clip, *_skeleton, time, p.loop, to);
            if (p.match_speed && !_root_motion && length_squared(s.clip->gait.travel) > 0.0f) {
                // The game moves the character at that speed: the clip walks on the spot.
                const i32 root = _skeleton->root_joint();
                const f32 gone = clip_time(*s.clip, time, p.loop) / s.clip->duration;
                Vec3f& place = to.joints[static_cast<std::size_t>(root)].translation;
                place = place - _skeleton->root_transform.inverse().apply_vector(s.clip->gait.travel * gone);
            }
            weight += s.weight;
            const f32 share = s.weight / weight;
            for (u32 f = 0; f < 2 && walks; ++f) {
                const LegPose now = leg_in(*_skeleton, to, walks->gait.legs[f]);
                for (u32 i = 0; i < 3; ++i) {
                    legs[f].at[i] = mix(legs[f].at[i], now.at[i], share);
                    legs[f].turn[i] = nlerp(legs[f].turn[i], now.turn[i], share);
                }
            }
            if (&to == &second)
                blend_poses(out, second, share, out);
        }
        for (u32 f = 0; f < 2 && walks; ++f)
            bend_leg(*_skeleton, out, walks->gait.legs[f], legs[f]);
    } else if (p.clip) {
        sample_clip(*p.clip, *_skeleton, at.time, p.loop, out);
    } else {
        out.joints = _skeleton->rest;
    }
}

f32 AnimationPlayer3D::fade_weight(f32 ahead) const {
    return _fade_seconds > 0.0f ? std::clamp((_fade_elapsed + ahead) / _fade_seconds, 0.0f, 1.0f) : 1.0f;
}

void AnimationPlayer3D::sample_base(f32 ahead, Pose3D& out) {
    const auto at = [ahead](const Playing& p) { return ahead > 0.0f ? after(p, ahead) : now(p); };
    sample(_base, at(_base), out, _scratch2);
    if (_fading) {
        if (!_from_frozen)
            sample(_from, at(_from), _scratch, _scratch2);
        blend_poses(_from_frozen ? _frozen : _scratch, out, fade_weight(ahead), out);
    }
    _base_carry.apply(out, ahead);
    if (_root_motion)
        remove_root_motion(out, *_skeleton, _axes);
}

void AnimationPlayer3D::sample_picture(f32 ahead, Pose3D& out) {
    sample_base(ahead, out);
    for (const Layer& layer : _layers) {
        if (!layer.clip || layer.weight == 0.0f)
            continue;
        const Playing p{layer.clip, layer.time, layer.speed, layer.loop, {}, 0.0f};
        sample(p, ahead > 0.0f ? after(p, ahead) : now(p), _scratch, _scratch2);
        if (layer.additive) {
            sample_clip(*layer.clip, *_skeleton, 0.0f, layer.loop, _reference);
            apply_additive(out, _scratch, _reference, layer.mask, layer.weight);
        } else {
            blend_masked(out, _scratch, layer.mask, layer.weight);
        }
    }
    _layer_carry.apply(out, ahead);
    for (const Action& action : _actions) {
        if (action.shown()) {
            // (Held where it is while it fades out.)
            const f32 on = action.status == ActionStatus3D::Playing ? ahead * action.options.speed : 0.0f;
            sample_clip(*action.clip, *_skeleton, action.time + on, false, _scratch);
            if (action.options.additive) {
                sample_clip(*action.clip, *_skeleton, 0, false, _reference);
                apply_additive(out, _scratch, _reference, action.mask, action.weight);
            } else {
                blend_masked(out, _scratch, action.mask, action.weight);
            }
        }
        action.carry.apply(out, ahead);
    }
}

void AnimationPlayer3D::look_before() {
    sample_picture(0.0f, _was);
    sample_picture(moment, _was_next);
}

void AnimationPlayer3D::look_after(Carry& carry, f32 seconds) {
    sample_picture(0.0f, _is);
    carry.measure(_was, _is);
    sample_picture(moment, _is);
    carry.measure_rate(_was_next, _is, moment);
    // The weights shown stay as they are until the next update.
    _morph_was = _morphs;
    compose_morphs();
    carry.measure_morphs(_morph_was, _morphs);
    _morphs.swap(_morph_was);
    carry.elapsed = 0.0f;
    carry.seconds = seconds;
}

void AnimationPlayer3D::begin_change() {
    if (!_skeleton)
        return;
    look_before();
    _layer_carry.elapsed = _layer_carry.seconds = 0.0f;
}

void AnimationPlayer3D::end_change(f32 seconds) {
    if (_skeleton && seconds > 0.0f && !_cut)
        look_after(_layer_carry, seconds);
}

RootMotion3D AnimationPlayer3D::motion(const Playing& p, Clock at, f32 dt) const {
    RootMotion3D m;
    const f32 time = at.time;
    if (!p.blend.empty()) {
        // A blend: each of its clips' motion over the same span of phase, mixed as the pictures are.
        const Mix mixed = mix_of(p);
        const f32 to = time + (mixed.cycle > 0.0f ? dt * p.speed / mixed.cycle : 0.0f);
        const Clock end{p.loop ? to : std::clamp(to, 0.0f, 1.0f), at.standing + dt * p.speed};
        f32 weight = 0.0f;
        for (const ClipShare& s : mixed.shown()) {
            const auto seconds = [&](Clock t) { return f32(loops_into(p, *s.clip, t) * s.clip->duration); };
            const RootMotion3D own = extract_root_motion(*s.clip, *_skeleton, seconds(at), seconds(end), p.loop, _axes);
            weight += s.weight;
            m.translation = mix(m.translation, own.translation, s.weight / weight);
            m.rotation = nlerp(m.rotation, own.rotation, s.weight / weight);
        }
    } else if (p.clip) {
        // A clip that wraps carries on past the end, or before the start at a negative speed (extract_root_motion wraps
        // either way when the clip loops); one that does not stops there.
        const f32 to = time + dt * p.speed;
        m = extract_root_motion(*p.clip, *_skeleton, time, p.loop ? to : std::clamp(to, 0.0f, p.clip->duration), p.loop,
                                _axes);
    }
    return m;
}

RootMotion3D AnimationPlayer3D::base_motion(Clock base, Clock from, f32 dt) const {
    RootMotion3D m = motion(_base, base, dt);
    if (_fading && !_from_frozen) {
        const RootMotion3D old = motion(_from, from, dt);
        m.translation = mix(old.translation, m.translation, fade_weight(0.0f));
        m.rotation = nlerp(old.rotation, m.rotation, fade_weight(0.0f));
    }
    return m;
}

namespace {
std::atomic<u64> next_action_token{1};
ActionToken3D action_token() {
    auto next = next_action_token.load(std::memory_order_relaxed);
    while (next != std::numeric_limits<u64>::max())
        if (next_action_token.compare_exchange_weak(next, next + 1, std::memory_order_relaxed))
            return {next};
    return {}; // never recycle an identity
}
} // namespace

ActionToken3D AnimationPlayer3D::play_action(const AnimClip3D* clip, const ActionPlayback3D& o, ActionStart3D start) {
    if (!_skeleton || !clip || !std::isfinite(clip->duration) || clip->duration <= 0 || !std::isfinite(o.speed) ||
        o.speed <= 0 || !std::isfinite(o.weight) || o.weight <= 0 || o.weight > 1 || !std::isfinite(o.fade_in) ||
        o.fade_in < 0 || !std::isfinite(o.fade_out) || o.fade_out < 0 || o.mask_joint < -1 ||
        o.mask_joint >= i32(_skeleton->joint_count()) || o.slot >= _actions.size() ||
        (start == ActionStart3D::IfIdle && _actions[o.slot].busy()))
        return {};
    const auto token = action_token();
    if (!token)
        return {};
    Action& a = _actions[o.slot];
    // Over an action that still shows, straight from its picture to the new one: through the base in between, an arm
    // would drop and rise again.
    const bool over = a.shown() && o.fade_in > 0;
    if (over)
        look_before();
    if (over || !(o.fade_in > 0))
        a.carry.elapsed = a.carry.seconds = 0.0f;
    if (o.mask_joint >= 0)
        a.mask.set_subtree(*_skeleton, o.mask_joint, 1, o.include_root);
    else
        a.mask.weights.clear();
    a.clip = clip;
    a.options = o;
    a.token = token;
    a.status = ActionStatus3D::Playing;
    a.time = a.fade_elapsed = a.fade_weight = 0;
    a.elapsed = over ? o.fade_in : 0;
    a.weight = over || !(o.fade_in > 0) ? o.weight : 0;
    if (over)
        look_after(a.carry, std::max(o.fade_in, replace_seconds));
    return token;
}

const AnimationPlayer3D::Action* AnimationPlayer3D::find_action(ActionToken3D token) const {
    const auto found = std::ranges::find(_actions, token, &Action::token);
    return token && found != _actions.end() ? &*found : nullptr;
}
ActionStatus3D AnimationPlayer3D::action_status(ActionToken3D token) const {
    if (!token)
        return ActionStatus3D::None;
    const Action* action = find_action(token);
    return action ? action->status : ActionStatus3D::Superseded;
}
bool AnimationPlayer3D::action_event_valid(ActionToken3D token) const {
    const auto status = action_status(token);
    return status == ActionStatus3D::Playing || status == ActionStatus3D::Finishing ||
           status == ActionStatus3D::Completed;
}
bool AnimationPlayer3D::cancel_action(ActionToken3D token, f32 seconds) {
    const Action* found = find_action(token);
    if (!found || found->status == ActionStatus3D::None || !std::isfinite(seconds) || (seconds < 0 && seconds != -1) ||
        found->status == ActionStatus3D::Cancelled)
        return false;
    Action& a = _actions[found->options.slot];
    if (seconds < 0)
        seconds = a.options.fade_out;
    a.status = ActionStatus3D::Cancelled;
    a.fade_elapsed = 0;
    a.fade_weight = a.weight;
    a.options.fade_out = seconds;
    if (seconds <= 0 || a.weight <= 0) {
        a.weight = 0;
        a.clip = nullptr;
    }
    if (seconds <= 0)
        a.carry.elapsed = a.carry.seconds = 0.0f;
    return true;
}
void AnimationPlayer3D::Action::advance(f32 dt) {
    carry.advance(dt);
    if (!clip)
        return;
    if (status == ActionStatus3D::Playing) {
        const double remaining = std::max(0.0, double(clip->duration - time) / options.speed);
        const f32 playing_dt = f32(std::min(double(dt), remaining));
        time = std::min(clip->duration, time + playing_dt * options.speed);
        elapsed += playing_dt;
        weight = options.weight * (options.fade_in > 0 ? std::clamp(elapsed / options.fade_in, 0.f, 1.f) : 1.f);
        if (double(dt) < remaining && time < clip->duration)
            return;
        time = clip->duration;
        status = ActionStatus3D::Finishing;
        fade_weight = weight;
        fade_elapsed = f32(std::max(0.0, double(dt) - remaining));
    } else
        fade_elapsed += dt;
    if (status == ActionStatus3D::Finishing || status == ActionStatus3D::Cancelled) {
        const float fraction = options.fade_out > 0 ? std::clamp(fade_elapsed / options.fade_out, 0.f, 1.f) : 1.f;
        weight = fade_weight * (1 - fraction);
        if (fraction >= 1 || fade_weight <= 0) {
            if (status == ActionStatus3D::Finishing)
                status = ActionStatus3D::Completed;
            clip = nullptr;
            weight = 0;
        }
    }
}

void AnimationPlayer3D::update(f32 dt) {
    AnimationEventBatch3D ignored;
    update(dt, {}, ignored);
}

void AnimationPlayer3D::update(f32 dt, std::span<const ClipEventTrack3D> tracks, AnimationEventBatch3D& events) {
    events.clear();
    if (!std::isfinite(dt) || dt < 0 || !std::isfinite(_base.speed)) {
        _delta = {};
        return;
    }
    if (!_skeleton) {
        return;
    }
    _delta = {};
    ease(_base, dt);
    std::array<double, AnimationEventBatch3D::capacity> distances{};
    double total = 0;
    const auto gather = [&](const AnimClip3D* source, double before, double after, double span, bool loop,
                            ActionToken3D token) {
        if (!source || !std::isfinite(before) || !std::isfinite(after) || span <= 0)
            return;
        if (loop) {
            const double cycle = std::floor(before);
            before -= cycle;
            after -= cycle;
        } else {
            before = std::clamp(before, 0.0, 1.0);
            after = std::clamp(after, 0.0, 1.0);
        }
        const bool forward = after > before;
        for (const auto& track : tracks) {
            if ((track.clip != source->name && !(track.footsteps && track.clip.empty())) ||
                (token ? track.source == MarkerSource3D::Base : track.source == MarkerSource3D::Action))
                continue;
            const size_t given = track.markers.empty() ? 0
                                 : track.footsteps     ? source->gait.steps.size()
                                                       : track.markers.size();
            for (size_t i = 0; i < given; ++i) {
                const ClipGait3D::Step* step = track.footsteps ? &source->gait.steps[i] : nullptr;
                const auto& marker = track.markers[step ? step->foot % track.markers.size() : i];
                const double phase = step ? step->down : marker.phase;
                if (!std::isfinite(phase) || phase < 0 || phase >= 1 || after == before)
                    continue;
                double first = phase, count = 0;
                if (loop) {
                    first += forward ? std::floor(before - phase) + 1 : std::ceil(before - phase) - 1;
                    count = forward ? std::floor(after - phase) - std::floor(before - phase)
                                    : std::ceil(before - phase) - std::ceil(after - phase);
                } else
                    count = forward ? (phase > before && phase <= after) : (phase < before && phase >= after);
                if (count <= 0)
                    continue;
                total += count;
                for (u32 n = 0; n < AnimationEventBatch3D::capacity && double(n) < count; ++n) {
                    const double distance = std::abs(first + (forward ? double(n) : -double(n)) - before) / span;
                    u32 at = 0;
                    while (at < events.count && distances[at] <= distance)
                        ++at;
                    if (at >= AnimationEventBatch3D::capacity)
                        break;
                    const u32 last = std::min(events.count, u32(AnimationEventBatch3D::capacity - 1));
                    for (u32 i = last; i > at; --i) {
                        events.entries[i] = events.entries[i - 1];
                        events.actions[i] = events.actions[i - 1];
                        distances[i] = distances[i - 1];
                    }
                    events.entries[at] = &marker.event;
                    events.actions[at] = token;
                    distances[at] = distance;
                    events.count = std::min(events.count + 1, u32(AnimationEventBatch3D::capacity));
                }
            }
        }
    };
    const bool suppress_base =
        std::ranges::any_of(_actions, [](const Action& a) { return a.busy() && !a.options.base_events; });
    if (!tracks.empty() && !suppress_base) {
        const AnimClip3D* source = _base.clip;
        if (!_base.blend.empty()) {
            const Mix mix = mix_of(_base);
            const auto strongest = [&](bool walking) {
                const ClipShare* most = nullptr;
                for (const ClipShare& s : mix.shown())
                    if ((!walking || s.clip->gait) && (!most || s.weight >= most->weight))
                        most = &s;
                return most;
            };
            source = strongest(false)->clip;
            // Slow steps are little in the picture, and still steps.
            if (const ClipShare* walk = strongest(true);
                _base.match_speed && !source->gait && walk && walk->weight >= .2f)
                source = walk->clip;
            const f32 next = _base.time + (mix.cycle > 0 ? dt * _base.speed / mix.cycle : 0.0f);
            const double before = loops_into(_base, *source, now(_base));
            double after = loops_into(_base, *source, {next, _base.standing + dt * _base.speed});
            if (!std::isfinite(after))
                after = before + double(dt) * _base.speed / mix.cycle;
            gather(source, before, after, std::abs(after - before), _base.loop, {});
        } else if (source && std::isfinite(source->duration) && source->duration > 0) {
            const double duration = source->duration, before = double(_base.time) / duration;
            const f32 next = _base.time + dt * _base.speed;
            const double after =
                std::isfinite(next) ? double(next) / duration : before + double(dt) * _base.speed / duration;
            gather(source, before, after, std::abs(after - before), _base.loop, {});
        }
    }
    for (const Action& a : _actions) {
        if (tracks.empty() || a.status != ActionStatus3D::Playing || !a.clip)
            continue;
        const double duration = a.clip->duration, before = a.time / duration,
                     span = double(dt) * a.options.speed / duration;
        const f32 next = a.time + dt * a.options.speed;
        gather(a.clip, before, std::isfinite(next) ? double(next) / duration : before + span, span, false, a.token);
    }
    events.dropped = u32(std::min(std::max(0.0, total - events.count), double(std::numeric_limits<u32>::max())));
    const Clock base_before = now(_base), from_before = now(_from);
    advance(_base, dt);
    if (_fading) {
        advance(_from, dt);
        _fade_elapsed += dt;
    }
    for (Layer& layer : _layers)
        if (layer.clip)
            layer.time = after(Playing{layer.clip, layer.time, layer.speed, layer.loop, {}, 0.0f}, dt).time;
    for (Action& action : _actions)
        action.advance(dt);
    // Root motion of the base layer: the clip's own motion between the times, faded like the pictures are.
    if (_root_motion) {
        _delta = base_motion(base_before, from_before, dt);
        _base_carry.add_motion(_delta, dt);
    }
    _base_carry.advance(dt);
    _layer_carry.advance(dt);
    if (dt > 0.0f)
        std::swap(_previous, _pose);
    sample_picture(0.0f, _pose);
    if (_cut) {
        _previous = _pose;
        _cut = false;
    }
    if (_fading && fade_weight(0.0f) >= 1.0f) {
        _fading = false;
        _from_frozen = false;
    }
    compose_morphs();
    if (!_morph_rest.empty()) {
        _morph_absolute = _morphs;
        for (std::size_t p = 0; p < std::min(_morph_absolute.size(), _morph_rest.size()); ++p)
            for (std::size_t t = 0; t < std::min(_morph_absolute[p].size(), _morph_rest[p].size()); ++t)
                _morph_absolute[p][t] += _morph_rest[p][t];
    }
}

void AnimationPlayer3D::sample_morphs(const Playing& p, Morphs& out) const {
    for (auto& part : out)
        part.clear();
    std::vector<f32> weights;
    const auto add = [&](const AnimClip3D& clip, f32 time, f32 share) {
        for (const MorphChannel3D& channel : clip.morphs) {
            sample_morph_channel(channel, clip_time(clip, time, p.loop), weights);
            for (const u32 part : channel.parts) {
                if (out.size() <= part)
                    out.resize(part + 1);
                auto& to = out[part];
                if (to.empty())
                    to.assign(weights.size(), 0.0f);
                for (std::size_t t = 0; t < std::min(to.size(), weights.size()); ++t) {
                    const f32 rest =
                        part < _morph_rest.size() && t < _morph_rest[part].size() ? _morph_rest[part][t] : 0;
                    to[t] += (weights[t] - rest) * share;
                }
            }
        }
    };
    if (!p.blend.empty()) {
        const Mix mix = mix_of(p);
        for (const ClipShare& s : mix.shown())
            add(*s.clip, f32(loops_into(p, *s.clip, now(p)) * s.clip->duration), s.weight);
    } else if (p.clip) {
        add(*p.clip, p.time, 1.0f);
    }
}

namespace {
bool has_morphs(const AnimClip3D* clip) {
    return clip && !clip->morphs.empty();
}
// A crossfade returns unkeyed parts to rest. A layer only changes parts it keys.
void mix_morphs(std::vector<std::vector<f32>>& to, const std::vector<std::vector<f32>>& from, f32 share,
                bool overlay) {
    if (to.size() < from.size())
        to.resize(from.size());
    for (std::size_t p = 0; p < to.size(); ++p) {
        if (p >= from.size() || from[p].empty()) {
            if (!overlay)
                for (f32& weight : to[p])
                    weight *= 1.0f - share;
            continue;
        }
        if (to[p].empty())
            to[p].assign(from[p].size(), 0.0f);
        for (std::size_t t = 0; t < std::min(to[p].size(), from[p].size()); ++t)
            to[p][t] += (from[p][t] - to[p][t]) * share;
    }
}
} // namespace

void AnimationPlayer3D::sample_base_morphs(Morphs& out) {
    sample_morphs(_base, out);
    // (update() has ended a fade that reached its end: _fading is false then.)
    if (_fading) {
        if (_from_frozen)
            _morph_scratch = _frozen_morphs;
        else
            sample_morphs(_from, _morph_scratch);
        // The old weights mixed in by what is left of the fade.
        mix_morphs(out, _morph_scratch, 1.0f - fade_weight(0.0f), false);
    }
    _base_carry.apply(out);
}

void AnimationPlayer3D::compose_morphs() {
    // Nothing to do (and nothing kept) unless a playing clip moves morph weights.
    const auto carries = [](const Carry& c) { return c.seconds > 0.0f && !c.morphs.empty(); };
    bool any = has_morphs(_base.clip) || carries(_base_carry) || carries(_layer_carry) ||
               (_fading && (_from_frozen ? !_frozen_morphs.empty() : has_morphs(_from.clip)));
    for (const Action& action : _actions)
        any = any || has_morphs(action.clip) || carries(action.carry);
    for (const BlendPoint3D& point : _base.blend)
        any = any || has_morphs(point.clip);
    for (const BlendPoint3D& point : _from.blend)
        any = any || (_fading && !_from_frozen && has_morphs(point.clip));
    for (const Layer& layer : _layers)
        any = any || has_morphs(layer.clip);
    if (!any) {
        _morphs.clear();
        return;
    }
    sample_base_morphs(_morphs);
    const auto overlay = [&](const AnimClip3D* clip, f32 time, bool loop, f32 weight, bool additive) {
        if (!has_morphs(clip) || !(weight > 0.0f))
            return;
        sample_morphs(Playing{clip, time, 1.0f, loop, {}, 0.0f}, _morph_scratch);
        if (!additive) {
            mix_morphs(_morphs, _morph_scratch, weight, true);
            return;
        }
        sample_morphs(Playing{clip, 0.0f, 1.0f, loop, {}, 0.0f}, _morph_reference);
        if (_morphs.size() < _morph_scratch.size())
            _morphs.resize(_morph_scratch.size());
        for (std::size_t p = 0; p < _morph_scratch.size(); ++p) {
            if (_morph_scratch[p].empty())
                continue;
            if (_morphs[p].empty())
                _morphs[p].assign(_morph_scratch[p].size(), 0.0f);
            const std::size_t n = std::min({_morphs[p].size(), _morph_scratch[p].size(), _morph_reference[p].size()});
            for (std::size_t t = 0; t < n; ++t)
                _morphs[p][t] += (_morph_scratch[p][t] - _morph_reference[p][t]) * weight;
        }
    };
    for (const Layer& layer : _layers)
        overlay(layer.clip, layer.time, layer.loop, layer.weight, layer.additive);
    _layer_carry.apply(_morphs);
    for (const Action& action : _actions) {
        overlay(action.clip, action.time, false, action.weight, action.options.additive);
        action.carry.apply(_morphs);
    }
}

void AnimationPlayer3D::joint_matrices(std::vector<Mat4f>& out) const {
    if (_skeleton) {
        compute_joint_matrices(*_skeleton, _pose, out);
    } else {
        out.clear();
    }
}

void AnimationPlayer3D::joint_matrices(std::span<Mat4f> out) const {
    if (_skeleton) {
        compute_joint_matrices(*_skeleton, _pose, out);
    }
}

} // namespace kin
