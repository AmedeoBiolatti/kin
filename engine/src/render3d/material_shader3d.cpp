#include <array>
#include <kin/render3d/renderer3d.hpp>
#include <span>
#include <utility>

namespace kin {

Result3D<MaterialShader3D> Renderer3D::create_material_shader(std::span<const u8> spirv) {
    auto value = create_material_shader_operation(spirv);
    return result3d(std::move(value), _errors);
}

MaterialShader3D Renderer3D::create_material_shader_operation(std::span<const u8> spirv) {
    _errors.clear();
    if (!_backend || spirv.empty()) {
        fail3d(_errors, "Renderer3D::create_material_shader", _backend ? "empty SPIR-V" : "3D is not available");
        return {};
    }
    MaterialShader3D shader{_backend->create_material_shader(spirv)};
    if (!shader)
        fail3d(_errors, "Renderer3D::create_material_shader", "device refused shader");
    return shader;
}

Result3D<SurfaceShader3D>
Renderer3D::create_surface_shader(std::span<const std::span<const u8>, surface_variant_count3d> spirv) {
    auto value = create_surface_shader_operation(spirv);
    return result3d(std::move(value), _errors);
}

SurfaceShader3D
Renderer3D::create_surface_shader_operation(std::span<const std::span<const u8>, surface_variant_count3d> spirv) {
    _errors.clear();
    if (!_backend) {
        fail3d(_errors, "Renderer3D::create_surface_shader", "3D is not available");
        return {};
    }
    for (u32 i = 0; i < surface_required_variants3d; ++i)
        if (spirv[i].empty()) {
            fail3d(_errors, "Renderer3D::create_surface_shader", "empty SPIR-V");
            return {};
        }
    SurfaceShader3D shader{_backend->create_surface_shader(spirv)};
    if (!shader)
        fail3d(_errors, "Renderer3D::create_surface_shader", "the backend refused the surface shader");
    return shader;
}

Result3D<MaterialGraphShader3D> Renderer3D::create_material_graph(const CookedMaterialGraph3D& cooked) {
    // A backend that compiles shaders itself (WebGL2) takes the graph's GLSL, which cooked graphs carry since
    // version 5.
    if (_backend && !cooked.graph.surface.empty()) {
        if (auto own = _backend->create_surface_source(cooked.graph.surface)) {
            _errors.clear();
            return result3d(MaterialGraphShader3D{SurfaceShader3D{std::move(own), cooked.graph.traits}, cooked.graph},
                            {});
        }
        if (cooked.spirv[0].empty()) { // nothing else to make it from
            _errors.clear();
            fail3d(_errors, "Renderer3D::create_material_graph", "the backend refused the surface's GLSL");
            return result3d(MaterialGraphShader3D{}, _errors);
        }
    }
    std::array<std::span<const u8>, surface_variant_count3d> views;
    for (u32 i = 0; i < surface_variant_count3d; ++i)
        views[i] = cooked.spirv[i];
    MaterialGraphShader3D made{SurfaceShader3D{create_surface_shader_operation(views).backend(), cooked.graph.traits},
                               cooked.graph};
    if (!made.surface)
        return result3d(MaterialGraphShader3D{}, _errors);
    return result3d(std::move(made), {});
}

} // namespace kin
