#pragma once

#include <filesystem>
#include <kin/core/jobs.hpp>
#include <kin/render3d/assets3d.hpp>
#include <memory>
#include <string>
#include <vector>

namespace kin {

// Models loaded while the game goes on (a loading screen, the scene before): their files read, their pictures decoded
// and their levels, clusters and lightmap UVs built on `jobs`, then sent to the GPU a little a frame. Renderer thread.
//
//   AssetPreload3D load{assets, jobs};
//   for (const auto& path : level.models) load.add(path);
//   ... each frame: if (load.pump()) { /* assets.load_model gives them at once */ } else draw_bar(load.progress());
//
// It holds the models it has loaded, as Assets3D does not: keep it, or their handles, until the scene has them.
class AssetPreload3D {
public:
    // Both must outlive it. On a JobSystem without workers each pump reads a model itself.
    AssetPreload3D(Assets3D& assets, JobSystem& jobs);
    ~AssetPreload3D(); // lets go what is not loaded yet
    AssetPreload3D(const AssetPreload3D&) = delete;
    AssetPreload3D& operator=(const AssetPreload3D&) = delete;

    // As Assets3D::load_model takes them; the same one twice, or one that is loaded already, costs nothing.
    void add(const std::filesystem::path& path, const MeshOptions3D& options = {});
    // A bake's layouts for those that ask for lightmap UVs (Renderer3D::set_lightmap_layouts); before the first add.
    void set_lightmap_layouts(std::shared_ptr<const LightmapLayouts3D> layouts);

    // Goes on for about `budget_ms` (a single texture or mesh can take longer, and is not cut); true when nothing is
    // left to load.
    bool pump(f32 budget_ms = 4.0f);
    bool done() const;
    f32 progress() const; // 0 to 1
    // Those that failed: assets.load_model says the same of them.
    const std::vector<std::string>& errors() const;
    // Those that are loaded, in the order they were added.
    std::vector<AssetHandle<Model3D>> models() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace kin
