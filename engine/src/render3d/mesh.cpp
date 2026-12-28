#include <algorithm>
#include <cmath>
#include <kin/render3d/mesh3d.hpp>
#include <string>

namespace kin {

namespace {

constexpr f32 pi = 3.14159265358979323846f;

bool finite(Vec3f v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// The cofactor matrix of `m`'s linear part: turns normals as `m` turns the
// shape (the inverse transpose times the determinant, here made positive so
// a mirror doesn't turn them in; normals are normalized after).
Mat4f normal_matrix(const Mat4f& m) {
    const Vec3f c0{m.at(0, 0), m.at(1, 0), m.at(2, 0)};
    const Vec3f c1{m.at(0, 1), m.at(1, 1), m.at(2, 1)};
    const Vec3f c2{m.at(0, 2), m.at(1, 2), m.at(2, 2)};
    const f32 sign = dot(c0, cross(c1, c2)) < 0.0f ? -1.0f : 1.0f;
    const Vec3f n0 = cross(c1, c2) * sign, n1 = cross(c2, c0) * sign, n2 = cross(c0, c1) * sign;
    Mat4f r;
    for (int row = 0; row < 3; ++row) {
        r.at(row, 0) = (&n0.x)[row];
        r.at(row, 1) = (&n1.x)[row];
        r.at(row, 2) = (&n2.x)[row];
    }
    return r;
}

// A flat quad (two triangles) a, b, c, d counter-clockwise from the front.
void quad(MeshData3D& mesh, Vec3f a, Vec3f b, Vec3f c, Vec3f d) {
    const Vec3f n = normalize(cross(b - a, c - a));
    const u32 base = static_cast<u32>(mesh.vertices.size());
    mesh.vertices.push_back({a, n, {0.0f, 1.0f}});
    mesh.vertices.push_back({b, n, {1.0f, 1.0f}});
    mesh.vertices.push_back({c, n, {1.0f, 0.0f}});
    mesh.vertices.push_back({d, n, {0.0f, 0.0f}});
    mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
}

// A flat triangle, counter-clockwise from the front.
void triangle(MeshData3D& mesh, Vec3f a, Vec3f b, Vec3f c) {
    const Vec3f n = normalize(cross(b - a, c - a));
    const u32 base = static_cast<u32>(mesh.vertices.size());
    mesh.vertices.push_back({a, n, {0.0f, 0.0f}});
    mesh.vertices.push_back({b, n, {1.0f, 0.0f}});
    mesh.vertices.push_back({c, n, {0.5f, 1.0f}});
    mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2});
}

// A flat polygon round the Y axis at height `y` (`up`: facing +Y), from
// `points` (anticlockwise seen from +Y), fanned from its centre.
void cap(MeshData3D& mesh, const std::vector<Vec2f>& points, f32 y, bool up) {
    const Vec3f n{0.0f, up ? 1.0f : -1.0f, 0.0f};
    const u32 centre = static_cast<u32>(mesh.vertices.size());
    mesh.vertices.push_back({{0.0f, y, 0.0f}, n, {0.5f, 0.5f}});
    for (const Vec2f p : points) {
        mesh.vertices.push_back({{p.x, y, p.y}, n, {0.5f + p.x, 0.5f + p.y}});
    }
    const u32 count = static_cast<u32>(points.size());
    for (u32 i = 0; i < count; ++i) {
        const u32 a = centre + 1 + i, b = centre + 1 + (i + 1) % count;
        // Anticlockwise seen from +Y: a face up as they come, down reversed.
        if (up) {
            mesh.indices.insert(mesh.indices.end(), {centre, a, b});
        } else {
            mesh.indices.insert(mesh.indices.end(), {centre, b, a});
        }
    }
}

// `count` points on a circle of `radius` in the XZ plane, anticlockwise seen
// from +Y (from +X toward -Z).
std::vector<Vec2f> circle(f32 radius, i32 count) {
    std::vector<Vec2f> points;
    points.reserve(static_cast<std::size_t>(count));
    for (i32 i = 0; i < count; ++i) {
        const f32 a = 2.0f * pi * static_cast<f32>(i) / static_cast<f32>(count);
        points.push_back({radius * std::cos(a), -radius * std::sin(a)});
    }
    return points;
}

} // namespace

Status3D MeshData3D::validate() const {
    const auto fail = [](std::string why) { return status3d(false, {"MeshData3D::validate: " + why}); };
    if (vertices.empty()) {
        return fail("no vertices");
    }
    if (indices.empty() ? vertices.size() % 3 != 0 : indices.size() % 3 != 0) {
        return fail(indices.empty() ? "the vertex count is not a multiple of three (no indices)"
                                    : "the index count is not a multiple of three");
    }
    for (std::size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] >= vertices.size()) {
            return fail("index " + std::to_string(i) + " is " + std::to_string(indices[i]) + ", past the " +
                        std::to_string(vertices.size()) + " vertices");
        }
    }
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& v = vertices[i];
        if (!finite(v.position) || !finite(v.normal) || !finite(v.tangent.xyz()) ||
            (v.tangent.w != 0 && std::abs(v.tangent.w) != 1)) {
            return fail("vertex " + std::to_string(i) + " is not finite or has invalid tangent handedness");
        }
        for (auto uv : {v.uv, v.metallic_roughness_uv_delta, v.normal_uv_delta, v.occlusion_uv_delta,
                        v.emissive_uv_delta})
            if (!std::isfinite(uv.x) || !std::isfinite(uv.y))
                return fail("vertex " + std::to_string(i) + " has non-finite UVs");
    }
    if (!skin.empty()) {
        if (skin.size() != vertices.size()) {
            return fail("the skin has " + std::to_string(skin.size()) + " entries for " +
                        std::to_string(vertices.size()) + " vertices");
        }
        for (std::size_t i = 0; i < skin.size(); ++i) {
            f32 sum = 0.0f;
            for (const f32 w : skin[i].weights) {
                if (!std::isfinite(w) || w < 0.0f) {
                    return fail("vertex " + std::to_string(i) + " has a weight that is negative or not finite");
                }
                sum += w;
            }
            if (!(sum > 0.0f)) {
                return fail("vertex " + std::to_string(i) + " has weights that sum to zero");
            }
        }
    }
    if (!lightmap_uv.empty()) {
        if (lightmap_uv.size() != vertices.size()) {
            return fail("the lightmap UVs have " + std::to_string(lightmap_uv.size()) + " entries for " +
                        std::to_string(vertices.size()) + " vertices");
        }
        if (!skin.empty() || !morph_targets.empty()) {
            return fail("a skinned or morphed mesh cannot have lightmap UVs");
        }
        for (std::size_t i = 0; i < lightmap_uv.size(); ++i) {
            const Vec2f uv = lightmap_uv[i];
            if (!std::isfinite(uv.x) || !std::isfinite(uv.y) || uv.x < -1e-4f || uv.y < -1e-4f || uv.x > 1.0001f ||
                uv.y > 1.0001f) {
                return fail("lightmap UV " + std::to_string(i) + " is outside [0, 1]");
            }
        }
    }
    if (morph_targets.size() > max_morph_targets) {
        return fail(std::to_string(morph_targets.size()) + " morph targets, more than " +
                    std::to_string(max_morph_targets));
    }
    if (!morph_weights.empty() && morph_weights.size() != morph_targets.size()) {
        return fail(std::to_string(morph_weights.size()) + " morph weights for " +
                    std::to_string(morph_targets.size()) + " targets");
    }
    for (const f32 w : morph_weights) {
        if (!std::isfinite(w)) {
            return fail("a morph weight is not finite");
        }
    }
    for (std::size_t t = 0; t < morph_targets.size(); ++t) {
        const MorphTarget3D& target = morph_targets[t];
        const std::string which = "morph target " + std::to_string(t) + " ('" + target.name + "')";
        if (target.positions.size() != vertices.size()) {
            return fail(which + " has " + std::to_string(target.positions.size()) + " positions for " +
                        std::to_string(vertices.size()) + " vertices");
        }
        if (!target.normals.empty() && target.normals.size() != vertices.size()) {
            return fail(which + " has " + std::to_string(target.normals.size()) + " normals for " +
                        std::to_string(vertices.size()) + " vertices");
        }
        if (!std::ranges::all_of(target.positions, finite) || !std::ranges::all_of(target.normals, finite)) {
            return fail(which + " has an offset that is not finite");
        }
    }
    return {};
}

void blend_morph_targets(const MeshData3D& data, std::span<const f32> weights, std::vector<MeshVertex3D>& out) {
    out.assign(data.vertices.begin(), data.vertices.end());
    bool normals = false;
    const std::size_t n = std::min(weights.size(), data.morph_targets.size());
    for (std::size_t t = 0; t < n; ++t) {
        const f32 w = weights[t];
        if (w == 0.0f) {
            continue;
        }
        const MorphTarget3D& target = data.morph_targets[t];
        const std::size_t count = std::min(out.size(), target.positions.size());
        for (std::size_t i = 0; i < count; ++i) {
            out[i].position += target.positions[i] * w;
        }
        if (target.normals.size() >= out.size()) {
            normals = true;
            for (std::size_t i = 0; i < out.size(); ++i) {
                out[i].normal += target.normals[i] * w;
            }
        }
    }
    if (normals) {
        for (std::size_t i = 0; i < out.size(); ++i) {
            const f32 l = length(out[i].normal);
            out[i].normal = l > 1e-12f ? out[i].normal * (1.0f / l) : data.vertices[i].normal;
        }
    }
}

Bounds3D morph_bounds(const MeshData3D& data) {
    Bounds3D b = data.bounds();
    // Each target can move a vertex at most its largest offset (per axis) either way, at a weight within [-1, 1].
    Vec3f reach{};
    for (const MorphTarget3D& target : data.morph_targets) {
        Vec3f most{};
        for (const Vec3f& d : target.positions) {
            most = {std::max(most.x, std::abs(d.x)), std::max(most.y, std::abs(d.y)), std::max(most.z, std::abs(d.z))};
        }
        reach += most;
    }
    b.min -= reach;
    b.max += reach;
    return b;
}

i32 Mesh3D::find_morph_target(std::string_view name) const {
    if (_morphs) {
        const auto& targets = _morphs->source->morph_targets;
        for (std::size_t t = 0; t < targets.size(); ++t) {
            if (targets[t].name == name) {
                return static_cast<i32>(t);
            }
        }
    }
    return -1;
}

u32 MeshData3D::skin_joint_count() const {
    if (skin.empty()) {
        return 0;
    }
    u32 count = 1;
    for (const MeshSkinVertex3D& v : skin) {
        for (int k = 0; k < 4; ++k) {
            if (v.weights[static_cast<std::size_t>(k)] > 0.0f) {
                count = std::max(count, static_cast<u32>(v.joints[static_cast<std::size_t>(k)]) + 1u);
            }
        }
    }
    return count;
}

std::array<u8, 4> quantise_skin_weights(const std::array<f32, 4>& weights) {
    f32 sum = 0.0f;
    for (const f32 w : weights) {
        sum += w > 0.0f ? w : 0.0f;
    }
    if (!(sum > 0.0f)) {
        return {255, 0, 0, 0};
    }
    std::array<u8, 4> out{};
    int total = 0, largest = 0;
    for (std::size_t k = 0; k < 4; ++k) {
        const f32 w = weights[k] > 0.0f ? weights[k] / sum : 0.0f;
        out[k] = static_cast<u8>(std::clamp(static_cast<int>(std::lround(w * 255.0f)), 0, 255));
        total += out[k];
        if (weights[k] > weights[static_cast<std::size_t>(largest)]) {
            largest = static_cast<int>(k);
        }
    }
    // The largest takes what rounding left over, so the four always sum to 255.
    out[static_cast<std::size_t>(largest)] =
        static_cast<u8>(std::clamp(static_cast<int>(out[static_cast<std::size_t>(largest)]) + 255 - total, 0, 255));
    return out;
}

Bounds3D MeshData3D::bounds() const {
    if (vertices.empty()) {
        return {};
    }
    Bounds3D b{vertices.front().position, vertices.front().position};
    for (const MeshVertex3D& v : vertices) {
        b.min = {std::min(b.min.x, v.position.x), std::min(b.min.y, v.position.y), std::min(b.min.z, v.position.z)};
        b.max = {std::max(b.max.x, v.position.x), std::max(b.max.y, v.position.y), std::max(b.max.z, v.position.z)};
    }
    return b;
}

void MeshData3D::append(const MeshData3D& other, const Mat4f& transform) {
    // Charts laid out for each mesh alone would overlap in the whole: they are made again for it.
    lightmap_uv.clear();
    // The result is indexed: unindexed vertices so far get indices first.
    if (indices.empty() && !vertices.empty()) {
        for (u32 i = 0; i < static_cast<u32>(vertices.size()); ++i) {
            indices.push_back(i);
        }
    }
    const u32 base = static_cast<u32>(vertices.size());
    if (!skin.empty() || !other.skin.empty()) {
        // One entry for each vertex: those of a mesh without a skin are bound to joint 0.
        skin.resize(vertices.size());
        if (other.skin.empty()) {
            skin.resize(vertices.size() + other.vertices.size());
        } else {
            skin.insert(skin.end(), other.skin.begin(), other.skin.end());
        }
    }
    const Mat4f normals = normal_matrix(transform);
    // A mirroring transform turns the triangles over: keep them counter-clockwise.
    const bool mirrored = transform.determinant() < 0.0f;
    // Morph targets meet by name: a target only one side has moves the other side's vertices by nothing. Offsets turn
    // with the shape (and normal offsets with its normals, before the normalisation the blend does).
    if (!morph_targets.empty() || !other.morph_targets.empty()) {
        const std::size_t before = vertices.size(), added = other.vertices.size();
        if (morph_weights.empty())
            morph_weights.assign(morph_targets.size(), 0.0f);
        for (std::size_t t = 0; t < other.morph_targets.size(); ++t) {
            const MorphTarget3D& theirs = other.morph_targets[t];
            const auto mine = std::ranges::find(morph_targets, theirs.name, &MorphTarget3D::name);
            if (mine == morph_targets.end()) {
                morph_targets.push_back({theirs.name, std::vector<Vec3f>(before), {}});
                morph_weights.push_back(t < other.morph_weights.size() ? other.morph_weights[t] : 0.0f);
            }
        }
        for (MorphTarget3D& target : morph_targets) {
            const auto theirs = std::ranges::find(other.morph_targets, target.name, &MorphTarget3D::name);
            const bool has = theirs != other.morph_targets.end();
            const bool with_normals = !target.normals.empty() || (has && !theirs->normals.empty());
            if (with_normals)
                target.normals.resize(before);
            target.positions.reserve(before + added);
            for (std::size_t i = 0; i < added; ++i) {
                target.positions.push_back(has ? transform.apply_vector(theirs->positions[i]) : Vec3f{});
                if (with_normals) {
                    // In the units of the turned normal before it is made unit again (as the vertex's is).
                    const f32 scale = length(normals.apply_vector(other.vertices[i].normal));
                    target.normals.push_back(has && !theirs->normals.empty() && scale > 1e-20f
                                                 ? normals.apply_vector(theirs->normals[i]) * (1.0f / scale)
                                                 : Vec3f{});
                }
            }
        }
    }
    for (MeshVertex3D v : other.vertices) {
        v.position = transform.apply(v.position);
        v.normal = normalize(normals.apply_vector(v.normal));
        if (v.tangent.w != 0) {
            const Vec3f t = normalize(transform.apply_vector(v.tangent.xyz()));
            v.tangent = {t.x, t.y, t.z, mirrored ? -v.tangent.w : v.tangent.w};
        }
        vertices.push_back(v);
    }
    const auto add = [&](u32 a, u32 b, u32 c) {
        if (mirrored) {
            std::swap(b, c);
        }
        indices.insert(indices.end(), {base + a, base + b, base + c});
    };
    if (!other.indices.empty()) {
        for (std::size_t i = 0; i + 2 < other.indices.size(); i += 3) {
            add(other.indices[i], other.indices[i + 1], other.indices[i + 2]);
        }
    } else {
        for (u32 i = 0; i + 2 < static_cast<u32>(other.vertices.size()); i += 3) {
            add(i, i + 1, i + 2);
        }
    }
}

namespace meshes {

MeshData3D box(Vec3f size) {
    const Vec3f h = size * 0.5f;
    MeshData3D m;
    m.vertices.reserve(24);
    m.indices.reserve(36);
    quad(m, {-h.x, -h.y, h.z}, {h.x, -h.y, h.z}, {h.x, h.y, h.z}, {-h.x, h.y, h.z});     // +Z
    quad(m, {h.x, -h.y, -h.z}, {-h.x, -h.y, -h.z}, {-h.x, h.y, -h.z}, {h.x, h.y, -h.z}); // -Z
    quad(m, {h.x, -h.y, h.z}, {h.x, -h.y, -h.z}, {h.x, h.y, -h.z}, {h.x, h.y, h.z});     // +X
    quad(m, {-h.x, -h.y, -h.z}, {-h.x, -h.y, h.z}, {-h.x, h.y, h.z}, {-h.x, h.y, -h.z}); // -X
    quad(m, {-h.x, h.y, h.z}, {h.x, h.y, h.z}, {h.x, h.y, -h.z}, {-h.x, h.y, -h.z});     // +Y
    quad(m, {-h.x, -h.y, -h.z}, {h.x, -h.y, -h.z}, {h.x, -h.y, h.z}, {-h.x, -h.y, h.z}); // -Y
    return m;
}

MeshData3D plane(Vec2f size, i32 cells) {
    cells = std::max(1, cells);
    MeshData3D m;
    const u32 row = static_cast<u32>(cells) + 1;
    for (i32 z = 0; z <= cells; ++z) {
        for (i32 x = 0; x <= cells; ++x) {
            const f32 u = static_cast<f32>(x) / static_cast<f32>(cells);
            const f32 v = static_cast<f32>(z) / static_cast<f32>(cells);
            m.vertices.push_back({{(u - 0.5f) * size.x, 0.0f, (v - 0.5f) * size.y}, {0.0f, 1.0f, 0.0f}, {u, v}});
        }
    }
    for (u32 z = 0; z < static_cast<u32>(cells); ++z) {
        for (u32 x = 0; x < static_cast<u32>(cells); ++x) {
            const u32 a = z * row + x, b = a + 1, c = a + row + 1, d = a + row;
            // From +Y, counter-clockwise: a (near-left) -> d (far... toward +Z) is
            // toward the viewer, so a, d, c then a, c, b.
            m.indices.insert(m.indices.end(), {a, d, c, a, c, b});
        }
    }
    return m;
}

MeshData3D sphere(f32 radius, i32 segments, i32 rings) {
    segments = std::max(3, segments);
    rings = std::max(2, rings);
    MeshData3D m;
    for (i32 r = 0; r <= rings; ++r) {
        const f32 v = static_cast<f32>(r) / static_cast<f32>(rings);
        const f32 polar = pi * v; // 0 at +Y
        for (i32 s = 0; s <= segments; ++s) {
            const f32 u = static_cast<f32>(s) / static_cast<f32>(segments);
            const f32 a = 2.0f * pi * u;
            const Vec3f n{std::sin(polar) * std::cos(a), std::cos(polar), -std::sin(polar) * std::sin(a)};
            m.vertices.push_back({n * radius, n, {u, v}});
        }
    }
    const u32 row = static_cast<u32>(segments) + 1;
    for (u32 r = 0; r < static_cast<u32>(rings); ++r) {
        for (u32 s = 0; s < static_cast<u32>(segments); ++s) {
            const u32 a = r * row + s, b = a + 1, c = a + row + 1, d = a + row;
            // a above d; going round (s up) is anticlockwise from +Y.
            if (r != 0) {
                m.indices.insert(m.indices.end(), {a, d, b});
            }
            if (r + 1 != static_cast<u32>(rings)) {
                m.indices.insert(m.indices.end(), {b, d, c});
            }
        }
    }
    return m;
}

MeshData3D cylinder(f32 radius, f32 height, i32 segments) {
    segments = std::max(3, segments);
    MeshData3D m;
    const f32 h = height * 0.5f;
    for (i32 s = 0; s <= segments; ++s) {
        const f32 u = static_cast<f32>(s) / static_cast<f32>(segments);
        const f32 a = 2.0f * pi * u;
        const Vec3f n{std::cos(a), 0.0f, -std::sin(a)};
        m.vertices.push_back({{n.x * radius, h, n.z * radius}, n, {u, 0.0f}});
        m.vertices.push_back({{n.x * radius, -h, n.z * radius}, n, {u, 1.0f}});
    }
    for (u32 s = 0; s < static_cast<u32>(segments); ++s) {
        const u32 top = s * 2, bottom = top + 1, next_top = top + 2, next_bottom = top + 3;
        m.indices.insert(m.indices.end(), {top, bottom, next_bottom, top, next_bottom, next_top});
    }
    const std::vector<Vec2f> ring = circle(radius, segments);
    cap(m, ring, h, true);
    cap(m, ring, -h, false);
    return m;
}

MeshData3D cone(f32 radius, f32 height, i32 segments) {
    segments = std::max(3, segments);
    MeshData3D m;
    const f32 h = height * 0.5f;
    const f32 slope = radius / height; // the side's normal leans up by this
    for (i32 s = 0; s < segments; ++s) {
        // One triangle a segment, its normals smooth round the side.
        const f32 a0 = 2.0f * pi * static_cast<f32>(s) / static_cast<f32>(segments);
        const f32 a1 = 2.0f * pi * static_cast<f32>(s + 1) / static_cast<f32>(segments);
        const f32 am = (a0 + a1) * 0.5f;
        const auto normal = [&](f32 a) { return normalize(Vec3f{std::cos(a), slope, -std::sin(a)}); };
        const u32 base = static_cast<u32>(m.vertices.size());
        m.vertices.push_back({{radius * std::cos(a0), -h, -radius * std::sin(a0)}, normal(a0), {0.0f, 1.0f}});
        m.vertices.push_back({{radius * std::cos(a1), -h, -radius * std::sin(a1)}, normal(a1), {1.0f, 1.0f}});
        m.vertices.push_back({{0.0f, h, 0.0f}, normal(am), {0.5f, 0.0f}});
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2});
    }
    cap(m, circle(radius, segments), -h, false);
    return m;
}

MeshData3D torus(f32 radius, f32 tube, i32 segments, i32 sides) {
    segments = std::max(3, segments);
    sides = std::max(3, sides);
    MeshData3D m;
    for (i32 s = 0; s <= segments; ++s) {
        const f32 u = static_cast<f32>(s) / static_cast<f32>(segments);
        const f32 a = 2.0f * pi * u;
        const Vec3f out{std::cos(a), 0.0f, -std::sin(a)}; // from the axis to the tube's centre
        for (i32 t = 0; t <= sides; ++t) {
            const f32 v = static_cast<f32>(t) / static_cast<f32>(sides);
            const f32 b = 2.0f * pi * v;
            const Vec3f n = out * std::cos(b) + Vec3f{0.0f, std::sin(b), 0.0f};
            m.vertices.push_back({out * radius + n * tube, n, {u, v}});
        }
    }
    const u32 row = static_cast<u32>(sides) + 1;
    for (u32 s = 0; s < static_cast<u32>(segments); ++s) {
        for (u32 t = 0; t < static_cast<u32>(sides); ++t) {
            const u32 a = s * row + t, b = a + 1, c = a + row + 1, d = a + row;
            m.indices.insert(m.indices.end(), {a, d, c, a, c, b});
        }
    }
    return m;
}

MeshData3D star_prism(i32 points, f32 outer, f32 inner, f32 height) {
    points = std::max(3, points);
    MeshData3D m;
    const f32 h = height * 0.5f;
    std::vector<Vec2f> outline;
    for (i32 i = 0; i < points * 2; ++i) {
        const f32 a = pi * 0.5f + pi * static_cast<f32>(i) / static_cast<f32>(points); // a point toward -Z
        const f32 r = i % 2 == 0 ? outer : inner;
        outline.push_back({r * std::cos(a), -r * std::sin(a)});
    }
    cap(m, outline, h, true);
    cap(m, outline, -h, false);
    const std::size_t n = outline.size();
    for (std::size_t i = 0; i < n; ++i) {
        const Vec2f p = outline[i], q = outline[(i + 1) % n];
        // The outline runs anticlockwise from +Y: seen from outside, p to q
        // goes left to right.
        quad(m, {p.x, -h, p.y}, {q.x, -h, q.y}, {q.x, h, q.y}, {p.x, h, p.y});
    }
    return m;
}

MeshData3D wedge(Vec3f size) {
    const Vec3f h = size * 0.5f;
    MeshData3D m;
    quad(m, {-h.x, -h.y, h.z}, {h.x, -h.y, h.z}, {h.x, h.y, -h.z}, {-h.x, h.y, -h.z});   // the slope
    quad(m, {h.x, -h.y, -h.z}, {-h.x, -h.y, -h.z}, {-h.x, h.y, -h.z}, {h.x, h.y, -h.z}); // the back, -Z
    quad(m, {-h.x, -h.y, -h.z}, {h.x, -h.y, -h.z}, {h.x, -h.y, h.z}, {-h.x, -h.y, h.z}); // the floor, -Y
    triangle(m, {h.x, -h.y, h.z}, {h.x, -h.y, -h.z}, {h.x, h.y, -h.z});                  // +X side
    triangle(m, {-h.x, -h.y, -h.z}, {-h.x, -h.y, h.z}, {-h.x, h.y, -h.z});               // -X side
    return m;
}

MeshData3D octahedron(f32 radius) {
    MeshData3D m;
    const Vec3f top{0.0f, radius, 0.0f}, bottom{0.0f, -radius, 0.0f};
    const Vec3f ring[4] = {{radius, 0.0f, 0.0f}, {0.0f, 0.0f, -radius}, {-radius, 0.0f, 0.0f}, {0.0f, 0.0f, radius}};
    for (int i = 0; i < 4; ++i) {
        const Vec3f a = ring[i], b = ring[(i + 1) % 4];
        triangle(m, a, b, top);
        triangle(m, b, a, bottom);
    }
    return m;
}

} // namespace meshes

} // namespace kin
