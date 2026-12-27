#pragma once

#include <kin/core/types.hpp>

#include <algorithm>

namespace kin::texture_levels {

// Longer sides than any GPU samples. It also keeps every byte count below in range.
inline constexpr u32 MaxSide = 1u << 15;

// Levels in a whole chain, down to 1 x 1 (the longer side's).
inline u32 full_chain(Vec2i size) {
    u32 levels = 1;
    while ((std::max(size.x, size.y) >> levels) > 0) {
        ++levels;
    }
    return levels;
}

inline Vec2i level_size(Vec2i size, u32 level) {
    return {std::max(1, size.x >> level), std::max(1, size.y >> level)};
}

} // namespace kin::texture_levels
