#include <algorithm>
#include <array>
#include <cmath>
#include <kin/render3d/ik3d.hpp>
#include <limits>
#include <numbers>
#include <span>
#include <vector>

// Where the feet go on ground that is not the flat floor their clips were made on (plan_foot_placement in
// kin/render3d/ik3d.hpp). What stands on the ground is the ball of a foot: the heel comes up around it. What is kept
// between frames is kept in the world, where the ground is; the maths is done in the model's space.

namespace kin {

namespace {

using State = FootPlacementState3D;
using Foot = State::Foot;
using Is = Foot::Is;

constexpr f32 to_radians = std::numbers::pi_v<f32> / 180.0f;

Vec3f translation_of(const Mat4f& m) {
    return {m.m[12], m.m[13], m.m[14]};
}
f32 smoothstep01(f32 x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}
// From 0 to 1 at an even pace, but for a soft start and end.
f32 eased_way(f32 x) {
    constexpr f32 soft = 0.25f;
    const f32 near = std::min(x, 1.0f - x);
    const f32 way = (near < soft ? near * near / (2.0f * soft) : near - 0.5f * soft) / (1.0f - soft);
    return x < 0.5f ? way : 1.0f - way;
}
Quatf turn_about(Vec3f axis, f32 radians) {
    const f32 s = std::sin(radians * 0.5f);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(radians * 0.5f)};
}
// How much of a turn goes about an axis, in radians, the short way.
f32 angle_about(Quatf q, Vec3f axis) {
    const f32 angle = 2.0f * std::atan2(q.x * axis.x + q.y * axis.y + q.z * axis.z, q.w);
    return std::remainder(angle, 2.0f * std::numbers::pi_v<f32>);
}

// `next`, as long as it changes evenly: its pace by no more than `push`, in metres a second each second. What it jumps
// by is eased.
f32 follow(State::Height& h, f32 next, f32 dt, f32 seconds, f32 push) {
    if (dt > 0.0f) {
        const f32 step = next - h.last, give = push * dt * dt;
        const f32 even = std::clamp(step, h.pace * dt - give, h.pace * dt + give);
        h.off = seconds > 0.0f ? (h.off - (step - even)) * std::exp(-dt / seconds) : 0.0f;
        h.pace = even / dt;
        h.last = next;
    }
    return next + h.off;
}

// The mean height from `a` to `b` of a line through points in the order of their x, level before and after them.
f32 mean_height(std::span<const Vec2f> line, f32 a, f32 b) {
    b = std::max(b, a + 1e-4f);
    f32 sum = std::max(std::min(line.front().x, b) - a, 0.0f) * line.front().y +
              std::max(b - std::max(line.back().x, a), 0.0f) * line.back().y;
    for (std::size_t i = 1; i < line.size(); ++i) {
        const Vec2f p = line[i - 1], q = line[i];
        const f32 from = std::clamp(p.x, a, b), to = std::clamp(q.x, a, b);
        if (to > from)
            sum += (to - from) * (p.y + (q.y - p.y) * ((from + to) * 0.5f - p.x) / (q.x - p.x));
    }
    return sum / (b - a);
}

class Planner {
    // A foot as its clips have it, in the model's space.
    struct Clip {
        bool there = false, toed = false, down = true, stands = false;
        Vec3f ankle{}, ball{}; // (the ankle again for a foot without toes)
        Vec3f at{};            // the clips' floor under the ball
        Vec3f heel{};          // from there to under the ankle, for a foot put down flat
        Quatf turn{};
        f32 over = 0.0f; // its lower end over that floor
    };
    // The ground under a foot put down flat: heights over the clips' floor.
    struct Ground {
        f32 rise = 0.0f; // where its ball stands
        Vec3f normal{0.0f, 1.0f, 0.0f}, velocity{};
        f32 spin = 0.0f;               // how fast it turns about up, in radians a second
        std::optional<f32> heel, ball; // under each of its ends
        std::optional<Vec3f> toes;     // the normal under the ball itself
    };
    // Where a foot is along the ground, in the model's space, and how it is turned about up from its clips.
    struct Spot {
        Vec3f at{};
        f32 twist = 0.0f;
    };

    // The parts of a foot that are not joints, by the length from its heel's middle to its ball.
    static constexpr f32 tip = 0.5f;     // from the ball to the tip of the toes
    static constexpr f32 hold = 0.35f;   // what of it has to be on a stair to stand on it; the heel behind its middle
    static constexpr f32 beyond = 0.25f; // what there has to be of a stair past the ball, going down
    static constexpr f32 falls = 0.7f;   // how far down the ground is looked for, a metre from the body
    static constexpr f32 commits = 0.9f; // the part of its way from which a foot comes down where it was going to
    static constexpr f32 fastest = 8.0f; // how fast it goes when it is sent elsewhere all the same, in metres a second

    // How far down the hips of a body that goes bend its legs for a foot to reach its ground, by the length of a leg.
    static constexpr f32 crouches = 0.17f;

    const Skeleton3D& _sk;
    std::span<const Mat4f> _joints;
    std::span<const FootLeg3D> _legs;
    const GroundQuery3D& _ground;
    const FootPlacementOptions3D& _o;
    State& _s;
    const f32 _dt;
    const bool _locking;
    const Mat4f _to_world, _to_model;
    const Quatf _world_turn;
    const Vec3f _up, _up_world;
    const f32 _steep;    // how much the ground may rise under a foot that lies on both of its ends, a metre along
    bool _moves = false; // some ground does, or none is stood on to tell
    std::optional<Vec3f> _under; // the velocity of the ground that a foot stands on
    std::optional<Vec3f> _now;   // the body's, if it is known
    SteadySpeed3D _was;          // its pace as the last frame left it
    std::vector<Clip> _clips;
    std::vector<Vec2f> _line;     // of the ground that the feet go over: how far ahead of the body, and its height
    std::optional<Vec2f> _behind; // the same under the last of the heels that are on it

    f32 height(Vec3f p) const { return dot(p, _up) - _o.ground_level; }
    Vec3f at_height(Vec3f p, f32 h) const { return p + _up * (h - height(p)); }
    Vec3f flat(Vec3f v) const { return v - _up * dot(v, _up); }
    Vec3f level(Vec3f v) const { return v - _up_world * dot(v, _up_world); } // (in the world)
    Vec3f joint(i32 j) const { return translation_of(_joints[static_cast<std::size_t>(j)]); }
    bool is_joint(i32 j) const { return j >= 0 && j < static_cast<i32>(_sk.joint_count()); }

public:
    Planner(const Skeleton3D& sk, std::span<const Mat4f> joints, std::span<const FootLeg3D> legs,
            const GroundQuery3D& ground, const FootPlacementOptions3D& o, State& state, f32 dt, const Mat4f& to_world,
            bool locking)
        : _sk(sk), _joints(joints), _legs(legs), _ground(ground), _o(o), _s(state), _dt(dt), _locking(locking),
          _to_world(to_world), _to_model(to_world.inverse()), _world_turn(rotation_of(to_world)), _up(normalize(o.up)),
          _up_world(normalize(to_world.apply_vector(_up))),
          _steep(std::tan(std::clamp(o.max_tilt_degrees, 0.0f, 80.0f) * to_radians) + 0.02f), _clips(legs.size()) {}

    FootPlan3D plan() {
        FootPlan3D out;
        out.feet.resize(_legs.size());
        begin();
        for (std::size_t i = 0; i < _legs.size(); ++i)
            look(i);
        if (_locking && _dt > 0.0f)
            let_go();
        const Vec3f going = _s.feet.empty() ? Vec3f{} : flat(_to_model.apply_vector(pace(_s.feet.front())));
        const Vec3f ahead = normalize(length(going) > 0.1f ? going : flat({0.0f, 0.0f, 1.0f}));
        for (const bool stands : {true, false}) // (the ones that stand tell how the ground goes)
            for (std::size_t i = 0; i < _legs.size(); ++i)
                if (_clips[i].there && _clips[i].stands == stands)
                    put(i, out.feet[i], ahead);
        out.pelvis_offset = _s.pelvis_offset = pelvis(out);
        for (std::size_t i = 0; i < _legs.size(); ++i)
            if (out.feet[i].grounded)
                out.feet[i] = heel_up(i, out.feet[i], heel_needed(i, out.feet[i], out.pelvis_offset));
        _s.valid = true;
        return out;
    }

private:
    // The body goes on, and the ground that the feet are on may too.
    void begin() {
        const Vec3f body = translation_of(_to_world), gone = body - _s.body;
        if (_s.valid && _dt > 0.0f)
            _now = level(gone) / _dt;
        // Not drawn for a while, or put somewhere else.
        const bool elsewhere = !_s.valid || _s.feet.size() != _legs.size() || _dt > 0.25f ||
                               length(level(gone) - (_s.pace.now + _s.ground_velocity) * _dt) > 0.5f ||
                               std::fabs(dot(gone, _up_world)) > 1.0f;
        if (elsewhere) {
            _s = {};
            _s.feet.resize(_legs.size());
        }
        _s.body = elsewhere || _dt > 0.0f ? body : _s.body;
        _was = _s.pace;
        keep_pace(_s.ground_velocity); // (Whoever goes on like that is on a fast train.)
        if (elsewhere || !(_dt > 0.0f))
            return;
        const f32 climbed = dot(_to_model.apply_vector(gone), _up);
        _s.pelvis.last -= climbed;
        _moves = std::ranges::none_of(_s.feet, [](const Foot& f) { return f.is == Is::Planted; });
        for (Foot& f : _s.feet) {
            f.goes = std::max(std::min(length(pace(f)) / 0.5f, 1.0f), f.goes * std::exp(-_dt / 0.3f));
            _moves = _moves || length_squared(f.velocity) + length_squared(f.to_velocity) > 0.0f;
            const Vec3f rode = carried(f, f.velocity * _dt, (f.lands ? f.to_velocity : f.velocity) * _dt);
            const f32 rose = dot(_to_model.apply_vector(rode), _up);
            f.rise.last += rose - climbed;
            _s.pelvis.last += rose / static_cast<f32>(_s.feet.size());
            f.at = f.at + rode;
            f.turn = (turn_about(_up_world, f.spin * _dt) * f.turn).normalized();
        }
    }
    // The body goes over ground that goes at `ground` now.
    void keep_pace(Vec3f ground) {
        _s.ground_velocity = ground;
        if (_now) {
            _s.pace = _was;
            _s.pace.follow(level(*_now - ground), _dt);
        }
    }
    // The way of a foot in the air goes along with the ground that it left, and its end up and down with the ground
    // there. Returns how far that end went.
    Vec3f carried(Foot& f, Vec3f left, Vec3f there) const {
        there = level(left) + _up_world * dot(there, _up_world);
        f.from = f.from + left;
        for (Vec3f* p : {&f.to, &f.aim})
            *p = *p + there;
        for (Vec3f& edge : f.edges)
            edge = edge + there;
        return there;
    }
    // The ground that a foot in the air left, and that where it comes down, may go faster by now than they did.
    void keep_up(Foot& f) const {
        const auto more = [&](Vec3f there, Vec3f& velocity) {
            const Vec3f at = _to_model.apply(there), was = velocity;
            if (const std::optional<GroundHit3D> hit = cast(at + _up * _o.ray_up, at - _up * _o.ray_down))
                velocity = _to_world.apply_vector(hit->velocity);
            return (velocity - was) * _dt;
        };
        const Vec3f left = more(f.from, f.velocity);
        carried(f, left, f.lands ? more(f.to, f.to_velocity) : left);
    }

    void look(std::size_t i) {
        const FootLeg3D& leg = _legs[i];
        const i32 end = leg.leg.end;
        if (!is_joint(end))
            return;
        Clip& c = _clips[i];
        c.there = true;
        c.toed = is_joint(leg.toe) && leg.toe != end;
        c.ankle = joint(end);
        c.ball = c.toed ? joint(leg.toe) : c.ankle;
        c.turn = rotation_of(_joints[static_cast<std::size_t>(end)]);
        c.at = at_height(c.ball, 0.0f);
        // It points along the ground by its side, which stays level as it tips: in a run its toes are behind its ankle
        // for a while.
        const Vec3f side = cross(c.turn.rotate(rest_turn(end).conjugate().rotate(_up)), c.ball - c.ankle);
        const f32 sole = length(c.ankle - c.ball), drop = leg.foot_height - leg.toe_height;
        if (c.toed)
            c.heel = normalize(cross(_up, side)) * std::sqrt(std::max(sole * sole - drop * drop, 0.0f));
        const f32 heel = height(c.ankle) - leg.foot_height, ball = c.toed ? height(c.ball) - leg.toe_height : heel;
        c.over = std::max(std::min({heel, ball, ball - tip * (heel - ball)}), 0.0f);
        c.down = leg.step ? leg.step->down
                          : c.over <= (_s.feet[i].is == Is::Planted ? _o.lock_release_height : _o.lock_height);
        c.stands = c.down && _s.feet[i].is == Is::Planted;
    }

    // How a joint is turned at rest, in the model's space.
    Quatf rest_turn(i32 joint) const {
        Quatf turn{};
        for (; joint >= 0; joint = _sk.parents[static_cast<std::size_t>(joint)])
            turn = _sk.rest[static_cast<std::size_t>(joint)].rotation * turn;
        return (rotation_of(_sk.root_transform) * turn).normalized();
    }
    // What is first met between two points. (Nothing by a ray that starts inside it, nor by a query that has the height
    // under `from` for an answer whichever way it is asked.)
    std::optional<GroundHit3D> cast(Vec3f from, Vec3f to) const {
        std::optional<GroundHit3D> hit = _ground(from, to);
        if (!hit)
            return hit;
        const Vec3f way = to - from, off = hit->position - from;
        const f32 along = dot(off, way) / std::max(length_squared(way), 1e-12f);
        if (length(off) < 1e-3f || length(off - way * along) > 1e-3f + 0.01f * length(way))
            hit.reset();
        return hit;
    }
    Quatf world_turn(const Clip& c) const { return (_world_turn * c.turn).normalized(); }
    // How fast the body goes over the ground that a foot is on.
    Vec3f pace(const Foot& f) const { return level(_s.pace.now + _s.ground_velocity - f.velocity); }

    // Where a foot is: held in the world, or by its clips and how far it still is from them.
    Spot spot(const Foot& f, const Clip& c) const {
        if (f.is == Is::Stepping || (f.is == Is::Planted && _locking))
            return {at_height(_to_model.apply(f.at), 0.0f),
                    f.is == Is::Stepping ? f.twist
                                         : angle_about((f.turn * world_turn(c).conjugate()).normalized(), _up_world)};
        return {c.at + flat(_to_model.apply_vector(f.shift)), f.twist};
    }
    // How far a held foot is from where its clips have it: 1 is as far as it stays.
    f32 strain(const Foot& f, const Clip& c) const {
        const Spot s = spot(f, c);
        const f32 along = length(s.at - c.at - flat(_to_model.apply_vector(f.fit)));
        return std::max(along / std::max(_o.lock_release_distance, 1e-3f),
                        std::fabs(s.twist) / (std::max(_o.lock_release_degrees, 1.0f) * to_radians));
    }

    // The foot that was left furthest behind takes a step to where its clips have it, while all the others stand.
    void let_go() {
        Foot* worst = nullptr;
        f32 most = 1.0f;
        for (std::size_t i = 0; i < _legs.size(); ++i) {
            Foot& f = _s.feet[i];
            if (!_clips[i].there || f.is == Is::New)
                continue;
            if (f.is != Is::Planted || !_clips[i].down)
                return;
            // Its clips are about to lift it.
            if (_legs[i].step && _legs[i].step->seconds < 0.12f)
                continue;
            // A body that has come to rest gets its feet under it.
            const bool rests = f.since > 0.1f && length(pace(f)) < 0.1f;
            if (const f32 held = strain(f, _clips[i]) * (rests ? 2.0f : 1.0f); held > most) {
                most = held;
                worst = &f;
            }
        }
        if (worst)
            step_out(*worst, _clips[static_cast<std::size_t>(worst - _s.feet.data())]);
    }
    // A foot that stands takes a step of its own.
    void step_out(Foot& f, const Clip& c) {
        f.twist = spot(f, c).twist;
        f.is = Is::Stepping;
        f.from = f.at;
        f.seconds = _o.step_seconds;
        f.progress = 0.0f;
        f.lands = false;
    }

    // What a foot does now, and how far it is on its way.
    void next(std::size_t i) {
        Foot& f = _s.feet[i];
        const Clip& c = _clips[i];
        const auto stand = [&](Spot s) {
            f.is = Is::Planted;
            f.at = _to_world.apply(
                at_height(s.at, height(_to_model.apply(f.lands && f.progress > commits ? f.to : f.at))));
            f.turn = (turn_about(_up_world, s.twist) * world_turn(c)).normalized();
            f.twist = _locking ? 0.0f : s.twist;
            f.since = 0.0f;
            f.lands = false;
        };
        if (f.is == Is::New) {
            stand({c.at, 0.0f});
            if (!c.down)
                f.is = Is::Lifted;
            return;
        }
        if (!(_dt > 0.0f))
            return;
        f.since += _dt;
        if (f.is == Is::Planted && _locking) {
            // Dragged along rather than left behind for good.
            const Spot s = spot(f, c);
            const f32 far = 2.0f * _o.lock_release_distance, round = 1.9f * _o.lock_release_degrees * to_radians;
            if (const Vec3f off = s.at - c.at; length(off) > far)
                f.at = _to_world.apply(at_height(c.at + normalize(off) * far, height(_to_model.apply(f.at))));
            if (std::fabs(s.twist) > round)
                f.turn = (turn_about(_up_world, std::copysign(round, s.twist)) * world_turn(c)).normalized();
        } else if (const f32 off = length_squared(f.shift); f.is == Is::Planted && off > 0.0f) {
            // As its clips slide it back to where they have it, it stays.
            const Vec3f slides = level(_to_world.apply(c.at) + f.shift - f.at);
            f.shift = f.shift * std::clamp(1.0f - dot(slides, f.shift) / off, 0.0f, 1.0f);
        }
        const std::optional<FootStep3D>& step = _legs[i].step;
        if (_locking && f.is != Is::Lifted && !c.down && step &&
            step->seconds < (f.is == Is::Stepping ? f.seconds : 0.5f * _o.step_seconds)) {
            // They put it down again too soon for it to go along: it gets there in its own time.
            if (f.is == Is::Planted)
                step_out(f, c);
        } else if (f.is != Is::Lifted && !c.down) {
            const Spot s = spot(f, c);
            if (f.is == Is::Planted)
                f.from = f.at;
            f.shift = _to_world.apply_vector(s.at - c.at);
            f.twist = s.twist;
            f.is = Is::Lifted;
            f.progress = 0.0f;
            f.lands = false;
        } else if (f.is == Is::Lifted && c.down && _locking && f.progress < commits &&
                   c.over + std::fabs(height(_to_model.apply(f.at)) - height(_to_model.apply(f.from))) >
                       _o.lock_height) {
            // The body stopped or slowed down, and its clips let the foot down from where it is: it ends its step where
            // they have it.
            const Spot s = spot(f, c);
            f.at = _to_world.apply(at_height(s.at, height(_to_model.apply(f.at))));
            f.is = Is::Stepping;
            f.seconds = _o.step_seconds * std::max(1.0f - f.progress, 0.5f);
            f.lands = false;
        } else if (f.is == Is::Lifted && c.down) {
            const Vec3f to = level(f.to - _to_world.apply(c.at));
            if (f.lands && length(to - f.shift) < 0.05f)
                f.shift = to;
            stand(spot(f, c));
        }
        if (f.is == Is::Planted)
            return;
        // All that is still wrong is gone by the time it comes down.
        const bool late = f.lands && f.progress > commits;
        const auto to_go = [&] { return 1.0f - (late ? f.progress : smoothstep01(f.progress)); };
        const f32 before = to_go();
        if (f.is == Is::Stepping)
            f.seconds = std::max(f.seconds - _dt, 0.0f);
        const f32 left = f.is == Is::Stepping ? f.seconds : step ? step->seconds : -1.0f;
        if (left >= 0.0f)
            f.progress += (1.0f - f.progress) * _dt / (left + _dt);
        else
            f.progress += _o.lock_replant_seconds > 0.0f ? _dt / _o.lock_replant_seconds : 1.0f;
        f.progress = std::min(f.progress, 1.0f);
        const f32 now = before > 1e-6f ? to_go() / before : 0.0f;
        f.twist *= now;
        if (f.is == Is::Stepping || (_locking && late)) {
            // Straight to its place in the world, whatever the body does now.
            const Vec3f to = f.lands ? f.to : _to_world.apply(c.at);
            f.at = to + (f.at - to) * now;
            f.shift = level(f.at - _to_world.apply(c.at));
            if (f.is == Is::Stepping && f.seconds <= 0.0f)
                stand(spot(f, c));
        } else {
            f.shift = f.fit + (f.shift - f.fit) * now;
        }
    }

    Vec3f clamped(Vec3f n) const {
        n = normalize(n);
        const f32 most = std::clamp(_o.max_tilt_degrees, 0.0f, 89.0f) * to_radians;
        if (length_squared(n) == 0.0f || dot(n, _up) <= 0.0f)
            return _up;
        if (std::atan2(length(cross(_up, n)), dot(_up, n)) > most)
            n = _up * std::cos(most) + normalize(flat(n)) * std::sin(most);
        return n;
    }

    // How far it is to a riser between two points, in lengths of the sole. (0 for one right at the first of them.)
    std::optional<f32> room(Vec3f from, Vec3f to, f32 sole) const {
        const Vec3f start = from + normalize(from - to) * (0.1f * sole);
        const std::optional<GroundHit3D> hit = cast(start, to);
        if (!hit || dot(normalize(hit->normal), _up) > 0.6f)
            return std::nullopt;
        return std::max(length(flat(hit->position - start)) / sole - 0.1f, 0.0f);
    }

    // How far the body can walk toward a point before something is in its way that is no step, and how high the ground
    // is there.
    struct Way {
        f32 far = 0.0f, rise = 0.0f;
    };
    Way way_to(Vec3f at) const {
        const Vec3f ahead = normalize(flat(at));
        Way way{length(flat(at))};
        const auto point = [&](f32 x, f32 up) { return at_height(ahead * x, way.rise + up); };
        f32 x = 0.0f;
        for (int i = 0; i < 12 && x < way.far; ++i) {
            const std::optional<GroundHit3D> met = cast(point(x, _o.ray_up), point(way.far, _o.ray_up));
            if (!met)
                break;
            x = dot(met->position, ahead);
            if (dot(normalize(met->normal), _up) > 0.6f) { // a slope
                way.rise += _o.ray_up;
                continue;
            }
            // A stair, if others lead up to it.
            x -= 0.02f;
            const std::optional<GroundHit3D> before = cast(point(x, _o.ray_up), point(x, 0.0f));
            if (!before || height(before->position) < way.rise + 0.02f) {
                way.far = std::max(x, 0.0f);
                break;
            }
            way.rise = height(before->position);
        }
        return way;
    }

    // The ground under a foot put down flat with its ball over `at`, a point of the clips' floor, and its heel at
    // `back` from there. The rays start and end that much further `up` and `down`. `stands`: how high the ground was
    // that it stands on.
    std::optional<Ground> under(const FootLeg3D& leg, bool toed, Vec3f at, Vec3f back, f32 up = 0.0f, f32 down = 0.0f,
                                std::optional<f32> stands = {}) const {
        const auto below = [&](Vec3f p) {
            return cast(p + _up * (leg.foot_height + _o.ray_up + up), p - _up * (_o.ray_down + down));
        };
        Ground g;
        const std::optional<GroundHit3D> heel = below(at + back), ball = toed ? below(at) : std::nullopt;
        if (!heel && !ball)
            return std::nullopt;
        if (heel)
            g.heel = height(heel->position);
        if (ball) {
            g.ball = height(ball->position);
            g.toes = clamped(ball->normal);
        }
        const f32 sole = length(back), climb = heel && ball ? *g.ball - *g.heel : 0.0f;
        // (Ground that is steeper than a foot tilts, and leads from one to the other: no edge.)
        const auto climbs = [&](const GroundHit3D& hit) {
            return dot(hit.normal, back) / std::max(dot(hit.normal, _up), 1e-3f);
        };
        const auto leads = [&] {
            return std::fabs(0.5f * (climbs(*heel) + climbs(*ball)) - climb) < 0.25f * std::fabs(climb);
        };
        if (heel && ball && sole > 1e-4f && (std::fabs(climb) <= _steep * sole || leads())) {
            // On both of its ends, or on the higher one if it cannot tilt as much.
            const Vec3f along = normalize(_up * climb - back), n = normalize(heel->normal) + normalize(ball->normal);
            g.normal = clamped(n - along * dot(n, along));
            g.rise = std::max(*g.ball, *g.heel - _steep * sole);
            g.velocity = ball->velocity;
            // (No faster than that: one end may be on a platform and the other beside it.)
            g.spin = std::clamp(dot(cross(back, heel->velocity - ball->velocity), _up) / (sole * sole), -3.0f, 3.0f);
        } else {
            // Over an edge, flat on what is higher; but one that stands on the lower stair does not jump up for a heel
            // that touches the other.
            bool on_heel = !ball || (heel && climb < 0.0f);
            if (on_heel && ball && stands && std::fabs(*g.ball - *stands) < std::fabs(*g.heel - *stands)) {
                const Vec3f low = at_height(at, *g.ball + 0.25f * leg.foot_height);
                on_heel = room(low, low + back, sole).value_or(0.0f) < 0.75f;
            }
            const GroundHit3D& hit = on_heel ? *heel : *ball;
            g.normal = clamped(hit.normal);
            g.rise = height(hit.position);
            g.velocity = hit.velocity;
        }
        return g;
    }

    // How far to move a landing along the foot for it to be on one stair: on over the edge under it, or back from that
    // or from the riser before its toes, whichever is less; or on from a riser at its heel. One that was moved before
    // is moved the same way again.
    Vec3f fitted(const FootLeg3D& leg, Vec3f at, Vec3f back, const Ground& g, Vec3f before) const {
        const f32 sole = length(back);
        if (!(sole > 1e-3f) || !g.heel || !g.ball)
            return {};
        const Vec3f ahead = back / -sole;
        const f32 clear = 0.25f * leg.foot_height, climb = *g.ball - *g.heel;
        f32 on = 0.0f, off = 0.0f; // to go on, or back, in lengths of its sole
        if (std::fabs(climb) <= _steep * sole) {
            const Vec3f ball = at_height(at, *g.ball), foot = ahead * sole + _up * climb;
            const Vec3f toes = ball + foot * tip, heel = ball - foot;
            if (const auto free = room(heel + _up * clear, heel - foot * hold + _up * clear, sole))
                return ahead * (sole * (hold - *free));
            if (const auto free = room(ball + _up * clear, toes + _up * clear, sole)) {
                on = *free + hold;
                off = tip - *free;
                if (const Vec3f top = ball + foot * on; !cast(top + _up * _o.ray_up, top + _up * clear))
                    on = std::numeric_limits<f32>::max(); // (a wall)
            } else if (!cast(toes + _up * clear, toes - _up * (2.0f * clear))) {
                // The next stair goes down. (Its riser may be right under the ball.)
                const auto over = room(toes - _up * clear, ball - foot * 0.1f - _up * clear, sole);
                if (!over || tip - *over >= beyond)
                    return {};
                off = beyond - (tip - *over);
                on = std::numeric_limits<f32>::max();
            }
        } else if (climb > 0.0f) {
            const Vec3f heel = at_height(at + back, *g.heel + clear);
            const auto free = room(heel, heel + ahead * sole, sole);
            if (!free || 1.0f - *free >= hold)
                return {};
            on = hold - (1.0f - *free);
            off = 1.0f - *free + tip;
        } else {
            const Vec3f ball = at_height(at, *g.ball + clear);
            const auto free = room(ball, ball + back, sole);
            if (!free)
                return {};
            on = 1.0f - *free + hold;
            off = *free + beyond;
        }
        const f32 same = dot(before, ahead) / sole;
        return ahead *
               (sole * (on - (same > 0.05f ? 0.25f : 0.0f) <= off - (same < -0.05f ? 0.25f : 0.0f) ? on : -off));
    }

    // Looks for the ground where a foot in the air comes down, and for what is on its way there.
    void look_ahead(std::size_t i) {
        Foot& f = _s.feet[i];
        const Clip& c = _clips[i];
        const FootLeg3D& leg = _legs[i];
        if (_moves && _dt > 0.0f)
            keep_up(f);
        const Vec3f going = pace(f);
        Vec3f to; // by its clips
        if (leg.step && !leg.step->down) {
            to = _to_world.apply(at_height(leg.step->place, 0.0f)) + going * leg.step->seconds;
        } else if (f.is == Is::Stepping && leg.step && std::isfinite(leg.step->seconds)) {
            to = _to_world.apply(c.at); // (they walk: there it goes with the ground)
        } else if (f.is == Is::Stepping) {
            // A little further, for a body that goes on.
            const Vec3f lead = going * 0.15f;
            const f32 most = 0.6f * _o.lock_release_distance * length(_to_world.apply_vector(_up));
            to = _to_world.apply(c.at) + going * f.seconds + (length(lead) > most ? normalize(lead) * most : lead);
        } else {
            f.lands = false;
            f.fit = {};
            return;
        }
        if (f.lands && (!(_dt > 0.0f) || length(level(to - f.aim)) < (f.progress > commits ? 0.1f : 0.03f))) {
            f.fit = level(f.to - to); // it comes down there all the same
            return;
        }
        const bool late = _locking && f.is == Is::Lifted && f.lands && f.progress > commits;
        const Vec3f at = at_height(_to_model.apply(to), 0.0f), from = _to_model.apply(f.from);
        const f32 far = length(flat(at)), more = falls * far;
        const Way way = way_to(at);
        // With its toes before what is in the way.
        Vec3f fit{};
        if (way.far < far)
            fit = flat(at) * (std::max(way.far - tip * length(c.heel), 0.0f) / far - 1.0f);
        std::optional<Ground> g = under(leg, c.toed, at + fit, c.heel, way.rise, more);
        if (g) {
            const Vec3f moves = fitted(leg, at + fit, c.heel, *g, flat(_to_model.apply_vector(f.fit)));
            if (length_squared(moves) > 0.0f)
                if (const std::optional<Ground> moved = under(leg, c.toed, at + fit + moves, c.heel, way.rise, more);
                    moved && moved->ball) {
                    g = moved;
                    fit = fit + moves;
                }
        }
        f.lands = g.has_value();
        f.aim = to;
        f.fit = _to_world.apply_vector(fit);
        f.edge_count = 0;
        if (!g)
            return;
        const Vec3f lands = at_height(at + fit, g->rise);
        f.to = _to_world.apply(lands);
        f.to_normal = _world_turn.rotate(g->normal);
        f.to_velocity = _to_world.apply_vector(g->velocity);
        // One that was about to come down somewhere else gets there in its own time, if it takes longer.
        if (const f32 needs = length(level(f.to - f.at)) / fastest; late && needs > leg.step->seconds) {
            f.is = Is::Stepping;
            f.seconds = needs;
        }
        look_between(f, leg, length(c.heel), from, lands, *g);
    }

    // The lowest way for the ball of a foot from one place on the ground to another. What is in sight on the straight
    // way from the lower one up to the other is a riser or a slope, and it goes over its upper edge: on the way up the
    // toes meet it first, on the way down the heel leaves it last.
    void look_between(Foot& f, const FootLeg3D& leg, f32 sole, Vec3f from, Vec3f to, const Ground& lands) const {
        const f32 far = length(flat(to - from));
        if (far < 0.05f)
            return;
        const Vec3f ahead = flat(to - from) / far;
        const auto point = [&](Vec2f p, f32 more = 0.0f) { return at_height(from + ahead * p.x, p.y + more); };
        const f32 clear = 0.1f * leg.foot_height;
        const f32 tilt =
            lands.ball && lands.heel ? std::clamp((*lands.ball - *lands.heel) / sole, -_steep, _steep) : 0.0f;
        const Vec2f end{far, height(to)};
        Vec2f a{0.0f, height(from)}, b = end;                                   // the way that is left to look at
        Vec2f above = a, below = {far + tip * sole, end.y + tip * sole * tilt}; // the edges that it ends at
        std::array<Vec2f, 2 + std::tuple_size_v<decltype(f.edges)>> points{a, b};
        std::size_t n = 2;
        while (n < points.size()) {
            const bool climbs = b.y >= a.y;
            const Vec2f heel = b.x == far ? Vec2f{far - sole, end.y - sole * tilt} : below;
            const Vec2f low = climbs ? above : heel, high = climbs ? below : above;
            const std::optional<GroundHit3D> met = cast(point(low, clear), point(high, clear));
            if (!met)
                break;
            const f32 at = dot(met->position - from, ahead), in = at + (climbs ? 0.02f : -0.02f);
            if (climbs ? in >= std::min(high.x, b.x) : in <= std::max(high.x, a.x))
                break;
            const std::optional<GroundHit3D> top = cast(point({in, height(met->position)}, _o.ray_up + leg.foot_height),
                                                        point({in, height(met->position)}, -0.05f));
            if (!top || height(top->position) < height(met->position) + 0.002f)
                break;
            // (There is some way left at both ends to go up and down on.)
            const Vec2f edge{at, height(top->position)};
            if (climbs) {
                above = edge;
                a = {std::max(at - tip * sole, 0.5f * (a.x + at)), edge.y};
            } else {
                below = edge;
                b = {std::min(at + sole, 0.5f * (b.x + at)), edge.y};
            }
            points[n++] = climbs ? a : b;
        }
        std::ranges::sort(std::span{points.data(), n}, {}, &Vec2f::x);
        // Over all of them, as a string pulled tight.
        std::array<Vec2f, std::tuple_size_v<decltype(points)>> over{};
        std::size_t count = 0;
        for (const Vec2f p : std::span{points.data(), n}) {
            const auto under_it = [&] {
                const Vec2f q = over[count - 2], r = over[count - 1];
                return (r.y - q.y) * (p.x - q.x) <= (p.y - q.y) * (r.x - q.x);
            };
            while (count > 1 && under_it())
                --count;
            over[count++] = p;
        }
        for (std::size_t i = 1; i + 1 < count; ++i)
            f.edges[f.edge_count++] = _to_world.apply(point(over[i]));
    }

    // How high that way is over the clips' floor at a spot.
    f32 way_over(const Foot& f, Vec3f at, f32 sole) const {
        const Vec3f from = _to_model.apply(f.from), to = _to_model.apply(f.to);
        const f32 far = length(flat(to - from));
        if (far < 0.05f)
            return height(from) + (height(to) - height(from)) * smoothstep01(f.progress);
        const Vec3f ahead = flat(to - from) / far;
        std::array<Vec2f, std::tuple_size_v<decltype(f.edges)> + 2> line{};
        std::size_t n = 0;
        line[n++] = {0.0f, height(from)};
        for (const Vec3f& edge : std::span{f.edges.data(), f.edge_count}) {
            const Vec3f p = _to_model.apply(edge);
            line[n++] = {dot(p - from, ahead), height(p)};
        }
        line[n++] = {far, height(to)};
        const f32 x = std::clamp(dot(at - from, ahead), 0.0f, far), round = std::min({0.7f * sole, x, far - x});
        return mean_height(std::span{line.data(), n}, x - round, x + round);
    }

    void put(std::size_t i, FootTarget3D& out, Vec3f ahead) {
        Foot& f = _s.feet[i];
        const Clip& c = _clips[i];
        const FootLeg3D& leg = _legs[i];
        const bool fresh = f.is == Is::New;
        next(i);
        out.target = c.ankle;
        out.rotation = c.turn;
        const bool flies = f.is != Is::Planted;
        if (flies && !fresh)
            look_ahead(i);
        Spot s = spot(f, c);
        const auto goes_over = [&](Vec3f p) { _line.push_back({dot(p, ahead), height(p)}); };
        f32 rise = 0.0f, over = c.over, floor = 0.0f;
        Vec3f normal = _up;
        std::optional<Vec3f> toes;
        if (flies && f.lands) {
            // It rises and falls evenly from where it left to where it comes down, and is over what is on its way
            // there, if only just. It goes no higher over a slope between the two than it does where it is on it, or
            // where the body is: its knee would fold up.
            const Vec3f left = _to_model.apply(f.from), lands = _to_model.apply(f.to), way = flat(lands - left);
            const f32 even = eased_way(f.progress), climbs = height(lands) - height(left);
            const auto along = [&](Vec3f p) {
                return length(way) > 0.01f ? std::clamp(dot(p - left, way) / length_squared(way), 0.0f, 1.0f) : even;
            };
            if (f.is == Is::Stepping)
                over = std::max(over, _o.step_height * 4.0f * f.progress * (1.0f - f.progress));
            const f32 line = height(left) + std::min({climbs * even, climbs * along(s.at), climbs * along({})});
            rise = std::max(line + over, way_over(f, s.at, length(c.heel)) + std::min(over, 0.5f * leg.foot_height)) -
                   c.over;
            normal = clamped(_world_turn.conjugate().rotate(f.to_normal));
            goes_over(left);
            goes_over(lands);
        } else {
            const std::optional<Ground> g =
                under(leg, c.toed, s.at, turn_about(_up, s.twist).rotate(c.heel), 0.0f,
                      flies ? falls * length(flat(s.at)) : 0.0f,
                      flies || fresh ? std::nullopt : std::optional{height(_to_model.apply(f.at))});
            if (!g) {
                f = {};
                return;
            }
            rise = g->rise;
            normal = g->normal;
            toes = g->toes;
            floor = flies ? rise - c.over : rise;
            const Vec3f velocity = _to_world.apply_vector(g->velocity);
            if (!flies && _locking && f.since > 0.0f) {
                // It went as fast as it goes now, not as it did (and on a turning one by an arc, not by its tangent).
                const Vec3f went = turn_about(_up_world, -0.5f * g->spin * _dt).rotate(velocity);
                s.at = s.at + flat(_to_model.apply_vector((went - f.velocity) * _dt));
            }
            if (!flies && !_under) {
                _under = velocity;
                _moves = _moves || length_squared(velocity) > 0.0f;
                keep_pace(velocity);
            }
            f.velocity = velocity;
            f.spin = g->spin;
            goes_over(at_height(s.at, rise));
            if (!flies && g->heel && g->ball && std::fabs(*g->ball - *g->heel) <= _steep * length(c.heel))
                if (const f32 heel = dot(s.at + turn_about(_up, s.twist).rotate(c.heel), ahead);
                    !_behind || heel < _behind->x)
                    _behind = {heel, *g->heel};
        }
        if (fresh)
            f.rise = {rise};
        f32 shown = follow(f.rise, rise, _dt, _o.smooth_seconds, 100.0f);
        if (flies && f.lands) {
            // Whatever is there now, it is not in it.
            const auto at = [&](f32 h) { return at_height(s.at, h + c.over); };
            const auto hit = cast(at(std::max(rise, shown) + 2.0f * leg.foot_height), at(shown));
            floor = hit ? height(hit->position) - c.over : shown;
        }
        if (shown < floor) {
            f.rise.off += floor - shown;
            shown = floor;
        }
        f.at = _to_world.apply(at_height(s.at, rise));
        if (fresh)
            f.from = f.at;

        // It follows the slope on the ground, and less the higher it is.
        const f32 tilt = 1.0f - smoothstep01(_o.tilt_blend_height > 0.0f ? over / _o.tilt_blend_height
                                                                         : (over > 0.0f ? 1.0f : 0.0f));
        const f32 eased = fresh || !(_o.smooth_seconds > 0.0f) ? 1.0f : 1.0f - std::exp(-_dt / _o.smooth_seconds);
        const Vec3f was = _world_turn.conjugate().rotate(f.normal);
        const Vec3f n = normalize(was + (normalize(_up + (normal - _up) * tilt) - was) * eased);
        f.normal = _world_turn.rotate(n);
        const Quatf turn = turn_about(_up, s.twist), lean = rotation_between(_up, n);
        const Vec3f foot = at_height(c.ankle, std::max(height(c.ankle), leg.foot_height)) - c.at;
        out.grounded = true;
        out.normal = n;
        out.target = at_height(s.at, shown) + lean.rotate(turn.rotate(foot));
        out.rotation = (lean * turn * c.turn).normalized();
        out.rotation_weight = 1.0f;
        out.locked = _locking && (!flies || f.progress < 1.0f);
        if (toes && c.toed) {
            const Vec3f along = normalize(_up + (*toes - _up) * tilt);
            out.toe_grounded = true;
            out.toe_rotation =
                (rotation_between(_up, along) * turn * rotation_of(_joints[static_cast<std::size_t>(leg.toe)]))
                    .normalized();
            out.toe_weight = 1.0f;
            out.toe_max_degrees = _o.toe_max_tilt_degrees;
        }
    }

    // How far a leg reaches: as far as it does in its clips, or nearly straight.
    std::optional<f32> reach(std::size_t i) const {
        const TwoBoneChain3D& leg = _legs[i].leg;
        if (!is_joint(leg.root) || !is_joint(leg.mid))
            return std::nullopt;
        const Vec3f hip = joint(leg.root), knee = joint(leg.mid), ankle = joint(leg.end);
        return std::max(length(ankle - hip), 0.99f * (length(knee - hip) + length(ankle - knee)));
    }

    // From the ball of a foot to its ankle, as it is turned now.
    Vec3f to_ankle(std::size_t i, const FootTarget3D& foot) const {
        const Clip& c = _clips[i];
        return (foot.rotation * c.turn.conjugate()).normalized().rotate(c.ankle - c.ball);
    }
    // How far the heel comes up around the ball at most, in radians. (It stays down when the body stands.)
    f32 toes_bend(std::size_t i) const {
        const bool bends = _clips[i].toed && length_squared(_clips[i].heel) > 0.0f;
        return bends ? std::clamp(_o.toe_max_tilt_degrees, 0.0f, 35.0f) * to_radians * _s.feet[i].goes : 0.0f;
    }
    FootTarget3D heel_up(std::size_t i, FootTarget3D foot, f32 radians) const {
        const Vec3f v = to_ankle(i, foot);
        const Quatf up = turn_about(normalize(cross(v, foot.normal)), radians);
        foot.target = foot.target - v + up.rotate(v);
        foot.rotation = (up * foot.rotation).normalized();
        return foot;
    }
    // How far it has to, for the leg to reach the foot with the hip `raised`.
    f32 heel_needed(std::size_t i, const FootTarget3D& foot, f32 raised) const {
        const std::optional<f32> far = reach(i);
        const f32 most = toes_bend(i);
        if (!far || !(most > 0.0f))
            return 0.0f;
        const Vec3f v = to_ankle(i, foot), axis = normalize(cross(v, foot.normal));
        const Vec3f w = joint(_legs[i].leg.root) + _up * raised - (foot.target - v);
        // |v turned by t - w| <= far: a cos t + b sin t >= need
        const f32 same = dot(v, axis) * dot(w, axis), a = dot(v, w) - same, b = dot(cross(axis, v), w);
        const f32 need = 0.5f * (dot(v, v) + dot(w, w) - *far * *far) - same;
        if (a >= need)
            return 0.0f;
        const f32 all = std::hypot(a, b), nearest = std::atan2(b, a);
        return std::clamp(need < all ? nearest - std::acos(std::clamp(need / all, -1.0f, 1.0f)) : nearest, 0.0f, most);
    }

    // The pelvis over the ground that the feet go over, no higher than the legs reach down from.
    f32 pelvis(const FootPlan3D& plan) {
        const f32 low = -std::max(_o.max_pelvis_drop, 0.0f), high = std::max(_o.max_pelvis_raise, 0.0f);
        f32 goal = 0.0f, short_by = 0.0f;
        if (!_line.empty()) {
            std::ranges::sort(_line, {}, &Vec2f::x);
            if (_behind && _behind->x < _line.front().x)
                _line.insert(_line.begin(), *_behind);
            f32 leg = 0.0f;
            for (std::size_t i = 0; i < _legs.size(); ++i)
                leg = std::max(leg, _clips[i].there ? reach(i).value_or(0.0f) : 0.0f);
            goal = std::clamp(mean_height(_line, -0.4f * leg, 0.4f * leg), low, high);
            for (std::size_t i = 0; i < _legs.size(); ++i) {
                // (It goes down for a foot that stands or is about to, and not for one that trails in the air.)
                const Foot& f = _s.feet[i];
                const f32 stands = f.is == Is::Planted ? 1.0f : smoothstep01((f.progress - 0.6f) / 0.4f);
                if (!plan.feet[i].grounded || !reach(i) || !(stands > 0.0f))
                    continue;
                const Vec3f off = heel_up(i, plan.feet[i], toes_bend(i)).target - joint(_legs[i].leg.root);
                const f32 most =
                    dot(off, _up) + std::sqrt(std::max(*reach(i) * *reach(i) - length_squared(flat(off)), 0.0f));
                // (Not further for a body that goes: where a leg does not reach then, its foot leaves sooner or lands
                // later.)
                short_by = std::max(short_by,
                                    std::min((goal - most) * stands, crouches * leg / std::max(f.goes, 0.01f)) - 2e-6f);
            }
        }
        // Each step up a slope asks for the same again: it stays low from one to the next.
        const f32 stays = _o.smooth_seconds + 0.5f * std::min(length(_s.pace.now), 1.0f);
        const f32 crouch = std::max(short_by, _o.smooth_seconds > 0.0f ? _s.crouch * std::exp(-_dt / stays) : 0.0f);
        goal = std::max(goal - crouch, low);
        if (!_s.valid)
            _s.pelvis = {goal};
        if (_dt > 0.0f || !_s.valid)
            _s.crouch = crouch;
        return std::clamp(follow(_s.pelvis, goal, _dt, _o.smooth_seconds, 25.0f), low, high);
    }
};

} // namespace

FootPlan3D plan_foot_placement(const Skeleton3D& sk, const Pose3D& pose, std::span<const Mat4f> world,
                               std::span<const FootLeg3D> legs, const GroundQuery3D& ground,
                               const FootPlacementOptions3D& o, FootPlacementState3D* state, f32 dt,
                               const Mat4f* model_to_world) {
    const std::size_t n = sk.joint_count();
    if (legs.empty() || !ground || n == 0 || pose.joints.size() < n || world.size() < n) {
        FootPlan3D nothing;
        nothing.feet.resize(legs.size());
        return nothing;
    }
    FootPlacementState3D none;
    return Planner{sk,
                   world,
                   legs,
                   ground,
                   o,
                   state ? *state : none,
                   state ? dt : 0.0f,
                   model_to_world ? *model_to_world : Mat4f{},
                   o.lock_feet && state}
        .plan();
}

} // namespace kin
