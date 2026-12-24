#include <algorithm>
#include <cmath>
#include <kin/render3d/ik3d.hpp>
#include <kin/render3d/retarget3d.hpp>
#include <kin/render3d/spring3d.hpp>

namespace kin {
namespace {

Vec3f place_of(const Mat4f& m) {
    return {m.m[12], m.m[13], m.m[14]};
}

void find_links(SpringJoints3D& springs, const Skeleton3D& sk) {
    const std::size_t n = sk.joint_count();
    std::vector<bool> swings(n);
    for (const std::string& name : springs.joints)
        if (const i32 joint = find_joint(sk, name); joint >= 0)
            swings[static_cast<std::size_t>(joint)] = true;
    std::vector<Vec3f> below(n); // the middle of the joints that hang from each
    std::vector<f32> children(n);
    for (std::size_t j = 0; j < n; ++j)
        if (sk.parents[j] >= 0) {
            const auto parent = static_cast<std::size_t>(sk.parents[j]);
            swings[j] = swings[j] || swings[parent];
            below[parent] = below[parent] + sk.rest[j].translation;
            children[parent] += 1.0f;
        }
    std::vector<Mat4f> rest;
    compute_world_matrices(sk, sk.rest_pose(), rest);
    springs.links.clear();
    for (std::size_t j = 0; j < n; ++j) {
        if (!swings[j])
            continue;
        // The last of a chain goes on as far again as it came.
        const JointPose3D& at = sk.rest[j];
        const Vec3f tip = children[j] > 0.0f ? below[j] / children[j] : at.rotation.conjugate().rotate(at.translation);
        springs.links.push_back({.joint = static_cast<u32>(j), .tip = tip, .rest = rotation_of(rest[j]).conjugate()});
    }
    springs.ends.clear();
    for (const SpringCollider3D& c : springs.colliders)
        springs.ends.push_back({find_joint(sk, c.joint), c.to.empty() ? -1 : find_joint(sk, c.to)});
    springs.resolved_for = &sk;
}

} // namespace

void swing_joints(SpringJoints3D& springs, const Skeleton3D& sk, const Mat4f& placement, f32 dt, Pose3D& pose,
                  std::span<Mat4f> world, std::span<const f32> held) {
    const std::size_t n = sk.joint_count();
    if (pose.joints.size() != n || world.size() != n)
        return;
    const bool found = springs.resolved_for == &sk;
    if (!found)
        find_links(springs, sk);
    if (springs.links.empty())
        return;
    const bool fresh = !found || !(dt < 0.25f);
    const bool still = !fresh && !(dt > 0.0f);
    if (fresh)
        dt = 0.0f;
    // Farther from where it was going than anything speeds up: it was put there, and hangs as it did. How fast it goes
    // on from there is not known until the next step; it is what the joints move against that stays.
    bool put = false;
    if (!still) {
        const Vec3f moved = place_of(placement) - place_of(springs.placement);
        put = springs.started && !fresh && length(moved - springs.pace * dt) > 0.3f;
        if (put) {
            const Quatf turned = rotation_of(placement) * rotation_of(springs.placement).conjugate();
            for (SpringJoints3D::Link& l : springs.links)
                l.velocity = turned.rotate(l.velocity - l.pace);
        }
        springs.pace = fresh || put ? Vec3f{} : moved / dt;
        springs.placement = placement;
    }

    const f32 w = 6.2831853f * std::max(springs.frequency, 0.01f), k = std::clamp(springs.damping, 0.0f, 1.0f) * w;
    const f32 swinging = std::sqrt(std::max(w * w - k * k, 0.0f)), fade = std::exp(-k * dt);
    const f32 c = std::cos(swinging * dt), s = swinging > 1e-3f ? std::sin(swinging * dt) / swinging : dt;
    const f32 farthest = std::clamp(springs.max_degrees, 0.0f, 179.0f);
    const f32 size = length(placement.apply_vector({0, 1, 0}));
    for (SpringJoints3D::Link& l : springs.links) {
        const i32 parent = sk.parents[l.joint];
        const Mat4f above = parent >= 0 ? world[static_cast<std::size_t>(parent)] : sk.root_transform;
        JointPose3D& joint = pose.joints[l.joint];
        if (!still) {
            // Where the clips have it, on what is above it as that swings.
            const Mat4f posed = placement * above * joint.matrix();
            const Vec3f head = place_of(posed), goal = posed.apply(l.tip);
            const f32 reach = length(goal - head);
            const bool taken = l.joint < held.size() && held[l.joint] > 0.0f;
            if (fresh || taken || !(reach > 1e-6f)) {
                l.at = goal;
                l.velocity = l.pace = fresh || put ? Vec3f{} : (goal - l.goal) / dt;
                l.turn = {};
            } else if (!put) {
                const Vec3f ahead = (goal - head) / reach, pace = (goal - l.goal) / dt, with = (head - l.head) / dt;
                if (!springs.started)
                    l.velocity = l.velocity + pace;
                // A damped spring to a place that moves at a steady speed over the step, solved exactly: any step
                // gives the same swing.
                constexpr Vec3f down{0.0f, -1.0f, 0.0f};
                const Vec3f pull = (down - (rotation_of(posed) * l.rest).rotate(down)) * (9.81f * springs.gravity);
                const Vec3f lag = (pull - pace * (2.0f * k * std::clamp(springs.drag, 0.0f, 1.0f))) / (w * w);
                const Vec3f off = l.at - l.goal - lag, rush = l.velocity - pace;
                const Vec3f free = goal + lag + (off * c + (rush + off * k) * s) * fade;
                Vec3f swing = pace + (rush * c - (rush * k + off * (w * w)) * s) * fade - with;
                // As long as it is, no farther than it may, and out of the colliders; and it stops going where it
                // can't.
                Vec3f way = length(free - head) > 1e-6f * reach ? normalize(free - head) : ahead;
                swing = swing - way * dot(swing, way);
                if (const f32 degrees = std::acos(std::clamp(dot(way, ahead), -1.0f, 1.0f)) * 57.2957795f;
                    degrees > farthest) {
                    const Vec3f axis = cross(ahead, way);
                    way = length(axis) > 1e-6f ? Quatf::axis_angle(axis, farthest).rotate(ahead) : ahead;
                    const Vec3f out = normalize(way * dot(way, ahead) - ahead);
                    swing = swing - out * std::max(dot(swing, out), 0.0f);
                }
                for (std::size_t i = 0; i < springs.ends.size(); ++i) {
                    const auto [from, to] = springs.ends[i];
                    if (from < 0)
                        continue;
                    const SpringCollider3D& ball = springs.colliders[i];
                    const Vec3f a = placement.apply(world[static_cast<std::size_t>(from)].apply(ball.offset));
                    const Vec3f along =
                        to < 0 ? Vec3f{} : placement.apply(place_of(world[static_cast<std::size_t>(to)])) - a;
                    const Vec3f tip = head + way * reach;
                    const f32 t =
                        to < 0 ? 0.0f
                               : std::clamp(dot(tip - a, along) / std::max(length_squared(along), 1e-12f), 0.0f, 1.0f);
                    const Vec3f clear = tip - (a + along * t);
                    const f32 gap = (ball.radius + springs.radius) * size;
                    if (const f32 distance = length(clear); distance < gap && distance > 1e-6f) {
                        const Vec3f out = clear / distance;
                        way = normalize(tip + out * (gap - distance) - head);
                        swing = swing - out * std::min(dot(swing, out), 0.0f);
                    }
                }
                l.at = head + way * reach;
                l.velocity = with + swing;
                l.pace = pace;
                const Quatf frame = rotation_of(placement * above);
                l.turn = frame.conjugate() * rotation_between(ahead, way) * frame;
            }
            l.goal = goal;
            l.head = head;
        }
        joint.rotation = (l.turn * joint.rotation).normalized();
        world[l.joint] = above * joint.matrix();
        if (put)
            l.at = placement.apply(world[l.joint].apply(l.tip));
    }
    if (!still)
        springs.started = !fresh && !put;
}

} // namespace kin
