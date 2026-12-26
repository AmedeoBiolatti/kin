#pragma once
// The lit shaders without what a frame does not use. kin_features.inc.glsl guards each such feature with a
// specialization constant that is on; SDL_GPU cannot set those, so the module is edited before the driver sees it.
#include <kin/core/types.hpp>
#include <span>
#include <vector>

namespace kin::gpu {

// Bits, in the order of kin_features.inc.glsl's constant ids.
enum ShaderFeature : u32 {
    ShaderPortals = 1u << 0,
    ShaderSoftSun = 1u << 1,
    ShaderScreenReflections = 1u << 2,
    ShaderReflectionProbes = 1u << 3,
    ShaderLamps = 1u << 4,
    ShaderLightLists = 1u << 5,
    ShaderFill = 1u << 6,
    ShaderAreaLights = 1u << 7,
    ShaderChannels = 1u << 8,
    ShaderGiHistories = 1u << 9,
    ShaderGiChanges = 1u << 10,
    ShaderGiGroups = 1u << 11,
};
inline constexpr u32 shader_feature_count = 12, first_shader_feature_id = 900;

// The features a SPIR-V module has constants for; 0 for one made before them (or that is not SPIR-V).
u32 shader_features(std::span<const u8> spirv);
// The module with the constants of `without` off, the same size.
std::vector<u8> shader_without(std::span<const u8> spirv, u32 without);

} // namespace kin::gpu
