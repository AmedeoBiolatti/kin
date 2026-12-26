#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <kin/render3d/scene3d.hpp>
#include <span>

namespace kin::gpu {

// Shared by voxel probe rays and native reflections. Two mat4s and a vec4 in both std140 and std430.
struct RayPortal {
    Mat4f to_entry, through;
    Vec4f opening;
};
static_assert(sizeof(RayPortal) == 144);
using RayPortals = std::array<RayPortal, 8>;

inline u32 pack_ray_portals(std::span<const PortalLink3D> links, RayPortals& portals) {
    u32 count = 0;
    for (const auto& [entry, exit] : links) {
        if (count == portals.size())
            break;
        const auto valid = [](const PortalPose3D& pose) {
            const auto q = pose.rotation;
            const f32 n = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
            return pose.size.x > 0 && pose.size.y > 0 && std::isfinite(pose.size.x) && std::isfinite(pose.size.y) &&
                   std::isfinite(n) && n > 1e-8f;
        };
        if (!valid(entry) || !valid(exit))
            continue;
        const Mat4f to_entry = Mat4f::rotation(entry.rotation.conjugate()) * Mat4f::translation(-entry.position);
        const Mat4f through = Mat4f::translation(exit.position) * Mat4f::rotation(portal_rotation(entry, exit)) *
                              Mat4f::translation(-entry.position);
        const auto finite = [](f32 n) { return std::isfinite(n); };
        if (!std::ranges::all_of(to_entry.m, finite) || !std::ranges::all_of(through.m, finite))
            continue;
        portals[count++] = {
            to_entry,
            through,
            {std::min(entry.size.x, exit.size.x) * .5f, std::min(entry.size.y, exit.size.y) * .5f, 0, 0}};
    }
    return count;
}

} // namespace kin::gpu
