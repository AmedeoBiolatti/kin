#include <algorithm>
#include <cmath>
#include <kin/render3d/mesh_clusters3d.hpp>
#include <kin/render3d/skeleton3d.hpp>

namespace kin {

std::vector<u32> MeshClusters3D::leaf_indices() const {
    std::vector<u32> out(static_cast<std::size_t>(leaf_triangles) * 3);
    std::size_t at = 0;
    for (u32 c = 0; c < leaf_count; ++c) {
        append_indices(c, out.data() + at);
        at += static_cast<std::size_t>(clusters[c].triangle_count) * 3;
    }
    return out;
}

MeshClusterInfo3D MeshClusters3D::info() const {
    MeshClusterInfo3D i;
    i.clusters = static_cast<u32>(clusters.size());
    i.levels = levels;
    i.roots = static_cast<u32>(roots.size());
    i.leaf_triangles = leaf_triangles;
    i.total_triangles = total_triangles;
    i.flat = flat;
    return i;
}

f32 cluster_scale_of(const Mat4f& t) {
    return stretch_bound(t);
}

ClusterCutTest3D::ClusterCutTest3D(const ClusterCutView3D& v) : view(v), scale(cluster_scale_of(v.transform)) {}

f32 ClusterCutTest3D::distance(Vec3f c, f32 r) const {
    if (view.orthographic) {
        return 1.0f;
    }
    const Vec3f to = c - view.eye;
    const f32 depth = dot(to, view.forward);
    // The nearest point of the sphere: in front of the camera's plane, along the view; astride it, as near as can be;
    // behind it, the sphere's surface.
    const f32 d = depth > r ? depth - r : depth < -r ? length(to) - r : 0.0f;
    return std::max(d, view.nearest);
}

bool ClusterCutTest3D::fine(f32 error, Vec3f center, f32 radius) const {
    if (error <= 0.0f) {
        return true;
    }
    if (!std::isfinite(error)) {
        return false;
    }
    // pixels = error * scale * per_unit / distance, at most `pixels`.
    return error * scale * view.per_unit <= view.pixels * distance(view.transform.apply(center), radius * scale);
}

bool ClusterCutTest3D::selected(const MeshCluster3D& c) const {
    return fine(c.error, c.center, c.radius) && !fine(c.parent_error, c.parent_center, c.parent_radius);
}

} // namespace kin
