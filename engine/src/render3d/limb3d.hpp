#pragma once

// An arm's or a leg's two bones, without the skeleton around them (solve_two_bone in kin/render3d/ik3d.hpp has it).

#include <algorithm>
#include <cmath>
#include <kin/render3d/ik3d.hpp>
#include <utility>

namespace kin {

// Two bones that end at `to`, or as near as their lengths let them: turned there from the way they lie now, the joint
// between them on the side it is on (`side` when they are straight).
inline std::pair<Vec3f, Vec3f> bones_to(Vec3f to, Vec3f upper, Vec3f lower, Vec3f side) {
    const f32 a = length(upper), b = length(lower);
    if (a <= 0.0f || b <= 0.0f || length(to) <= 0.0f || length(upper + lower) <= 0.0f)
        return {upper, lower};
    const f32 apart = std::clamp(length(to), std::max(std::fabs(a - b), 1e-3f * (a + b)), a + b);
    const Vec3f way = normalize(to), now = rotation_between(upper + lower, to).rotate(upper);
    const auto across = [&](Vec3f v) { return v - way * dot(way, v); };
    if (length(across(now)) > 1e-3f * a)
        side = now;
    if (length(across(side)) <= 0.0f)
        return {upper, lower};
    const f32 along = std::clamp((a * a + apart * apart - b * b) / (2.0f * a * apart), -1.0f, 1.0f);
    const Vec3f first = way * (a * along) + normalize(across(side)) * (a * std::sqrt(1.0f - along * along));
    return {first, way * apart - first};
}

} // namespace kin
