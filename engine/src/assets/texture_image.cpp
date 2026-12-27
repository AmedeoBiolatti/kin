#include <kin/assets/content.hpp>
#include <kin/assets/texture_file.hpp>
#include <kin/platform/log.hpp>

#include <stdexcept>
#include <string>

namespace kin {

TextureImage load_texture_image(const std::filesystem::path& path) {
    const std::optional<ContentBytes> file = view_content_file(path);
    const std::span<const u8> bytes =
        file ? std::span{reinterpret_cast<const u8*>(file->bytes.data()), file->bytes.size()} : std::span<const u8>{};
    if (!is_compressed_image(bytes)) {
        return {load_image(path), std::nullopt}; // (it says why itself, a missing file included)
    }
    std::string error;
    TextureImage out{{}, decode_compressed_image(bytes, &error)};
    if (!out.compressed) {
        throw std::runtime_error(path.string() + ": " + error);
    }
    return out;
}

TextureImage decode_texture_image(std::span<const u8> bytes, std::string_view name) {
    if (!is_compressed_image(bytes)) {
        return {decode_image(bytes, name), std::nullopt};
    }
    std::string error;
    TextureImage out{{}, decode_compressed_image(bytes, &error)};
    if (!out.compressed) {
        KIN_LOG_ERROR_F("asset", "compressed image not read",
                        (LogFields{{.name = "name", .value = std::string{name}}, {.name = "error", .value = error}}));
    }
    return out;
}

} // namespace kin
