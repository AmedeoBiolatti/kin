#include <algorithm>
#include <exception>
#include <kin/ecs/scene3d.hpp>

namespace kin {

static std::vector<std::string> resolve_particles3d_assets_impl(EcsWorld& world, Assets3D& assets,
                                                                ParticleLimits3D limits,
                                                                std::span<const EcsId> selected) {
    auto errors = validate_particles3d(world, limits, selected).diagnostics;
    if (!errors.empty())
        return errors;
    std::vector<EcsEntity> entities;
    if (selected.empty())
        world.each([&](flecs::entity entity, const ParticleEmitter3D&) { entities.emplace_back(entity); });
    else
        for (auto id : selected)
            if (auto e = world.entity_by_id(id); e && e.has<ParticleEmitter3D>())
                entities.push_back(e);
    std::ranges::sort(entities, {}, &EcsEntity::id);
    for (auto entity : entities) {
        // Do not copy the particle vector just to inspect a reference.
        const auto path = entity.get<ParticleEmitter3D>()->texture_asset.id;
        Texture texture;
        if (!path.empty()) {
            std::string error;
            try {
                texture =
                    assets.load_texture(path, entity.get<ParticleEmitter3D>()->texture_nearest, true).value_or({});
                error = kin::diagnostics3d_text(assets.diagnostics());
            } catch (const std::exception& failure) {
                error = failure.what();
            }
            if (!texture) {
                errors.push_back("entity '" + entity.name() + "', ParticleEmitter3D texture '" + path + "': " + error);
                continue;
            }
        }
        auto* e = entity.get_mut<ParticleEmitter3D>(); // own state before first simulation
        const bool replaces = !path.empty() || !e->bound_texture.empty();
        const bool changed = e->bound_texture != path || (replaces && e->system.desc.look.texture != texture);
        if (replaces)
            e->system.desc.look.texture = std::move(texture);
        e->bound_texture = path;
        if (changed)
            entity.modified<ParticleEmitter3D>();
    }
    return errors;
}
Status3D resolve_particles3d_assets(EcsWorld& world, Assets3D& assets, ParticleLimits3D limits,
                                    std::span<const EcsId> selected) {
    auto diagnostics = resolve_particles3d_assets_impl(world, assets, limits, selected);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}
} // namespace kin
