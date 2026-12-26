#pragma once

#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <cmath>

namespace kin::gpu {

// Whether `scene` asks for motion blur without temporal anti-aliasing (the view then runs TAA's passes for the velocity
// alone). Not in a view shading at a lower resolution (`render_scale` under 1), which needs real TAA.
inline bool blur_without_taa(const Scene3D& scene, f32 render_scale) {
    return scene.camera_effects.motion_blur.enabled && !scene.taa.enabled && render_scale >= 1.0f;
}

// Hashes for matching copies from one frame to the next.
inline u64 mix64(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

// MotionBlur3D's numbers for a view `height` pixels high: the radius (pixels) of a smear of one UV a frame along an
// axis' pixels, the longest radius, and the tile that holds it (at least 8 pixels; the gather reaches one tile round).
struct BlurShape {
    f32 scale = 0.0f, longest = 0.0f;
    u32 tile = 8;
};
inline BlurShape blur_shape(const MotionBlur3D& blur, f32 height, f32 frame_step) {
    BlurShape shape;
    const f32 shutter = std::clamp(blur.shutter_angle, 0.0f, 360.0f) / 360.0f;
    // The motion over 1 / target_fps seconds instead of the frame's: the frame's motion times their ratio.
    const f32 rate = blur.target_fps > 0.0f && frame_step > 0.0f
                         ? std::clamp(1.0f / (blur.target_fps * frame_step), 0.0f, 8.0f)
                         : 1.0f;
    shape.scale = 0.5f * shutter * rate; // half: the pixel is in the middle of its smear
    shape.longest = 0.5f * std::clamp(blur.max_length, 0.0f, 0.25f) * height;
    shape.tile = std::clamp(static_cast<u32>(std::ceil(shape.longest)), 8u, 64u);
    shape.longest = std::min(shape.longest, static_cast<f32>(shape.tile));
    return shape;
}

} // namespace kin::gpu
