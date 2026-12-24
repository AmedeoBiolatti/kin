#include <algorithm>
#include <cmath>
#include <kin/render3d/retarget3d.hpp>
#include <limits>
#include <numbers>

namespace kin {
namespace {

using Part = HumanJoint3D;

// How low a foot is still on the ground, of the length of a leg: a few centimetres.
constexpr f32 near_ground = 0.025f;

Vec3f place_of(const Mat4f& m) {
    return {m.m[12], m.m[13], m.m[14]};
}
f32 wrapped(f32 x) {
    return x - std::floor(x);
}

struct Foot {
    i32 ankle = -1, ball = -1; // the ball is the ankle again where a rig has no toes
    // By sample, in the model's space.
    std::vector<Vec3f> ankles, balls;
    f32 ankle_low = std::numeric_limits<f32>::max(), ball_low = ankle_low;
};

// Poses the joints above a few, those alone.
class Above {
public:
    Above(const AnimClip3D& clip, const Skeleton3D& skeleton, std::initializer_list<i32> joints)
        : _clip(clip), _skeleton(skeleton), _world(skeleton.joint_count()) {
        std::vector<u8> wanted(_world.size(), 0);
        for (const i32 joint : joints)
            for (i32 j = joint; j >= 0; j = skeleton.parents[static_cast<std::size_t>(j)])
                wanted[static_cast<std::size_t>(j)] = 1;
        for (std::size_t j = 0; j < wanted.size(); ++j)
            if (wanted[j])
                _joints.push_back(j);
    }
    void pose(f32 time) {
        static const JointChannels3D still;
        for (const std::size_t j : _joints) {
            const JointChannels3D& keys = j < _clip.channels.size() ? _clip.channels[j] : still;
            const JointPose3D& rest = _skeleton.rest[j];
            const JointPose3D pose{sample_track(keys.translation, time, rest.translation),
                                   sample_track(keys.rotation, time, rest.rotation),
                                   sample_track(keys.scale, time, rest.scale)};
            const i32 parent = _skeleton.parents[j];
            _world[j] =
                (parent < 0 ? _skeleton.root_transform : _world[static_cast<std::size_t>(parent)]) * pose.matrix();
        }
    }
    Vec3f at(i32 joint) const { return place_of(_world[static_cast<std::size_t>(joint)]); }

private:
    const AnimClip3D& _clip;
    const Skeleton3D& _skeleton;
    std::vector<std::size_t> _joints; // parents first
    std::vector<Mat4f> _world;
};

} // namespace

ClipGait3D measure_gait(const AnimClip3D& clip, const Skeleton3D& skeleton, const Humanoid3D& body) {
    std::array<Foot, 2> feet;
    for (u32 f = 0; f < 2; ++f) {
        feet[f].ankle = body.joints[static_cast<std::size_t>(Part::LeftFoot) + f * human_side];
        feet[f].ball = body.joints[static_cast<std::size_t>(Part::LeftToes) + f * human_side];
        if (feet[f].ball < 0)
            feet[f].ball = feet[f].ankle;
    }
    // (A step or two takes longer than the one, and nobody loops the other.)
    if (!body || feet[0].ankle < 0 || feet[1].ankle < 0 || !(clip.duration > 0.2f) || clip.duration > 20.0f)
        return {};
    const i32 left = body[Part::LeftUpperLeg], right = body[Part::RightUpperLeg], knee = body[Part::LeftLowerLeg];
    Above legs{clip, skeleton, {left, right, knee, feet[0].ankle, feet[0].ball, feet[1].ankle, feet[1].ball}};
    const auto hips = [&] { return (legs.at(left) + legs.at(right)) * 0.5f; };
    legs.pose(0.0f);
    const f32 leg = knee < 0 ? length(legs.at(left) - legs.at(feet[0].ankle))
                             : length(legs.at(left) - legs.at(knee)) + length(legs.at(knee) - legs.at(feet[0].ankle));
    if (!(leg > 0.0f) || !std::isfinite(leg))
        return {};
    // Most clips of a character stand on their feet: a look at a few moments is enough to tell.
    const std::array<Vec3f, 2> stood{legs.at(feet[0].ball) - hips(), legs.at(feet[1].ball) - hips()};
    bool moves = false;
    for (u32 i = 1; i <= 8 && !moves; ++i) {
        legs.pose(clip.duration * f32(i) / 8.4f);
        for (u32 f = 0; f < 2; ++f)
            moves = moves || length(legs.at(feet[f].ball) - hips() - stood[f]) > 0.06f * leg;
    }
    if (!moves)
        return {};

    // The clip once through, its own travel (root motion) taken out: what is left repeats, on the spot.
    const u32 n = std::clamp(static_cast<u32>(std::ceil(clip.duration * 30.0f)), 48u, 600u);
    std::vector<Vec3f> trunk;
    for (u32 i = 0; i <= n; ++i) {
        legs.pose(clip.duration * f32(i) / f32(n));
        trunk.push_back(hips());
        for (Foot& foot : feet) {
            foot.ankles.push_back(legs.at(foot.ankle));
            foot.balls.push_back(legs.at(foot.ball));
        }
    }
    Vec3f travel = trunk[n] - trunk[0];
    travel.y = 0.0f;
    for (u32 i = 0; i <= n; ++i) {
        const Vec3f gone = travel * (f32(i) / f32(n));
        trunk[i] = trunk[i] - gone;
        for (Foot& foot : feet) {
            foot.ankles[i] = foot.ankles[i] - gone;
            foot.balls[i] = foot.balls[i] - gone;
            foot.ankle_low = std::min(foot.ankle_low, foot.ankles[i].y);
            foot.ball_low = std::min(foot.ball_low, foot.balls[i].y);
        }
    }
    const f32 low = near_ground * leg;
    const auto speed_at = [&](const std::vector<Vec3f>& places, u32 i) {
        const Vec3f way = places[(i + 1) % n] - places[(i + n - 1) % n];
        return Vec3f{way.x, 0.0f, way.z} * (f32(n) / clip.duration * 0.5f);
    };

    // How the ground goes by under a body on the spot, by the balls of the feet, which leave it last: the middle (the
    // geometric median) of how fast they go while they are low, so that landing and pushing off count little.
    struct Low {
        Vec3f speed;
        f32 weight;
    };
    std::vector<Low> lows;
    Vec3f ground{};
    f32 weights = 0.0f;
    for (const Foot& foot : feet)
        for (u32 i = 0; i < n; ++i)
            if (const f32 height = foot.balls[i].y - foot.ball_low; height < low) {
                lows.push_back({speed_at(foot.balls, i), 1.0f - height / low});
                ground = ground + lows.back().speed * lows.back().weight;
                weights += lows.back().weight;
            }
    ground = ground * (1.0f / weights);
    for (u32 pass = 0; pass < 30; ++pass) {
        Vec3f sum{};
        f32 total = 0.0f;
        for (const Low& at : lows) {
            const f32 pull = at.weight / std::max(length(at.speed - ground), 0.01f * leg);
            sum = sum + at.speed * pull;
            total += pull;
        }
        ground = sum * (1.0f / total);
    }
    ClipGait3D gait;
    gait.velocity = ground * -1.0f;
    const f32 speed = gait.speed();
    if (!(speed > 0.12f * leg) || !std::isfinite(speed))
        return {};
    if (length(travel) > 0.01f * leg)
        gait.travel = travel;
    for (u32 f = 0; f < 2; ++f)
        gait.legs[f] = {f ? right : left, body.joints[static_cast<std::size_t>(Part::LeftLowerLeg) + f * human_side],
                        feet[f].ankle};

    // Its strides: the strongest of the to and fro of the feet that go a whole number of times into the clip.
    const Vec3f ahead = gait.velocity * (1.0f / speed);
    std::array<f32, 2> front{}; // when in a stride each foot is furthest ahead
    f64 strongest = 0.0;
    for (u32 k = 1; k <= std::min(n / 8, 12u); ++k) {
        const f64 turn = 2.0 * std::numbers::pi * k / n, c = std::cos(turn), s = std::sin(turn);
        std::array<f32, 2> at{};
        f64 strength = 0.0;
        for (u32 f = 0; f < 2; ++f) {
            f64 x = 1.0, y = 0.0, along = 0.0, across = 0.0;
            for (u32 i = 0; i < n; ++i) {
                const f64 place = dot(feet[f].balls[i] - trunk[i], ahead);
                along += place * x;
                across += place * y;
                const f64 next = x * c - y * s;
                y = y * c + x * s;
                x = next;
            }
            strength += along * along + across * across;
            at[f] = wrapped(f32(std::atan2(across, along) / (2.0 * std::numbers::pi)));
        }
        if (strength > strongest) {
            strongest = strength;
            gait.strides = k;
            front = at;
        }
    }

    // And its steps: a foot is on the ground around where it is under the body, for as long as it stays low and goes
    // with the ground.
    const i32 stride = static_cast<i32>(n / gait.strides), count = static_cast<i32>(n);
    for (u32 f = 0; f < 2; ++f) {
        const Foot& foot = feet[f];
        // How far the foot is from being on the ground, by its ball or its heel: below 0 when it is.
        const auto off_ground = [&](i32 sample) {
            const u32 i = static_cast<u32>((sample % count + count) % count);
            const auto part = [&](const std::vector<Vec3f>& places, f32 lowest) {
                return std::max((places[i].y - lowest) / low, length(speed_at(places, i) - ground) / (0.4f * speed));
            };
            return std::min(part(foot.balls, foot.ball_low), part(foot.ankles, foot.ankle_low)) - 1.0f;
        };
        const auto down = [&](i32 sample) { return off_ground(sample) < 0.0f; };
        // When, between a sample on the ground and the one beside it that is not.
        const auto edge = [&](i32 on, i32 off) {
            const f32 a = off_ground(on), b = off_ground(off);
            return wrapped((f32(on) + f32(off - on) * (a / (a - b))) / f32(n));
        };
        for (u32 k = 0; k < gait.strides; ++k) {
            const i32 middle = static_cast<i32>(std::lround((front[f] + 0.25f + f32(k)) / f32(gait.strides) * f32(n)));
            i32 first = middle;
            for (i32 off = 0; off <= stride / 4 && !down(first); ++off)
                first = down(middle - off) ? middle - off : middle + off;
            if (!down(first))
                return {};
            i32 last = first;
            while (last - first < stride && (down(first - 1) || down(first - 2)))
                --first;
            while (last - first < stride && (down(last + 1) || down(last + 2)))
                ++last;
            if (f32(last + 1 - first) > 0.85f * f32(stride))
                return {}; // one that never leaves the ground
            gait.steps.push_back({f, edge(first, first - 1), edge(last, last + 1)});
        }
    }

    // A lunge, a fall and a roll have steps too. What repeats ends as it began, at an even pace, foot after foot.
    f32 slides = 0.0f;
    for (const Low& at : lows)
        slides += length(at.speed - ground) * at.weight / weights;
    f32 back = std::numeric_limits<f32>::max(), forth = -back, open = 0.0f;
    for (u32 i = 0; i < n; ++i) {
        back = std::min(back, dot(trunk[i], ahead));
        forth = std::max(forth, dot(trunk[i], ahead));
    }
    for (const Foot& foot : feet)
        open = std::max(open, length(foot.balls[n] - foot.balls[0]));
    const f32 apart = wrapped((gait.steps[gait.strides].down - gait.steps[0].down) * f32(gait.strides));
    if (open > 0.25f * leg || forth - back > 0.15f * speed * clip.duration / f32(gait.strides) ||
        slides > 0.6f * speed || apart < 0.3f || apart > 0.7f)
        return {};
    std::ranges::sort(gait.steps, {}, &ClipGait3D::Step::down);
    const Vec3f seen = body.facing.conjugate().rotate(gait.velocity);
    gait.ahead = seen.z;
    gait.across = -seen.x;
    return gait;
}

ClipGait3D measure_gait(const AnimClip3D& clip, const Skeleton3D& skeleton) {
    return measure_gait(clip, skeleton, find_humanoid(skeleton));
}

} // namespace kin
