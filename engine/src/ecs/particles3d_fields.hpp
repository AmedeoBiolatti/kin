#pragma once

#include <cmath>
#include <kin/core/math3d.hpp>

namespace kin::particle_fields {
inline bool scalar(f32 v) {
    return std::isfinite(v) && std::abs(v) <= 1e6f;
}
inline bool vector(Vec3f v) {
    return scalar(v.x) && scalar(v.y) && scalar(v.z);
}
} // namespace kin::particle_fields
