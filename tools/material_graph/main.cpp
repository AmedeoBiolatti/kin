// kin_material_graph: material graphs (kin/render3d/material_graph3d.hpp) at the command line.
//
//   kin_material_graph check <graph>            its errors (each naming its node), else its parameters
//   kin_material_graph layout <graph>           controls and parameter packing as JSON (also accepts .kingraph.spv)
//   kin_material_graph instance <graph>         an editable .kinmaterials instance on stdout
//   kin_material_graph glsl <graph> <out>       its surface shader's GLSL (for kin_compile_surface_shader)
//   kin_material_graph cook <graph> [<out>]     cooked: its layout and every variant's SPIR-V, by glslc, in one file
//                                               (default <graph>.spv: where Assets3D::load_material_graph looks)
//   kin_material_graph nodes                    the node types and their inputs
//
// Exit status 1 when the graph doesn't compile, 2 for a usage error.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <kin/render3d/material_asset3d.hpp>
#include <kin/render3d/material_graph3d.hpp>
#include <sstream>
#include <string>
#include <string_view>

namespace {

int usage() {
    std::cerr << "usage: kin_material_graph check <graph> | glsl <graph> <out> | cook [--baked-lighting] <graph> [<out>]"
                 " | layout <graph> | instance <graph> | nodes\n";
    return 2;
}

std::string read(const std::filesystem::path& path, bool& ok) {
    std::ifstream in(path, std::ios::binary);
    ok = bool(in);
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

const char* type_name(kin::GraphType3D t) {
    switch (t) {
    case kin::GraphType3D::Float:
        return "float";
    case kin::GraphType3D::Vec2:
        return "vec2";
    case kin::GraphType3D::Vec3:
        return "vec3";
    case kin::GraphType3D::Vec4:
        return "vec4";
    case kin::GraphType3D::Texture:
        return "texture";
    }
    return "?";
}

} // namespace

int main(int argc, char** argv) {
    // (cook --baked-lighting: the variants reading baked lighting too; taken out wherever it is.)
    bool baked_lighting = false;
    for (int i = 1; i < argc; ++i)
        if (std::string_view(argv[i]) == "--baked-lighting") {
            baked_lighting = true;
            for (int j = i; j + 1 < argc; ++j)
                argv[j] = argv[j + 1];
            --argc;
            break;
        }
    if (argc < 2)
        return usage();
    const std::string_view command = argv[1];
    if (command == "nodes") {
        for (const auto& n : kin::material_graph_nodes3d()) {
            std::cout << n.type << "(";
            for (size_t i = 0; i < n.inputs.size(); ++i)
                std::cout << (i ? ", " : "") << n.inputs[i];
            std::cout << "): " << n.summary << '\n';
        }
        return 0;
    }
    const bool author = command == "layout" || command == "instance";
    if (argc < 3 || (!author && command != "check" && command != "glsl" && command != "cook") ||
        (command == "glsl" && argc < 4) || (author && argc != 3))
        return usage();
    const std::filesystem::path source = argv[2];
    bool ok = false;
    const std::string text = read(source, ok);
    if (!ok) {
        std::cerr << "kin_material_graph: cannot read " << source.string() << '\n';
        return 1;
    }
    const auto warnings = [&](const kin::CompiledMaterialGraph3D& graph) {
        for (const auto& w : graph.warnings)
            std::cerr << source.string() << ": warning: " << (w.node.empty() ? "" : w.node + ": ") << w.message << '\n';
    };
    if (command == "cook") {
        std::string why;
        const auto cooked = kin::cook_material_graph3d(text, &why, {.baked_lighting = baked_lighting});
        if (!cooked) {
            // An error a line, each naming the graph (as check's do): where a build's output points.
            std::istringstream lines(why.empty() ? std::string("it can't be cooked") : why);
            for (std::string line; std::getline(lines, line);)
                if (!line.empty())
                    std::cerr << source.string() << ": " << line << '\n';
            return 1;
        }
        warnings(cooked->graph);
        const std::filesystem::path out =
            argc > 3 ? std::filesystem::path(argv[3]) : std::filesystem::path(source.string() + ".spv");
        if (out.has_parent_path())
            std::filesystem::create_directories(out.parent_path());
        const auto bytes = kin::pack_cooked_material_graph3d(*cooked);
        std::ofstream file(out, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        if (!file) {
            std::cerr << "kin_material_graph: cannot write " << out.string() << '\n';
            return 1;
        }
        return 0;
    }
    kin::CompiledMaterialGraph3D graph;
    auto graph_path = source;
    if (author && source.extension() == ".spv") {
        std::string why;
        auto cooked = kin::unpack_cooked_material_graph3d(
            {reinterpret_cast<const kin::u8*>(text.data()), text.size()}, &why);
        if (!cooked) {
            std::cerr << source.string() << ": " << why << '\n';
            return 1;
        }
        graph = std::move(cooked->graph);
        graph_path.replace_extension();
    } else {
        graph = kin::compile_material_graph3d(text);
    }
    warnings(graph);
    if (!graph.ok()) {
        for (const auto& e : graph.errors)
            std::cerr << source.string() << ": " << (e.node.empty() ? "" : e.node + ": ") << e.message << '\n';
        return 1;
    }
    if (command == "glsl") {
        std::ofstream file(argv[3], std::ios::binary);
        file << graph.surface;
        return file ? 0 : 1;
    }
    if (command == "layout") {
        std::cout << kin::write_material_graph_layout3d(graph) << '\n';
        return 0;
    }
    if (command == "instance") {
        kin::MaterialsAsset3D instance;
        auto& m = instance.base.material;
        m.graph = graph_path;
        for (const auto& p : graph.parameters)
            if (p.type != kin::GraphType3D::Texture)
                m.params[p.name] = {.value = p.value, .count = p.size};
        const auto output = kin::write_materials3d_asset(instance);
        const auto parsed = kin::parse_materials3d_asset(output, source);
        if (!parsed) {
            std::cerr << kin::diagnostics3d_text(parsed.diagnostics) << '\n';
            return 1;
        }
        std::cout << output;
        return 0;
    }
    std::cout << (graph.name.empty() ? source.filename().string() : graph.name) << ": compiles\n";
    for (const auto& p : graph.parameters) {
        std::cout << "  ";
        if (!p.group.empty())
            std::cout << "[" << p.group << "] ";
        std::cout << p.name << ": " << (p.color ? "color" : type_name(p.type));
        if (!p.label.empty())
            std::cout << " (" << p.label << ")";
        if (p.type == kin::GraphType3D::Texture) {
            std::cout << (p.layered() ? " (layer " : " (slot ") << (p.layered() ? p.layer : kin::u32(p.slot))
                      << (p.srgb ? ", sRGB" : ", linear") << (p.data ? ", data" : "") << ")";
        } else {
            std::cout << " = ";
            for (kin::u32 i = 0; i < p.size; ++i)
                std::cout << (i ? ", " : "") << p.value[i];
            if (p.min)
                std::cout << " min " << *p.min;
            if (p.max)
                std::cout << " max " << *p.max;
            if (p.step)
                std::cout << " step " << *p.step;
            std::cout << " (shader_params[" << p.offset << "..])";
        }
        if (!p.description.empty())
            std::cout << "  " << p.description;
        std::cout << '\n';
    }
    return 0;
}
