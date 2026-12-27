#pragma once

#include <kin/assets/image.hpp>
#include <kin/core/types.hpp>
#include <kin/renderer/texture.hpp>

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kin {

// A texture as the GPU stores it: block-compressed texels with their mip chain,
// read from a KTX2 or DDS file (decode_compressed_image) and made into a texture
// by Renderer2D::create_texture_compressed. Games hold no encoder: the files come
// from a tool, kin_pack's (kin_game's COMPRESS_TEXTURES) or another (docs/assets.md).
struct CompressedImage {
    // One mip level: its size in texels and its blocks, row by row from the top,
    // tightly packed (texture_level_bytes of them).
    struct Level {
        Vec2i size{};
        std::vector<u8> bytes;
    };

    TextureFormat format = TextureFormat::Bc1RgbaUnorm;
    Vec2i size{};              // of level 0
    std::vector<Level> levels; // level 0 (the largest) first, each half the last

    // True when the format holds sRGB colour.
    bool srgb() const { return texture_format_srgb(format); }
    // True when the format is compressed and every level has the size and the
    // bytes its place in the chain gives: what create_texture_compressed takes.
    bool valid() const;
};

// True when `bytes` start as a KTX2 or a DDS file does (whether they can be read
// is decode_compressed_image's answer).
bool is_compressed_image(std::span<const u8> bytes);

// A KTX2 file (the Khronos container) holding one 2D texture of a compressed
// TextureFormat, with its levels as stored (levelCount 0: one level). Empty, with
// the reason in `error`, for anything else: supercompressed files (Basis
// Universal, Zstandard, ZLIB) need a transcoder kin does not ship; 1D, 3D, array
// and cube-map textures, other formats, and a level index or level that does not
// fit the file or its size are refused. Never reads outside `bytes`.
std::optional<CompressedImage> decode_ktx2(std::span<const u8> bytes, std::string* error = nullptr);
// As decode_ktx2, for a DDS file of a BC format (a DX10 header, or the older DXT1,
// DXT5, ATI1/BC4U, ATI2/BC5U ones).
std::optional<CompressedImage> decode_dds(std::span<const u8> bytes, std::string* error = nullptr);
// decode_ktx2 or decode_dds, by the file's first bytes.
std::optional<CompressedImage> decode_compressed_image(std::span<const u8> bytes, std::string* error = nullptr);

// What a texture is made of (Renderer2D::create_texture): an ordinary image's
// pixels or a compressed file's blocks. Which is up to the file's bytes, not its
// name, as a pack may hold "rock.png" compressed (kin_game's COMPRESS_TEXTURES).
// Read it on a worker, and make the texture on the render thread.
struct TextureImage {
    Image pixels;
    std::optional<CompressedImage> compressed;

    bool valid() const { return compressed ? compressed->valid() : pixels.valid(); }
    Vec2i size() const { return compressed ? compressed->size : pixels.size; }
};

// Throws std::runtime_error, saying why, for a file that cannot be read.
TextureImage load_texture_image(const std::filesystem::path& path);
// Not valid, the reason logged, for bytes that are no image; `name` is for the log.
TextureImage decode_texture_image(std::span<const u8> bytes, std::string_view name = "image");

} // namespace kin
