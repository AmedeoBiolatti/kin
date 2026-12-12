#pragma once

#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <bit>
#include <span>
#include <utility>

namespace kin::gpu {

// A shadow-casting light's map side: its own, or the default; at most what the array is made for.
inline u32 local_resolution(const auto& light, const Lights3D& lights) {
    return std::clamp(light.shadow_resolution != 0 ? light.shadow_resolution : lights.local_shadow_resolution, 64u,
                      4096u);
}

// A map's side in the array: its light's resolution rounded up to a power of two, at most the array's `side`.
inline u32 local_map_size(u32 resolution, u32 side) {
    return std::min(std::bit_ceil(std::max(resolution, 1u)), side);
}

// Where a local map is in the array: its layer and its square's corner (texels) and side.
struct LocalPlace {
    u32 layer = 0, x = 0, y = 0, size = 0;
};

// Places `maps` (each its index in `places` and its power-of-two side, at most `side`) in an array of `side` x `side`
// layers: the largest first (then by index, so that the same maps land in the same places from frame to frame), each
// layer filled in Z order by squares of the map's side at multiples of it, so none overlap and a layer is full before
// the next is begun. Returns the layers used.
u32 pack_local_maps(u32 side, std::span<const std::pair<u32, u32>> maps, std::span<LocalPlace> places);

// Whether the view could see anything of a pyramid from `apex` out along `axis` (the face of a cube map: `tan_half` the
// tangent of its half angle, `far` its depth): the corners all behind one of the view's planes say no; conservative.
bool pyramid_in(const GpuFrustum& view, Vec3f apex, Vec3f axis, Vec3f up, f32 tan_half, f32 far);

bool valid_local_maps(const LocalShadows3D& shadows, const Scene3D& scene);

} // namespace kin::gpu
