#pragma once

#include "gpu_renderer3d.hpp"
#include "gpu_shadow_reach.hpp"

#include <algorithm>
#include <cmath>

namespace kin::gpu {

// Storage buffers' smallest sizes, so that the first frames of a growing scene don't each remake them.
inline constexpr u32 min_instance_buffer = 64 * 1024;
inline constexpr u32 min_previous_buffer = 32 * 1024;
inline constexpr u32 min_caster_list_buffer = 16 * 1024;
inline constexpr u32 min_joint_buffer = 64 * 1024;

// What _visible holds for a copy: whether the camera sees it, whether only the sun does (it may cast
// into view), and a bit for each cascade it casts into.
inline constexpr u8 camera_bit = 1;
inline constexpr u8 sun_bit = 2;
inline constexpr u8 in_view_bits = camera_bit | sun_bit;
inline constexpr u32 first_cascade_bit = 2;
static_assert(first_cascade_bit + max_shadow_cascades <= 8, "_visible is a byte a copy");
inline constexpr u8 cascade_bit(u32 k) {
    return static_cast<u8>(1u << (first_cascade_bit + k));
}
inline constexpr bool in_cascade(u8 visible, u32 k) {
    return (visible & cascade_bit(k)) != 0;
}
// The overlay's slice of the depth range: reverse Z, so in front of the scene's.
inline constexpr f32 overlay_split = 0.9f;

// A view's six bounding planes from its view-projection matrix, reverse Z:
// near at depth 1, far at 0. An infinite far plane has no normal.
inline GpuFrustum frustum_of(const Mat4f& m) {
    const auto row = [&](int r) { return Vec4f{m.at(r, 0), m.at(r, 1), m.at(r, 2), m.at(r, 3)}; };
    const Vec4f r0 = row(0), r1 = row(1), r2 = row(2), r3 = row(3);
    const auto add = [](Vec4f a, Vec4f b, f32 k) {
        return Vec4f{a.x + k * b.x, a.y + k * b.y, a.z + k * b.z, a.w + k * b.w};
    };
    GpuFrustum f;
    for (const Vec4f p :
         {add(r3, r0, 1.0f), add(r3, r0, -1.0f), add(r3, r1, 1.0f), add(r3, r1, -1.0f), add(r3, r2, -1.0f), r2}) {
        const f32 n = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
        if (n > 1e-6f) {
            f.planes[f.count++] = {p.x / n, p.y / n, p.z / n, p.w / n};
        }
    }
    return f;
}

inline bool sphere_in(const GpuFrustum& f, Vec3f c, f32 r) {
    for (u32 k = 0; k < f.count; ++k) {
        const Vec4f& p = f.planes[k];
        if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r) {
            return false;
        }
    }
    return true;
}

// Whether a sphere's shadow may fall in `f`: the sphere swept from `c` along
// `down` (the way the sun's light goes) as far as `length`, a capsule, not
// wholly outside any one plane.
inline bool shadow_in(const GpuFrustum& f, Vec3f c, f32 r, Vec3f down, f32 length) {
    const Vec3f e = c + down * length;
    for (u32 k = 0; k < f.count; ++k) {
        const Vec4f& p = f.planes[k];
        if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r && p.x * e.x + p.y * e.y + p.z * e.z + p.w < -r) {
            return false;
        }
    }
    return true;
}

inline GpuFrustum reach_subset(const GpuFrustum& full, u8 pending) {
    GpuFrustum subset;
    for (u32 k = 0; k < full.count; ++k)
        if (pending & (1u << k))
            subset.planes[subset.count++] = full.planes[k];
    return subset;
}

inline bool reach_in(const GpuFrustum& f, shadow_reach::Sweep& sweep) {
    return sweep.reaches({f.planes.data(), f.count});
}

// How far from `c` along `down` until the box is left (0 outside it).
inline f32 to_leave(const Bounds3D& box, Vec3f c, Vec3f down) {
    f32 t = 1e30f;
    const f32 from[3] = {c.x, c.y, c.z}, d[3] = {down.x, down.y, down.z};
    const f32 lo[3] = {box.min.x, box.min.y, box.min.z}, hi[3] = {box.max.x, box.max.y, box.max.z};
    for (int k = 0; k < 3; ++k) {
        if (d[k] > 1e-6f) {
            t = std::min(t, (hi[k] - from[k]) / d[k]);
        } else if (d[k] < -1e-6f) {
            t = std::min(t, (lo[k] - from[k]) / d[k]);
        }
    }
    return std::max(t, 0.0f);
}

// A copy's bounding sphere: its mesh's, moved and conservatively scaled, including shear from nested TRS.
inline f32 sphere_of(const Mat4f& t, Vec3f center, f32 radius, Vec3f& c, f32& r) {
    c = t.apply(center);
    const f32 scale = stretch_bound(t);
    r = radius * scale;
    return scale;
}

// Whether a mesh's draw casts into the extra shadow maps: as the sun's `caster` says, apart from the sun being on.
inline bool casts_into_local(const Material3D& m) {
    return (m.blend == Blend3D::Opaque || m.blend == Blend3D::Mask) && m.casts_shadow && !m.wireframe;
}

} // namespace kin::gpu
