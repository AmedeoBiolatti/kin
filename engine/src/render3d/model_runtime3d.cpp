#include <kin/render3d/model3d.hpp>

namespace kin {

const AnimClip3D* Model3D::find_clip(std::string_view name, u32 skeleton) const {
    for (const AnimClip3D& clip : clips) {
        if (clip.skeleton == skeleton && clip.name == name) {
            return &clip;
        }
    }
    return nullptr;
}

Mat4f Model3D::part_transform(std::size_t part, std::span<const Mat4f> node_matrices) const {
    if (part >= parts.size()) {
        return {};
    }
    const ModelPart3D& p = parts[part];
    if (p.node < 0 || static_cast<std::size_t>(p.node) >= node_matrices.size()) {
        return p.transform;
    }
    return node_matrices[static_cast<std::size_t>(p.node)] * p.node_offset;
}

} // namespace kin
