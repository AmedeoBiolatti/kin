#include <kin/assets/texture_file.hpp>

#include "texture_levels.hpp"

namespace kin {

bool CompressedImage::valid() const {
    using namespace texture_levels;
    if (!texture_format_compressed(format) || size.x <= 0 || size.y <= 0 || size.x > static_cast<i32>(MaxSide) ||
        size.y > static_cast<i32>(MaxSide) || levels.empty() || levels.size() > full_chain(size)) {
        return false;
    }
    for (std::size_t i = 0; i < levels.size(); ++i) {
        const Vec2i expected = level_size(size, static_cast<u32>(i));
        if (levels[i].size != expected || levels[i].bytes.size() != texture_level_bytes(format, expected)) {
            return false;
        }
    }
    return true;
}

} // namespace kin
