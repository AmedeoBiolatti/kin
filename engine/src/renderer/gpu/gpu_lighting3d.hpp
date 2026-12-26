#pragma once

#include "gpu_frame3d.hpp"

#include <algorithm>

namespace kin::gpu {

GridLight grid_light(const PointLightSource3D&, f32 shadow_layer);
GridLight grid_light(const SpotLightSource3D&, f32 shadow_layer);

// An image of a lamp in the receiving room. Its distance to the receiver is the length of the
// two real segments together. Even a point needs only one shadow projection through the opening.
struct PortalLamp {
    SpotLightSource3D image;
    u32 link;
    bool point;
    u64 key; // link, lamp kind and source id (or list index)
    f32 importance;
    i32 slot = -1;

    GridLight packed() const;
};

// Voxel lighting also needs lamp images outside the frustum (camera == nullptr).
std::vector<PortalLamp> portal_lamps(const Scene3D& scene, const PortalSunPlan& plan, const GpuFrustum* camera,
                                     bool baked, std::size_t limit);

u64 portal_lamp_image_hash(const GridLight& image);
PortalLampRegions portal_lamp_regions(const PortalSunPlan& plan, std::span<const GridLight> images);
bool contains_region(const PortalLampRegions& regions, const PortalLampRegion& region);

// The shaders' output flag (FrameUniforms flags.x): 0 as it is, 1 sRGB-encoded (a gamma target), 2 compressed
// (ViewOptions3D::compress: x / (1 + x)) then encoded, 3 compressed only.
inline f32 output_flag(bool encode, bool compress) {
    return compress ? (encode ? 2.0f : 3.0f) : (encode ? 1.0f : 0.0f);
}

// The screen reflection buffer holds a full-size trace (three words per pixel), then the previous
// picture from half size down (up to six levels, two words per texel, including depth at level zero).
struct SsrLayout {
    u32 w = 1, h = 1;   // the trace's grid: a texel a pixel of the part rendered
    u32 pw = 1, ph = 1; // the pyramid's level 0: half that
    u32 levels = 0, pyramid_word = 0, words = 0;
};
// The reflections' buffer for a view `size` rendering `part` of it (View3D::set_render_size): the trace's grid (a texel
// a pixel: a half-size one stepped every reflected edge in twos) and the pyramid's levels (from half the part: it is
// read blurred) are the part's, where they sit and the buffer's words the whole's, so that a pyramid kept one frame is
// where the next reads it whatever part that one renders (it reads it at the grid it was kept at).
inline SsrLayout ssr_layout(Vec2i size, Vec2i part) {
    const auto whole = [](i32 v) { return std::max(1u, static_cast<u32>(v)); };
    const auto half = [](i32 v) { return std::max(1u, (static_cast<u32>(v) + 1) / 2); };
    SsrLayout l;
    l.w = whole(std::min(part.x, size.x));
    l.h = whole(std::min(part.y, size.y));
    l.pw = half(std::min(part.x, size.x));
    l.ph = half(std::min(part.y, size.y));
    l.pyramid_word = whole(size.x) * whole(size.y) * 3;
    l.words = l.pyramid_word;
    for (u32 w = half(size.x), h = half(size.y), levels = 0; levels < 6; ++levels) {
        l.words += w * h * 2;
        if (w == 1 && h == 1)
            break;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    for (u32 w = l.pw, h = l.ph; l.levels < 6;) {
        ++l.levels;
        if (w == 1 && h == 1)
            break;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    return l;
}

bool standard_cube(std::span<const LocalShadowView3D, cube_faces> faces, Vec3f position);

void put_local_map(LocalLightUniforms& lu, u32 m, const LocalShadowView3D& v, u32 resolution, f32 side, Vec3f position,
                   f32 bias, f32 normal_offset, f32 softness, f32 fade, u32 layer, u32 x, u32 y);

} // namespace kin::gpu
