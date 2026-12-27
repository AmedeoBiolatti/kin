// Lightmap UVs with xatlas (MIT): charts cut, flattened and packed into one square (kin/render3d/baked_lighting3d.hpp).

#include <algorithm>
#include <cmath>
#include <cstring>
#include <kin/assets/bake_cache.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <memory>
#ifdef KIN_ENABLE_LIGHTMAP_UV_GENERATION
#include <xatlas.h>
#endif

namespace kin {

bool lightmap_uv_overlaps(const MeshData3D& mesh) {
    if (!mesh.lightmapped())
        return false;
    // Texels of a square whose middle is well inside more than one triangle: past a few in a hundred, islands overlap
    // (neighbouring triangles share their edges' texels only).
    constexpr i32 side = 256;
    std::vector<u8> seen(static_cast<std::size_t>(side) * side, 0);
    u32 covered = 0, twice = 0;
    for (std::size_t t = 0; t < mesh.triangle_count(); ++t) {
        Vec2f p[3];
        for (std::size_t k = 0; k < 3; ++k) {
            const Vec2f uv = mesh.lightmap_uv[mesh.indices.empty() ? 3 * t + k : mesh.indices[3 * t + k]];
            p[k] = {uv.x * static_cast<f32>(side), uv.y * static_cast<f32>(side)};
        }
        const f32 area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y);
        if (std::fabs(area) < 1e-6f)
            continue;
        const auto lo = [](f32 a, f32 b, f32 c) {
            return std::clamp(static_cast<i32>(std::floor(std::min({a, b, c}))), 0, side - 1);
        };
        const auto hi = [](f32 a, f32 b, f32 c) {
            return std::clamp(static_cast<i32>(std::ceil(std::max({a, b, c}))), 0, side - 1);
        };
        for (i32 y = lo(p[0].y, p[1].y, p[2].y); y <= hi(p[0].y, p[1].y, p[2].y); ++y)
            for (i32 x = lo(p[0].x, p[1].x, p[2].x); x <= hi(p[0].x, p[1].x, p[2].x); ++x) {
                const Vec2f c{static_cast<f32>(x) + 0.5f, static_cast<f32>(y) + 0.5f};
                bool inside = true;
                for (u32 k = 0; k < 3 && inside; ++k) {
                    const Vec2f a = p[k], b = p[(k + 1) % 3], e{b.x - a.x, b.y - a.y};
                    const f32 d = (e.x * (c.y - a.y) - e.y * (c.x - a.x)) * (area > 0.0f ? 1.0f : -1.0f);
                    inside = d > 0.05f * std::sqrt(e.x * e.x + e.y * e.y); // a twentieth of a texel in
                }
                if (!inside)
                    continue;
                u8& n = seen[static_cast<std::size_t>(y) * side + static_cast<std::size_t>(x)];
                covered += n == 0;
                twice += n == 1;
                n = static_cast<u8>(std::min(n + 1, 2));
            }
    }
    return twice * 50 > covered;
}

Status3D generate_lightmap_uv(MeshData3D& mesh, const LightmapUvOptions3D& options) {
    const Result3D<LightmapLayout3D> layout = lay_out_lightmap_uv(mesh, options);
    if (!layout) {
        return status3d(false, layout.diagnostics);
    }
    return layout->apply(mesh) ? status3d(true) : status3d(false, {"generate_lightmap_uv: xatlas's mesh is not valid"});
}

Result3D<LightmapLayout3D> lay_out_lightmap_uv(const MeshData3D& mesh, const LightmapUvOptions3D& options) {
    const auto fail = [](std::string why) {
        return Result3D<LightmapLayout3D>{std::nullopt, {"generate_lightmap_uv: " + std::move(why)}};
    };
    if (Status3D valid = mesh.validate(); !valid) {
        return fail(valid.diagnostics.front());
    }
    if (mesh.skinned() || mesh.morphed()) {
        return fail("a skinned or morphed mesh cannot have lightmap UVs");
    }
    if (options.resolution < 16 || options.resolution > 8192) {
        return fail("the resolution is outside 16 to 8192");
    }
#ifndef KIN_ENABLE_LIGHTMAP_UV_GENERATION
    return fail("lightmap UV generation was disabled at build time (KIN_ENABLE_LIGHTMAP_UV_GENERATION=OFF)");
#else
    const std::unique_ptr<xatlas::Atlas, void (*)(xatlas::Atlas*)> atlas{xatlas::Create(), xatlas::Destroy};
    xatlas::MeshDecl decl;
    decl.vertexPositionData = &mesh.vertices[0].position;
    decl.vertexPositionStride = sizeof(MeshVertex3D);
    decl.vertexNormalData = &mesh.vertices[0].normal;
    decl.vertexNormalStride = sizeof(MeshVertex3D);
    decl.vertexCount = static_cast<u32>(mesh.vertices.size());
    if (!mesh.indices.empty()) {
        decl.indexData = mesh.indices.data();
        decl.indexCount = static_cast<u32>(mesh.indices.size());
        decl.indexFormat = xatlas::IndexFormat::UInt32;
    } else {
        decl.faceCount = static_cast<u32>(mesh.vertices.size() / 3);
    }
    if (const xatlas::AddMeshError error = xatlas::AddMesh(atlas.get(), decl); error != xatlas::AddMeshError::Success) {
        return fail(std::string("xatlas refused the mesh: ") + xatlas::StringForEnum(error));
    }
    // Texels a unit so that the charts fill about the square at the resolution asked for (they are packed into one
    // atlas, whatever its size, then scaled into [0, 1] by its larger side).
    f64 area = 0.0;
    for (std::size_t t = 0; t < mesh.triangle_count(); ++t) {
        const auto at = [&](std::size_t k) {
            return mesh.vertices[mesh.indices.empty() ? 3 * t + k : mesh.indices[3 * t + k]].position;
        };
        area += 0.5 * static_cast<f64>(length(cross(at(1) - at(0), at(2) - at(0))));
    }
    if (!(area > 0.0)) {
        return fail("the mesh has no area");
    }
    xatlas::ChartOptions charts;
    xatlas::PackOptions pack;
    pack.padding = options.padding;
    pack.bilinear = true;
    pack.texelsPerUnit = static_cast<f32>(0.75 * static_cast<f64>(options.resolution) / std::sqrt(area));
    pack.resolution = 0;
    xatlas::Generate(atlas.get(), charts, pack);
    if (atlas->meshCount != 1 || atlas->width == 0 || atlas->height == 0) {
        return fail("xatlas made no atlas");
    }
    const xatlas::Mesh& out = atlas->meshes[0];
    if (out.indexCount != mesh.triangle_count() * 3) {
        return fail("xatlas changed the number of triangles");
    }
    const f32 side = static_cast<f32>(std::max(atlas->width, atlas->height));
    LightmapLayout3D layout{lightmap_layout_key(mesh, options.resolution), {}, {}, {}};
    layout.source.resize(out.vertexCount);
    layout.uv.resize(out.vertexCount);
    for (u32 i = 0; i < out.vertexCount; ++i) {
        const xatlas::Vertex& v = out.vertexArray[i];
        layout.source[i] = v.xref;
        layout.uv[i] = {std::clamp(v.uv[0] / side, 0.0f, 1.0f), std::clamp(v.uv[1] / side, 0.0f, 1.0f)};
    }
    layout.indices.assign(out.indexArray, out.indexArray + out.indexCount);
    return result3d(std::move(layout));
#endif
}

LightmapLayoutKey3D lightmap_layout_key(const MeshData3D& mesh, u32 resolution) {
    BakeKey triangles{"lightmap-layout3d", 1};
    triangles.value(static_cast<u64>(mesh.vertices.size()));
    triangles.bytes(mesh.indices.data(), mesh.indices.size() * sizeof(u32));
    triangles.value(resolution);
    LightmapLayoutKey3D key{triangles.hash(), {}};
    if (mesh.vertices.empty()) {
        return key;
    }
    Vec3f lo = mesh.vertices[0].position, hi = lo;
    f64 middle[3]{}, weight = 0.0, area = 0.0;
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const Vec3f p = mesh.vertices[i].position;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        const f64 w = 1.0 + static_cast<f64>(i % 7); // the same points in another order are another mesh
        middle[0] += w * static_cast<f64>(p.x);
        middle[1] += w * static_cast<f64>(p.y);
        middle[2] += w * static_cast<f64>(p.z);
        weight += w;
    }
    for (std::size_t t = 0; t < mesh.triangle_count(); ++t) {
        const auto at = [&](std::size_t k) {
            return mesh.vertices[mesh.indices.empty() ? 3 * t + k : mesh.indices[3 * t + k]].position;
        };
        area += 0.5 * static_cast<f64>(length(cross(at(1) - at(0), at(2) - at(0))));
    }
    key.shape = {lo.x,
                 lo.y,
                 lo.z,
                 hi.x,
                 hi.y,
                 hi.z,
                 static_cast<f32>(std::sqrt(area)),
                 static_cast<f32>(middle[0] / weight),
                 static_cast<f32>(middle[1] / weight),
                 static_cast<f32>(middle[2] / weight)};
    return key;
}

bool LightmapLayoutKey3D::matches(const LightmapLayoutKey3D& other) const {
    if (triangles != other.triangles) {
        return false;
    }
    // A ten-thousandth of its size: far more than rounding, far less than an edit.
    const f32 size = std::max({shape[3] - shape[0], shape[4] - shape[1], shape[5] - shape[2], 1e-6f});
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (!(std::fabs(shape[i] - other.shape[i]) <= size * 1e-4f)) {
            return false;
        }
    }
    return true;
}

bool LightmapLayout3D::apply(MeshData3D& mesh) const {
    if (source.empty() || uv.size() != source.size() || indices.size() != mesh.triangle_count() * 3 || mesh.skinned() ||
        mesh.morphed()) {
        return false;
    }
    MeshData3D out;
    out.vertices.reserve(source.size());
    for (const u32 from : source) {
        if (from >= mesh.vertices.size()) {
            return false;
        }
        out.vertices.push_back(mesh.vertices[from]);
    }
    // (Every corner still the vertex it was: a layout for other triangles would show another mesh.)
    for (std::size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] >= source.size() ||
            source[indices[i]] != (mesh.indices.empty() ? static_cast<u32>(i) : mesh.indices[i])) {
            return false;
        }
    }
    out.indices = indices;
    out.lightmap_uv = uv;
    if (!out.validate()) {
        return false;
    }
    mesh.vertices = std::move(out.vertices);
    mesh.indices = std::move(out.indices);
    mesh.lightmap_uv = std::move(out.lightmap_uv);
    return true;
}

namespace {
constexpr std::string_view layouts_magic = "KLL1";
}

std::string write_lightmap_layouts(const LightmapLayouts3D& layouts) {
    std::string out{layouts_magic};
    const auto put = [&](const void* data, std::size_t size) { out.append(static_cast<const char*>(data), size); };
    const u32 count = static_cast<u32>(layouts.size());
    put(&count, sizeof(count));
    for (const std::shared_ptr<const LightmapLayout3D>& layout : layouts) {
        const u32 sizes[2]{static_cast<u32>(layout->source.size()), static_cast<u32>(layout->indices.size())};
        put(&layout->key.triangles, sizeof(layout->key.triangles));
        put(layout->key.shape.data(), sizeof(layout->key.shape));
        put(sizes, sizeof(sizes));
        put(layout->source.data(), layout->source.size() * sizeof(u32));
        put(layout->uv.data(), layout->uv.size() * sizeof(Vec2f));
        put(layout->indices.data(), layout->indices.size() * sizeof(u32));
    }
    return out;
}

std::shared_ptr<const LightmapLayouts3D> read_lightmap_layouts(std::string_view bytes) {
    if (!bytes.starts_with(layouts_magic)) {
        return nullptr;
    }
    bytes.remove_prefix(layouts_magic.size());
    const auto take = [&](void* to, std::size_t size) {
        if (size > bytes.size()) {
            return false;
        }
        if (size > 0) {
            std::memcpy(to, bytes.data(), size);
        }
        bytes.remove_prefix(size);
        return true;
    };
    u32 count = 0;
    if (!take(&count, sizeof(count))) {
        return nullptr;
    }
    auto out = std::make_shared<LightmapLayouts3D>();
    for (u32 i = 0; i < count; ++i) {
        auto layout = std::make_shared<LightmapLayout3D>();
        u32 sizes[2]{};
        if (!take(&layout->key.triangles, sizeof(layout->key.triangles)) ||
            !take(layout->key.shape.data(), sizeof(layout->key.shape)) || !take(sizes, sizeof(sizes)) ||
            sizes[0] > bytes.size() / (sizeof(u32) + sizeof(Vec2f)) || sizes[1] > bytes.size() / sizeof(u32)) {
            return nullptr;
        }
        layout->source.resize(sizes[0]);
        layout->uv.resize(sizes[0]);
        layout->indices.resize(sizes[1]);
        if (!take(layout->source.data(), sizes[0] * sizeof(u32)) ||
            !take(layout->uv.data(), sizes[0] * sizeof(Vec2f)) ||
            !take(layout->indices.data(), sizes[1] * sizeof(u32))) {
            return nullptr;
        }
        out->push_back(std::move(layout));
    }
    return bytes.empty() ? out : nullptr;
}

} // namespace kin
