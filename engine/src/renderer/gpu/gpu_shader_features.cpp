#include "gpu_shader_features.hpp"

#include <cstring>

namespace kin::gpu {

namespace {

// Calls fn(byte offset of the constant's instruction, its feature bit) for each feature constant that is on.
template <typename Fn> void each_feature(std::span<const u8> spirv, Fn&& fn) {
    constexpr u32 magic = 0x07230203u, op_decorate = 71, op_spec_constant_true = 48, op_function = 54, spec_id = 1;
    const auto word = [&](std::size_t i) {
        u32 value;
        std::memcpy(&value, spirv.data() + 4 * i, 4);
        return value;
    };
    const std::size_t words = spirv.size() / 4;
    if (spirv.size() % 4 || words < 5 || word(0) != magic)
        return;
    u32 ids[shader_feature_count]{}; // (0 is no id)
    for (std::size_t at = 5; at < words;) {
        const u32 count = word(at) >> 16, op = word(at) & 0xFFFFu;
        if (count == 0 || at + count > words || op == op_function)
            return; // (every constant comes before the first function)
        if (op == op_decorate && count == 4 && word(at + 2) == spec_id) {
            const u32 bit = word(at + 3) - first_shader_feature_id;
            if (bit < shader_feature_count)
                ids[bit] = word(at + 1);
        } else if (op == op_spec_constant_true && count == 3) {
            for (u32 bit = 0; bit < shader_feature_count; ++bit)
                if (ids[bit] == word(at + 2))
                    fn(4 * at, 1u << bit);
        }
        at += count;
    }
}

} // namespace

u32 shader_features(std::span<const u8> spirv) {
    u32 found = 0;
    each_feature(spirv, [&](std::size_t, u32 bit) { found |= bit; });
    return found;
}

std::vector<u8> shader_without(std::span<const u8> spirv, u32 without) {
    constexpr u32 spec_constant_false = 49u | 3u << 16;
    std::vector<u8> out(spirv.begin(), spirv.end());
    each_feature(spirv, [&](std::size_t at, u32 bit) {
        if (without & bit)
            std::memcpy(out.data() + at, &spec_constant_false, 4);
    });
    return out;
}

} // namespace kin::gpu
