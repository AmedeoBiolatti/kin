#pragma once

// Joints that swing by themselves: hair, a tail, straps, the skirts of a coat. Each is pulled back to where the clips
// have it and stays behind when the body moves, so it needs no keys (docs/rendering_3d.md, Leaning, and joints that
// swing).
//
//     animator.springs.push_back({.joints = {"ponytail", "strap_l", "strap_r"}, .frequency = 2.5f,
//                                 .colliders = {{.joint = "head", .radius = 0.11f}}});

#if !defined(KIN_EXPERIMENTAL_3D)
#error "kin's 3D rendering is experimental: configure kin with -DKIN_EXPERIMENTAL_3D=ON"
#endif

#include <array>
#include <kin/render3d/animation3d.hpp>
#include <span>
#include <string>
#include <vector>

namespace kin {

// What swinging joints stay out of: a ball at a joint, or with `to` a capsule from there to that other joint. Names are
// the skeleton's, or the parts of a human (find_joint).
struct SpringCollider3D {
    std::string joint, to{};
    Vec3f offset{}; // of the ball (of a capsule, its first end) from its joint, in the joint's own axes
    f32 radius = 0.1f;
};

struct SpringJoints3D {
    // The first joint of each chain: it swings, and so do all the joints below it.
    std::vector<std::string> joints;
    f32 frequency = 2.0f;    // swings a second: low for long hair, high for a stiff strap
    f32 damping = 0.3f;      // how soon they come to rest: 0 never, 1 without swinging past it
    f32 drag = 0.2f;         // the part of the damping that is the air's: it holds them back as the body moves on
    f32 gravity = 1.0f;      // how much it pulls them when the body tips over; upright they hang as they were modelled
    f32 max_degrees = 60.0f; // the farthest a joint turns from the clips' pose
    f32 radius = 0.0f;       // of the joints themselves, against the colliders
    std::vector<SpringCollider3D> colliders{};

    // Written by swing_joints, not for setting. (Set `resolved_for` to null after changing the names above.)
    struct Link {
        u32 joint = 0;
        Vec3f tip{};            // where its bone ends, in its own axes
        Quatf rest{};           // its rotation in the model's space as it was modelled, undone
        Vec3f at{}, velocity{}; // the tip, in the world
        Vec3f goal{}, head{};   // where the clips had the tip, and the joint was, then
        Vec3f pace{};           // the goal's
        Quatf turn{};           // what it is turned by, in its parent's axes
    };
    std::vector<Link> links{};
    std::vector<std::array<i32, 2>> ends{}; // the colliders' joints
    Mat4f placement{};
    Vec3f pace{};         // the model's
    bool started = false; // else the next step takes the model's speed as it is: it was only just put here
    const Skeleton3D* resolved_for = nullptr;
};

// Swings `springs` on by `dt` seconds and turns their joints in `pose` and `world` (the joints' matrices in the model's
// space), the model standing at `placement` in the world. With no time gone by they stay turned as they were; after a
// quarter of a second or more unseen they start again from the pose; and a model put somewhere else takes them along.
// Joints with a weight in `held` are somebody else's (a ragdoll's).
void swing_joints(SpringJoints3D& springs, const Skeleton3D& skeleton, const Mat4f& placement, f32 dt, Pose3D& pose,
                  std::span<Mat4f> world, std::span<const f32> held = {});

} // namespace kin
