#pragma once

#include <cmath>
#include <kin/ecs/render3d.hpp>

namespace kin {

// Only the animated constructor binds these methods and builds the queries.
// The shared frame and collection loops need no references to the solvers.
struct WorldRenderState3D::Animation {
    explicit Animation(flecs::world& world);
    decltype(&WorldRenderState3D::advance_animators) advance;
    decltype(&WorldRenderState3D::solve_animators) solve;
    decltype(&WorldRenderState3D::prepare_joint_attachments) prepare;
    decltype(&WorldRenderState3D::collect_skinned) collect;
    decltype(&WorldRenderState3D::animated_nodes) nodes;

    static bool finite_matrix(const Mat4f& m) {
        for (auto value : m.m)
            if (!std::isfinite(value))
                return false;
        return true;
    }

    u64 step = 0;    // counts animate()
    f64 clock = 0.0; // the seconds they made, and the last of them
    f32 step_seconds = 0.0f;
    Pose3D drawn_pose, leaning_pose; // drawn_pose()'s and solve_pose()'s, reused
    flecs::query<JointAttachment3D> attachments;
    std::array<EcsId, max_joint_attachments3d> attachment_poses{};
    std::size_t attachment_pose_count = 0, active_attachments = 0;
    u64 attachment_frame = 0;
    flecs::query<const SkinnedMeshRenderer3D*, const ModelRenderer3D*, Animator3D, Transform3D*>
        animators; // optional renderers/transform: clear stale events even after renderer removal
    flecs::query<const WorldTransform3D, const SkinnedMeshRenderer3D, Animator3D*, const RenderTransform3D*>
        skinned;                     // the animator is optional
    std::vector<Mat4f> pose_scratch; // collect()'s matrices of one entity, reused
    Pose3D rest_pose;                // a skeleton's rest pose for a model with no animator, reused
};

} // namespace kin
