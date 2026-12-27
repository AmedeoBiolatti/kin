#include <algorithm>
#include <exception>
#include <kin/ecs/scene3d.hpp>
#include <kin/render3d/assets3d.hpp>

namespace kin {

static std::vector<std::string> resolve_decals3d_assets_impl(EcsWorld& world, Assets3D& assets,
                                                             std::span<const EcsId> selected) {
    std::vector<std::string> errors;
    std::vector<EcsEntity> entities;
    if (selected.empty())
        world.each([&](flecs::entity entity, const DecalRenderer3D&) { entities.emplace_back(entity); });
    else
        for (auto id : selected)
            if (auto e = world.entity_by_id(id); e && e.has<DecalRenderer3D>())
                entities.push_back(e);
    std::ranges::sort(entities, {}, &EcsEntity::id);
    for (auto entity : entities) {
        const DecalRenderer3D reference = *entity.get<DecalRenderer3D>(); // copy-on-write may move the table
        Texture textures[2];
        bool failed = false;
        const std::string* paths[2] = {&reference.texture_asset.id, &reference.normal_asset.id};
        for (int i = 0; i < 2; ++i) {
            if (paths[i]->empty())
                continue;
            std::string error;
            try {
                textures[i] = assets.load_texture(*paths[i], false, /*srgb=*/i == 0).value_or({});
                error = diagnostics3d_text(assets.diagnostics());
            } catch (const std::exception& failure) {
                error = failure.what();
            }
            if (!textures[i]) {
                errors.push_back("entity '" + entity.name() + "', DecalRenderer3D " + (i == 0 ? "texture" : "normal") +
                                 " '" + *paths[i] + "': " + error);
                failed = true;
            }
        }
        if (failed)
            continue; // the last good pictures stay
        auto* d = entity.get_mut<DecalRenderer3D>();
        bool changed = false;
        const auto bind = [&](const std::string& path, std::string& bound, Texture& slot, Texture& texture) {
            // An empty reference clears only a picture it bound; a C++ one stays.
            if (path.empty() && bound.empty())
                return;
            if (bound != path || slot != texture) {
                slot = std::move(texture);
                bound = path;
                changed = true;
            }
        };
        bind(reference.texture_asset.id, d->bound_texture, d->decal.texture, textures[0]);
        bind(reference.normal_asset.id, d->bound_normal, d->decal.normal, textures[1]);
        if (changed)
            entity.modified<DecalRenderer3D>();
    }
    return errors;
}

Status3D resolve_decals3d_assets(EcsWorld& world, Assets3D& assets, std::span<const EcsId> selected) {
    auto diagnostics = resolve_decals3d_assets_impl(world, assets, selected);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}

} // namespace kin
