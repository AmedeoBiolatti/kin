#include <kin/render3d/mesh3d.hpp>
#include <mikktspace.h>

#include <limits>

namespace kin {
namespace {
struct Corners {
    const MeshData3D& mesh;
    std::vector<Vec4f> frames;

    static Corners& from(const SMikkTSpaceContext* c) { return *static_cast<Corners*>(c->m_pUserData); }
    static const MeshVertex3D& vertex(const SMikkTSpaceContext* c, int face, int corner) {
        const auto& m = from(c).mesh;
        const auto i = static_cast<std::size_t>(3 * face + corner);
        return m.vertices[m.indices.empty() ? i : m.indices[i]];
    }
};
} // namespace

bool generate_tangents(MeshData3D& mesh) {
    if (!mesh.validate() || mesh.triangle_count() > std::numeric_limits<int>::max() / 4 ||
        mesh.vertices.size() + mesh.indices.size() > std::numeric_limits<u32>::max())
        return false;
    Corners corners{mesh, std::vector<Vec4f>(mesh.triangle_count() * 3)};
    SMikkTSpaceInterface callbacks{};
    callbacks.m_getNumFaces = [](const SMikkTSpaceContext* c) { return int(Corners::from(c).mesh.triangle_count()); };
    callbacks.m_getNumVerticesOfFace = [](const SMikkTSpaceContext*, int) { return 3; };
    callbacks.m_getPosition = [](const SMikkTSpaceContext* c, float* out, int f, int k) {
        const Vec3f p = Corners::vertex(c, f, k).position;
        out[0] = p.x;
        out[1] = p.y;
        out[2] = p.z;
    };
    callbacks.m_getNormal = [](const SMikkTSpaceContext* c, float* out, int f, int k) {
        const Vec3f n = Corners::vertex(c, f, k).normal;
        out[0] = n.x;
        out[1] = n.y;
        out[2] = n.z;
    };
    callbacks.m_getTexCoord = [](const SMikkTSpaceContext* c, float* out, int f, int k) {
        const auto& v = Corners::vertex(c, f, k);
        const Vec2f uv{v.uv.x + v.normal_uv_delta.x, v.uv.y + v.normal_uv_delta.y};
        out[0] = uv.x;
        out[1] = -uv.y; // positive normal-map Y points up the image, opposite increasing V
    };
    callbacks.m_setTSpaceBasic = [](const SMikkTSpaceContext* c, const float* t, float sign, int f, int k) {
        Corners::from(c).frames[std::size_t(3 * f + k)] = {t[0], t[1], t[2], sign};
    };
    SMikkTSpaceContext context{&callbacks, &corners};
    if (!genTangSpaceDefault(&context))
        return false;

    // Mikk returns a frame per corner. Preserve the source indices wherever possible, but never average
    // incompatible frames across a seam. The split must carry all per-vertex streams.
    for (auto& v : mesh.vertices)
        v.tangent = {};
    std::vector<u32> next(mesh.vertices.size(), ~0u);
    for (std::size_t i = 0; i < corners.frames.size(); ++i) {
        const Vec4f frame = corners.frames[i];
        if (mesh.indices.empty()) {
            mesh.vertices[i].tangent = frame;
            continue;
        }
        const u32 source = mesh.indices[i];
        u32 index = source;
        while (mesh.vertices[index].tangent.w != 0 && mesh.vertices[index].tangent != frame) {
            if (next[index] == ~0u) {
                next[index] = static_cast<u32>(mesh.vertices.size());
                next.push_back(~0u);
                mesh.vertices.push_back(mesh.vertices[source]);
                mesh.vertices.back().tangent = frame;
                if (mesh.skinned())
                    mesh.skin.push_back(mesh.skin[source]);
                if (mesh.lightmapped())
                    mesh.lightmap_uv.push_back(mesh.lightmap_uv[source]);
                for (auto& target : mesh.morph_targets) {
                    target.positions.push_back(target.positions[source]);
                    if (!target.normals.empty())
                        target.normals.push_back(target.normals[source]);
                }
            }
            index = next[index];
        }
        mesh.vertices[index].tangent = frame;
        mesh.indices[i] = index;
    }
    return true;
}
} // namespace kin
