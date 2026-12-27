#pragma once
// Renderer3D::create_mesh in two halves: what is worked out from the mesh (here, on any thread: AssetPreload3D does it
// on a job's) and what the renderer makes of it on its own thread (Renderer3D::upload_built_mesh).

#include <kin/render3d/mesh3d.hpp>
#include <kin/render3d/mesh_lod3d.hpp>
#include <memory>
#include <optional>
#include <string>

namespace kin {

class BakeCache;
class JobSystem;
struct MeshClusters3D;

struct MeshBuildInputs3D {
    BakeCache* bake_cache = nullptr;
    std::shared_ptr<const LightmapLayouts3D> lightmap_layouts;
    JobSystem* jobs = nullptr; // for a cluster hierarchy, from a thread that is not a job's
};

struct MeshBuild3D {
    std::optional<MeshData3D> unwrapped; // the mesh with lightmap UVs laid out, in place of the one given
    std::shared_ptr<const LightmapLayout3D> layout;
    MeshLodChain3D chain;
    std::shared_ptr<const MeshClusters3D> clusters;
    MeshData3D welded;          // with clusters: what is uploaded (the hierarchy's vertices and its leaves' triangles)
    std::string error;          // why there is no mesh
    bool layout_missed = false; // the layouts given had none for it
    bool bake_refused = false;  // the bake cache held something else under its key
};

MeshBuild3D build_mesh3d(const MeshData3D& given, MeshOptions3D options, const MeshBuildInputs3D& inputs);

} // namespace kin
