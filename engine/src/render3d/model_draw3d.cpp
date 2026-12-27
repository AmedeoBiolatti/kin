#include "history3d.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <kin/platform/log.hpp>
#include <kin/render3d/model3d.hpp>
#include <kin/render3d/scene3d.hpp>
#include <limits>
#include <mutex>
#include <vector>

namespace kin {

namespace {
// draw_skinned(Model3D) is given the pose of the first skeleton only, so a part on another skin has nothing
// to move it. Said once for each model (by address: it is only a log, so a reused address costs a missed line, and the
// list stops growing at 64).
void warn_unposed_skin(const Model3D& model, const ModelPart3D& part) {
    static std::mutex mutex;
    static std::vector<const Model3D*> said;
    {
        const std::lock_guard lock{mutex};
        if (said.size() >= 64 || std::find(said.begin(), said.end(), &model) != said.end())
            return;
        said.push_back(&model);
    }
    KIN_LOG_WARN_F(
        "render", "3D: draw_skinned poses a model's first skeleton only: its parts on another skin are not drawn",
        (LogFields{{.name = "part", .value = part.name}, {.name = "skin", .value = std::to_string(part.skin)}}));
}

// Where a part is drawn for a pose of the model's node skeleton: Model3D::part_transform, or its place at rest when its
// node has no matrix among `nodes` or one that is not finite (said once: a pose of the wrong skeleton, or one gone
// wrong).
Mat4f node_posed(const Model3D& model, std::size_t index, std::span<const Mat4f> nodes) {
    const ModelPart3D& part = model.parts[index];
    if (part.node < 0) {
        return part.transform;
    }
    const std::size_t at = static_cast<std::size_t>(part.node);
    if (at < nodes.size() && std::all_of(nodes[at].m, nodes[at].m + 16, [](f32 x) { return std::isfinite(x); })) {
        return model.part_transform(index, nodes);
    }
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) {
        KIN_LOG_WARN_F("render",
                       "3D: a model's node pose lacks a part's matrix or it is not finite: the part is drawn at rest",
                       (LogFields{{.name = "part", .value = part.name},
                                  {.name = "node", .value = std::to_string(part.node)},
                                  {.name = "given", .value = std::to_string(nodes.size())}}));
    }
    return part.transform;
}
} // namespace

Status3D Scene3D::draw(const Model3D& model, const Mat4f& transform, Color tint, u32 id, u64 history_id) {
    const bool accepted = draw_operation(model, transform, tint, id, history_id);
    return status3d(accepted, _errors);
}

bool Scene3D::draw_operation(const Model3D& model, const Mat4f& transform, Color tint, u32 id, u64 history_id) {
    if (!_errors.empty())
        return false;
    draw_operation(model, transform, tint, id, std::span<const Material3D>{}, history_id);
    return _errors.empty();
}
Status3D Scene3D::draw(const Model3D& model, const Mat4f& transform, Color tint, u32 id,
                       std::span<const Material3D> materials, u64 history_id) {
    const bool accepted = draw_operation(model, transform, tint, id, materials, history_id);
    return status3d(accepted, _errors);
}

bool Scene3D::draw_operation(const Model3D& model, const Mat4f& transform, Color tint, u32 id,
                             std::span<const Material3D> materials, u64 history_id) {
    if (!_errors.empty())
        return false;
    if (!materials.empty() && materials.size() != model.parts.size())
        return fail_submission("material count must match model parts");
    if (model.parts.size() > std::numeric_limits<u32>::max() ||
        _instances.size() > std::numeric_limits<u32>::max() - model.parts.size())
        return fail_submission("model submission exceeds the draw index range");
    for (size_t i = 0; i < model.parts.size(); ++i) {
        const auto& part = model.parts[i];
        draw_operation(part.mesh, transform * part.transform, materials.empty() ? part.material : materials[i], tint,
                       id, detail::part_history3d(history_id, i));
    }
    return _errors.empty();
}

Status3D Scene3D::draw_skinned(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                               Color tint, u32 id, u64 history_id) {
    const bool accepted = draw_skinned_operation(model, joint_matrices, transform, tint, id, history_id);
    return status3d(accepted, _errors);
}

bool Scene3D::draw_skinned_operation(const Model3D& model, std::span<const Mat4f> joint_matrices,
                                     const Mat4f& transform, Color tint, u32 id, u64 history_id) {
    if (!_errors.empty())
        return false;
    draw_skinned_operation(model, joint_matrices, transform, tint, id, std::span<const Material3D>{}, history_id);
    return _errors.empty();
}
Status3D Scene3D::draw_skinned(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                               Color tint, u32 id, std::span<const Material3D> materials, u64 history_id) {
    const bool accepted = draw_skinned_operation(model, joint_matrices, transform, tint, id, materials, history_id);
    return status3d(accepted, _errors);
}

bool Scene3D::draw_skinned_operation(const Model3D& model, std::span<const Mat4f> joint_matrices,
                                     const Mat4f& transform, Color tint, u32 id, std::span<const Material3D> materials,
                                     u64 history_id) {
    if (!_errors.empty())
        return false;
    draw_skinned_operation(model, joint_matrices, transform, tint, id, materials, {}, history_id);
    return _errors.empty();
}
Status3D Scene3D::draw(const Model3D& model, const Mat4f& transform, std::span<const Mat4f> node_matrices, Color tint,
                       u32 id, u64 history_id) {
    const bool accepted = draw_operation(model, transform, node_matrices, tint, id, history_id);
    return status3d(accepted, _errors);
}

bool Scene3D::draw_operation(const Model3D& model, const Mat4f& transform, std::span<const Mat4f> node_matrices,
                             Color tint, u32 id, u64 history_id) {
    if (!_errors.empty())
        return false;
    for (std::size_t i = 0; i < model.parts.size(); ++i) {
        const ModelPart3D& part = model.parts[i];
        draw_operation(part.mesh, transform * node_posed(model, i, node_matrices), part.material, tint, id,
                       detail::part_history3d(history_id, i));
    }
    return _errors.empty();
}
Status3D Scene3D::draw_skinned(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                               Color tint, u32 id, std::span<const Material3D> materials,
                               std::span<const Mat4f> node_matrices, u64 history_id, std::span<const Mesh3D> meshes) {
    const bool accepted = draw_skinned_operation(model, joint_matrices, transform, tint, id, materials, node_matrices,
                                                 history_id, meshes);
    return status3d(accepted, _errors);
}

bool Scene3D::draw_skinned_operation(const Model3D& model, std::span<const Mat4f> joint_matrices,
                                     const Mat4f& transform, Color tint, u32 id, std::span<const Material3D> materials,
                                     std::span<const Mat4f> node_matrices, u64 history_id,
                                     std::span<const Mesh3D> meshes) {
    if (!_errors.empty())
        return false;
    if (!materials.empty() && materials.size() != model.parts.size())
        return fail_submission("material count must match model parts");
    if (!meshes.empty() && meshes.size() != model.parts.size())
        return fail_submission("mesh count must match model parts");
    // A part's own mesh, or the one given in its place (it must be skinned as the part is, with as many joints).
    const auto mesh_of = [&](std::size_t index) -> const Mesh3D& {
        const Mesh3D& own = model.parts[index].mesh;
        if (meshes.empty() || !meshes[index] || meshes[index].skinned() != own.skinned() ||
            meshes[index].skin_joint_count() > own.skin_joint_count())
            return own;
        return meshes[index];
    };
    // One range for the pose, as many matrices as the most any part uses (a part uses the first of them: its joints are
    // the skeleton's, in the skeleton's order).
    std::size_t need = 0;
    for (const ModelPart3D& part : model.parts) {
        if (part.mesh.skinned() && part.skin <= 0) { // the first skeleton's: the pose given is for it
            need = std::max<std::size_t>(need, part.mesh.skin_joint_count());
        }
    }
    if (model.parts.size() > std::numeric_limits<u32>::max() ||
        _instances.size() > std::numeric_limits<u32>::max() - model.parts.size() ||
        _skin_offsets.size() > std::numeric_limits<u32>::max() - model.parts.size() ||
        _joints.size() > std::numeric_limits<u32>::max() - need)
        return fail_submission("model submission exceeds the draw index range");
    if (joint_matrices.size() < need)
        return fail_submission("draw_skinned needs at least the model's joint matrix count");
    u32 first_joint = 0;
    bool copied = false;
    for (size_t part_index = 0; part_index < model.parts.size(); ++part_index) {
        const auto& part = model.parts[part_index];
        const auto& material = materials.empty() ? part.material : materials[part_index];
        if (part.mesh.skinned()) {
            if (part.skin > 0) {
                warn_unposed_skin(model, part);
                continue;
            }
            if (!copied) {
                copied = true;
                first_joint = static_cast<u32>(_joints.size());
                _joints.insert(_joints.end(), joint_matrices.begin(),
                               joint_matrices.begin() + static_cast<std::ptrdiff_t>(need));
            }
            add_skinned_copy(mesh_of(part_index), first_joint, transform, material, tint, id,
                             detail::part_history3d(history_id, part_index));
        } else {
            draw_operation(mesh_of(part_index),
                           transform *
                               (node_matrices.empty() ? part.transform : node_posed(model, part_index, node_matrices)),
                           material, tint, id, detail::part_history3d(history_id, part_index));
        }
    }
    return _errors.empty();
}

} // namespace kin
