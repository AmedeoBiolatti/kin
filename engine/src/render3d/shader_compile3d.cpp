#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <kin/platform/log.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/shader_compiler.hpp>
#include <string>
#include <utility>
#include <vector>

namespace kin {

Result3D<MaterialShader3D> Renderer3D::compile_material_shader(const std::filesystem::path& source) {
    auto value = compile_material_shader_operation(source);
    return result3d(std::move(value), _errors);
}

MaterialShader3D Renderer3D::compile_material_shader_operation(const std::filesystem::path& source) {
    _errors.clear();
    std::string why;
    MaterialShader3D shader;
    if (!_backend) {
        why = "3D is not available";
    } else {
#if KIN_HAS_GPU_RENDERER
        if (const auto spirv = compile_glsl(source, ShaderStage::Fragment, &why)) {
            shader = create_material_shader_operation(*spirv);
            if (!shader)
                why = "the device refused the shader";
        }
#else
        why = "runtime SPIR-V compilation is not available on this renderer; export a target-specific shader asset";
#endif
    }
    if (!shader.valid()) {
        KIN_LOG_WARN_F("render", "3D: material shader not made",
                       (LogFields{{.name = "path", .value = source.string()}, {.name = "reason", .value = why}}));
    }
    if (!shader)
        fail3d(_errors, "Renderer3D::compile_material_shader(" + source.string() + ")", why);
    else
        _errors.clear();
    return shader;
}

bool surface_has_alpha(std::string_view surface) {
    return surface.find("kin_surface_alpha") != std::string_view::npos;
}

bool surface_has_offset(std::string_view surface) {
    return surface.find("vec3 kin_surface_offset() {") != std::string_view::npos;
}

std::string surface_shader_source(std::string_view surface, SurfaceVariant3D variant) {
    if (surface_vertex_variant(u32(variant))) {
        // A vertex variant: the offset's prelude, the surface's offset, then the stock vertex shader's body.
        static constexpr const char* bodies[] = {"kin_mesh_vertex.inc.glsl",    "kin_mesh_vertex.inc.glsl",
                                                 "kin_mesh_vertex.inc.glsl",    "kin_prepass_vertex.inc.glsl",
                                                 "kin_prepass_vertex.inc.glsl", "kin_prepass_velocity_vertex.inc.glsl",
                                                 "kin_shadow_vertex.inc.glsl",  "kin_shadow_vertex.inc.glsl"};
        std::string source = "#version 450 core\n#define KIN_SURFACE_VERTEX\n#include \"kin_surface_vertex.inc.glsl\"\n"
                             "#line 1\n";
        source += surface;
        if (!surface.empty() && surface.back() != '\n')
            source += '\n';
        source += std::string("#include \"") + bodies[u32(variant) - surface_vertex_variant3d] + "\"\n";
        return source;
    }
    if (u32(variant) >= surface_mask_variant3d && u32(variant) < surface_vertex_variant3d) {
        // A cut-out pass's shader: its body (inputs, the cut-out's resources, main), then the surface's alpha.
        static constexpr const char* bodies[] = {"kin_shadow_mask.inc.glsl", "kin_pick_mask.inc.glsl",
                                                 "kin_prepass_mask.inc.glsl", "kin_prepass_velocity_mask.inc.glsl",
                                                 "kin_visibility_mask.inc.glsl"};
        std::string source = std::string("#version 450 core\n#define KIN_SURFACE_MASK\n"
                                         "#define KIN_SURFACE_ALPHA kin_surface_alpha\n#include \"") +
                             bodies[u32(variant) - surface_mask_variant3d] + "\"\n#line 1\n";
        source += surface;
        if (!surface.empty() && surface.back() != '\n')
            source += '\n';
        return source;
    }
    // KIN_SURFACE before the first half: its Material block then holds the surface's parameters. The surface's own
    // lines are numbered from 1, so glslc's messages point into its file.
    std::string source = "#version 450 core\n"
                         "#define KIN_SURFACE kin_surface\n"
                         "#include \"kin_mesh_surface.inc.glsl\"\n"
                         "#line 1\n";
    source += surface;
    if (!surface.empty() && surface.back() != '\n')
        source += '\n';
    source += "#include \"kin_mesh_main.inc.glsl\"\n";
    return source;
}

std::span<const char* const> surface_variant_defines(SurfaceVariant3D variant) {
    // As mesh.frag, mesh_fog.frag, mesh_light.frag ... mesh_velocity_light_fog.frag define them.
    static constexpr std::array<const char*, 5> all{"KIN_VELOCITY", "KIN_LIGHTS", "KIN_GI", "KIN_LIGHT_GRID",
                                                    "KIN_FOG"};
    static constexpr std::array<const char*, 4> lights_fog{"KIN_LIGHTS", "KIN_GI", "KIN_LIGHT_GRID", "KIN_FOG"};
    static constexpr std::array<const char*, 2> velocity_fog{"KIN_VELOCITY", "KIN_FOG"};
    static constexpr std::array<const char*, 5> materials{"KIN_DRAW_MATERIALS", "KIN_LIGHTS", "KIN_GI",
                                                          "KIN_LIGHT_GRID", "KIN_FOG"};
    static constexpr std::array<const char*, 2> materials_fog{"KIN_DRAW_MATERIALS", "KIN_FOG"};
    const std::span<const char* const> every{all}, lit{lights_fog}, moving{velocity_fog};
    switch (variant) {
    case SurfaceVariant3D::Plain:
        return {};
    case SurfaceVariant3D::Fog:
        return lit.subspan(3, 1);
    case SurfaceVariant3D::Lights:
        return lit.first(3);
    case SurfaceVariant3D::LightsFog:
        return lit;
    case SurfaceVariant3D::Velocity:
        return moving.first(1);
    case SurfaceVariant3D::VelocityFog:
        return moving;
    case SurfaceVariant3D::VelocityLights:
        return every.first(4);
    case SurfaceVariant3D::VelocityLightsFog:
        return every;
    case SurfaceVariant3D::Material:
        return std::span<const char* const>{materials}.first(1);
    case SurfaceVariant3D::MaterialFog:
        return materials_fog;
    case SurfaceVariant3D::MaterialLights:
        return std::span<const char* const>{materials}.first(4);
    case SurfaceVariant3D::MaterialLightsFog:
        return materials;
    case SurfaceVariant3D::VertexMeshVelocity:
    case SurfaceVariant3D::VertexPrepassVelocity: // (the pre-pass's body is its own; the define does no harm)
        return moving.first(1);
    case SurfaceVariant3D::VertexMeshIndexed:
    case SurfaceVariant3D::VertexPrepassIndexed: {
        static constexpr std::array<const char*, 1> indexed{"KIN_INDEXED"};
        return indexed;
    }
    case SurfaceVariant3D::VertexShadowMask: {
        static constexpr std::array<const char*, 1> shadow_mask{"KIN_SHADOW_MASK"};
        return shadow_mask;
    }
    case SurfaceVariant3D::Baked:
    case SurfaceVariant3D::BakedFog:
    case SurfaceVariant3D::VelocityBaked:
    case SurfaceVariant3D::VelocityBakedFog: {
        // As mesh_baked*.frag: the light variants with KIN_BAKED, by fog + 2 velocity.
        static constexpr std::array<std::array<const char*, 6>, 4> sets{{
            {"KIN_LIGHTS", "KIN_GI", "KIN_LIGHT_GRID", "KIN_BAKED"},
            {"KIN_LIGHTS", "KIN_GI", "KIN_LIGHT_GRID", "KIN_BAKED", "KIN_FOG"},
            {"KIN_LIGHTS", "KIN_GI", "KIN_LIGHT_GRID", "KIN_BAKED", "KIN_VELOCITY"},
            {"KIN_LIGHTS", "KIN_GI", "KIN_LIGHT_GRID", "KIN_BAKED", "KIN_VELOCITY", "KIN_FOG"},
        }};
        static constexpr std::array<u32, 4> counts{4, 5, 5, 6};
        const u32 k = u32(variant) - surface_baked_variant3d;
        return std::span<const char* const>{sets[k]}.first(counts[k]);
    }
    default: // the cut-outs' (their wrapper defines what they need), the plain vertex variants'
        break;
    case SurfaceVariant3D::Count:
        break;
    }
    return {};
}

Result3D<SurfaceShader3D> Renderer3D::compile_surface_shader(const std::filesystem::path& source) {
    auto value = compile_surface_shader_operation(source);
    return result3d(std::move(value), _errors);
}

SurfaceShader3D Renderer3D::compile_surface_shader_operation(const std::filesystem::path& source) {
    _errors.clear();
    std::ifstream in(source, std::ios::binary);
    if (!in) {
        fail3d(_errors, "Renderer3D::compile_surface_shader(" + source.string() + ")", "the surface could not be read");
        return {};
    }
    const std::string surface{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    return compile_surface_text_operation(surface, "Renderer3D::compile_surface_shader(" + source.string() + ")");
}

SurfaceShader3D Renderer3D::compile_surface_text_operation(const std::string& surface, const std::string& label) {
    _errors.clear();
    std::string why;
    SurfaceShader3D shader;
    if (!_backend) {
        why = "3D is not available";
    } else if (auto own = _backend->create_surface_source(surface)) {
        shader = SurfaceShader3D{std::move(own)}; // a backend that compiles the source itself (WebGL2)
    } else {
        // glslc compiles files: each variant's wrapped source goes to one (the main ones share theirs).
        static std::atomic<u32> counter{0};
        const std::string stem =
            "kin-surface-" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) + "-" + std::to_string(counter++);
        const bool alpha = surface_has_alpha(surface), offset = surface_has_offset(surface);
        std::array<std::vector<u8>, surface_variant_count3d> compiled;
        std::vector<std::filesystem::path> files;
        bool ok = true;
        for (u32 i = 0; i < surface_variant_count3d && ok; ++i) { // (all of them, the merged draws' too)
            const bool vertex = surface_vertex_variant(i),
                       mask = i >= surface_mask_variant3d && i < surface_vertex_variant3d;
            if ((mask && !alpha) || (vertex && !offset))
                continue;
            const auto file = std::filesystem::temp_directory_path() /
                              (stem + (mask || vertex ? "-" + std::to_string(i) : std::string()) +
                               (vertex ? ".vert.glsl" : ".frag.glsl"));
            if (std::ranges::find(files, file) == files.end()) {
                std::ofstream out(file, std::ios::binary);
                out << surface_shader_source(surface, SurfaceVariant3D(i));
                files.push_back(file);
            }
            // Optimised, as cooked graphs are: what development sees is what a game ships.
            auto spirv = compile_glsl(file, vertex ? ShaderStage::Vertex : ShaderStage::Fragment, &why,
                                      surface_variant_defines(SurfaceVariant3D(i)), true);
            ok = spirv.has_value();
            if (ok)
                compiled[i] = std::move(*spirv);
        }
        std::error_code ignored;
        for (const auto& file : files)
            std::filesystem::remove(file, ignored);
        if (ok) {
            std::array<std::span<const u8>, surface_variant_count3d> views;
            for (u32 i = 0; i < surface_variant_count3d; ++i)
                views[i] = compiled[i];
            shader = create_surface_shader_operation(views);
            if (!shader)
                why = "the device refused the surface shader";
        }
    }
    if (!shader.valid())
        KIN_LOG_WARN_F("render", "3D: surface shader not made",
                       (LogFields{{.name = "what", .value = label}, {.name = "reason", .value = why}}));
    if (!shader)
        fail3d(_errors, label, why);
    else
        _errors.clear();
    return shader;
}

} // namespace kin
