#pragma once

#include <kin/assets/image.hpp>
#include <kin/assets/texture_file.hpp>
#include <kin/core/types.hpp>
#include <string_view>
#include <vector>

namespace kin {
class JobSystem;
}

namespace kin_pack {

// What an image holds, which decides its format and how its mips are made.
enum class TextureUse : kin::u8 {
    Colour, // sRGB colour, with or without alpha: BC7, its mips averaged in linear light
    Normal, // a tangent-space normal map: BC5 (x and y; the shaders make z), its mips averaged as directions
    Data,   // anything else (roughness, metalness, occlusion, masks): BC7, linear
};

// Changes when the same image would encode differently, for caches.
inline constexpr std::string_view texture_encoder_version = "bc7enc-1";

// `image` block-compressed, with its whole mip chain. Uses `jobs`' threads. The result does not depend on them.
kin::CompressedImage encode_texture(const kin::Image& image, TextureUse use, kin::JobSystem& jobs);
// How far the first level of `encoded` is from `image`: peak signal to noise in dB, over what the use reads (a normal
// map's x and y, else all four channels). 40 and more cannot be told apart; under 35 it shows.
kin::f64 texture_quality(const kin::Image& image, const kin::CompressedImage& encoded, TextureUse use);
inline constexpr kin::f64 least_texture_quality = 35.0;
// As a DDS file (a DX10 header), which decode_dds reads back.
std::vector<kin::u8> write_dds(const kin::CompressedImage& image);

} // namespace kin_pack
