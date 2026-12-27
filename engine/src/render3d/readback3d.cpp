#include <cstddef>
#include <cstring>
#include <kin/render3d/renderer3d.hpp>
#include <optional>
#include <utility>
#include <vector>

namespace kin {

Result3D<MeshData3D> Renderer3D::read_mesh(const Mesh3D& mesh) {
    _errors.clear();
    MeshData3D data;
    if (!mesh || !_backend || !_backend->read_mesh(*mesh.backend(), mesh.vertex_count(), data)) {
        fail3d(_errors, "Renderer3D::read_mesh", "the mesh could not be read back");
        return {std::nullopt, _errors};
    }
    return {std::move(data), {}};
}

Result3D<Renderer3D::TextureColors3D> Renderer3D::read_texture_colors(const Texture& texture, u32 max_side) {
    _errors.clear();
    TextureColors3D out;
    if (!texture || max_side == 0 || !_backend ||
        !_backend->read_texture_colors(texture, max_side, out.rgba, out.size) ||
        out.rgba.size() < std::size_t(out.size.x) * std::size_t(out.size.y) * 4) {
        fail3d(_errors, "Renderer3D::read_texture_colors", "not a 2D texture, or it could not be read back");
        return {std::nullopt, _errors};
    }
    return result3d(std::move(out));
}

Result3D<Renderer3D::EnvironmentPicture3D> Renderer3D::read_environment(const Environment3D& environment) {
    _errors.clear();
    EnvironmentPicture3D out;
    if (!environment || !_backend || !_backend->read_environment(environment.backend().get(), out.rgb, out.size)) {
        fail3d(_errors, "Renderer3D::read_environment", "no environment, or it could not be read back");
        return {std::nullopt, _errors};
    }
    return result3d(std::move(out));
}

Result3D<Renderer3D::EnvironmentPicture3D> Renderer3D::read_sky_environment() {
    _errors.clear();
    EnvironmentPicture3D out;
    if (!_backend || !_backend->read_environment(nullptr, out.rgb, out.size)) {
        fail3d(_errors, "Renderer3D::read_sky_environment", "no sky panorama made yet, or it could not be read back");
        return {std::nullopt, _errors};
    }
    return result3d(std::move(out));
}

Result3D<std::vector<f32>> Renderer3D::read_linear_texture(const Texture& texture) {
    _errors.clear();
    std::vector<u8> texels;
    Vec2i size{};
    if (!texture || texture.format() != TextureFormat::Rgba16Float || !_backend ||
        !_backend->read_texture(texture, texels, size) ||
        texels.size() < std::size_t(size.x) * std::size_t(size.y) * 8) {
        fail3d(_errors, "Renderer3D::read_linear_texture", "not an RGBA16F attachment, or it could not be read back");
        return {std::nullopt, _errors};
    }
    std::vector<f32> out(std::size_t(size.x) * std::size_t(size.y) * 4);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const u16 h = u16(texels[i * 2] | (texels[i * 2 + 1] << 8));
        const u32 sign = (h & 0x8000u) << 16, exponent = (h >> 10) & 0x1fu, mantissa = h & 0x3ffu;
        u32 bits;
        if (exponent == 0)
            bits = mantissa == 0 ? sign : [&] { // subnormal: normalised
                u32 e = 127 - 15 + 1, m = mantissa;
                while (!(m & 0x400u)) {
                    m <<= 1;
                    --e;
                }
                return sign | (e << 23) | ((m & 0x3ffu) << 13);
            }();
        else if (exponent == 31)
            bits = sign | 0x7f800000u | (mantissa << 13);
        else
            bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
        std::memcpy(&out[i], &bits, sizeof bits);
    }
    return {std::move(out), {}};
}

} // namespace kin
