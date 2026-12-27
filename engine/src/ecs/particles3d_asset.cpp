#include "particles3d_fields.hpp"

#include <algorithm>
#include <kin/ecs/scene3d.hpp>
#include <stdexcept>

namespace kin {
namespace {
using particle_fields::scalar;
using particle_fields::vector;
template <class T> bool valid_field(const T& v) {
    if constexpr (std::is_same_v<T, f32>)
        return scalar(v);
    else if constexpr (std::is_same_v<T, Vec3f>)
        return vector(v);
    else
        return true;
}
} // namespace
void register_particle3d_components(EcsWorld& world) {
    auto& registry = world.components();
    if (registry.find("ParticleEmitter3D"))
        return;
    auto b = registry.native<ParticleEmitter3D>("ParticleEmitter3D");
    b.field("enabled", &ParticleEmitter3D::enabled)
        .field("emitting", &ParticleEmitter3D::emitting)
        .field("texture", &ParticleEmitter3D::texture_asset)
        .asset_type("Image")
        .field("texture_nearest", &ParticleEmitter3D::texture_nearest)
        .property<u64>(
            "seed", [](const auto& e) { return e.system.seed(); },
            [](auto& e, const u64& seed) {
                e.system.set_seed(seed);
                return true;
            });
#define SETTING(name, member)                                                                                          \
    b.property<decltype(ParticleEmitter3D{}.member)>(                                                                  \
        name, [](const auto& e) { return e.member; },                                                                  \
        [](auto& e, const auto& v) {                                                                                   \
            if (!valid_field(v))                                                                                       \
                return false;                                                                                          \
            e.member = v;                                                                                              \
            return true;                                                                                               \
        })
    SETTING("rate_scale", system.rate_scale);
#define DESC(member) SETTING(#member, system.desc.member)
    DESC(extent);
    DESC(surface_only);
    DESC(cone_angle);
    DESC(spread);
    DESC(rate);
    DESC(max_particles);
    DESC(velocity_min);
    DESC(velocity_max);
    DESC(gravity);
    DESC(drag);
    DESC(wind_influence);
    DESC(size_start);
    DESC(size_mid);
    DESC(size_end);
    const auto rgb = [&](const char* name, LinearRgb ParticleDesc3D::*member) {
        b.property<Vec3f>(
            name,
            [member](const auto& e) {
                const auto c = e.system.desc.*member;
                return Vec3f{c.r, c.g, c.b};
            },
            [member](auto& e, const Vec3f& c) {
                if (!vector(c) || c.x < 0 || c.y < 0 || c.z < 0)
                    return false;
                e.system.desc.*member = {c.x, c.y, c.z};
                return true;
            });
    };
    rgb("colour_start", &ParticleDesc3D::colour_start);
    rgb("colour_end", &ParticleDesc3D::colour_end);
    DESC(alpha_start);
    DESC(alpha_end);
    DESC(fade_in);
    DESC(colour_variation);
    DESC(frames_per_life);
    DESC(frame_random);
    DESC(ground);
    DESC(ground_height);
    DESC(bounce);
#undef DESC
#define LOOK(member) SETTING(#member, system.desc.look.member)
    LOOK(axis);
    LOOK(stretch);
    LOOK(stretch_min);
    LOOK(atlas_columns);
    LOOK(atlas_rows);
    LOOK(atlas_frames);
    LOOK(blend_frames);
    LOOK(softness);
    LOOK(ring);
    LOOK(soft);
    LOOK(soft_distance);
    LOOK(lit);
    LOOK(receives_shadow);
    LOOK(casts_shadow);
    LOOK(shadow_cutoff);
    LOOK(fogged);
    LOOK(sort);
#undef LOOK
#undef SETTING
#define RANGE(member)                                                                                                  \
    b.property<Vec2f>(                                                                                                 \
        #member, [](const auto& e) { return Vec2f{e.system.desc.member.min, e.system.desc.member.max}; },              \
        [](auto& e, const Vec2f& v) {                                                                                  \
            if (!scalar(v.x) || !scalar(v.y) || v.x > v.y)                                                             \
                return false;                                                                                          \
            e.system.desc.member = {v.x, v.y};                                                                         \
            return true;                                                                                               \
        })
    RANGE(lifetime);
    RANGE(speed);
    RANGE(size);
    RANGE(rotation);
    RANGE(spin);
#undef RANGE
    b.property<std::string>(
         "shape",
         [](const auto& e) {
             switch (e.system.desc.shape) {
             case ParticleShape3D::Point:
                 return std::string("point");
             case ParticleShape3D::Box:
                 return std::string("box");
             case ParticleShape3D::Sphere:
                 return std::string("sphere");
             case ParticleShape3D::Cone:
                 return std::string("cone");
             case ParticleShape3D::Disc:
                 return std::string("disc");
             }
             return std::string("invalid");
         },
         [](auto& e, const std::string& v) {
             if (v == "point")
                 e.system.desc.shape = ParticleShape3D::Point;
             else if (v == "box")
                 e.system.desc.shape = ParticleShape3D::Box;
             else if (v == "sphere")
                 e.system.desc.shape = ParticleShape3D::Sphere;
             else if (v == "cone")
                 e.system.desc.shape = ParticleShape3D::Cone;
             else if (v == "disc")
                 e.system.desc.shape = ParticleShape3D::Disc;
             else
                 return false;
             return true;
         })
        .property<std::string>(
            "blend",
            [](const auto& e) {
                switch (e.system.desc.look.blend) {
                case ParticleBlend3D::Alpha:
                    return std::string("alpha");
                case ParticleBlend3D::Additive:
                    return std::string("additive");
                case ParticleBlend3D::Premultiplied:
                    return std::string("premultiplied");
                }
                return std::string("invalid");
            },
            [](auto& e, const std::string& v) {
                if (v == "alpha")
                    e.system.desc.look.blend = ParticleBlend3D::Alpha;
                else if (v == "additive")
                    e.system.desc.look.blend = ParticleBlend3D::Additive;
                else if (v == "premultiplied")
                    e.system.desc.look.blend = ParticleBlend3D::Premultiplied;
                else
                    return false;
                return true;
            })
        .property<std::string>(
            "facing",
            [](const auto& e) {
                switch (e.system.desc.look.facing) {
                case ParticleFacing3D::Camera:
                    return std::string("camera");
                case ParticleFacing3D::Stretched:
                    return std::string("stretched");
                case ParticleFacing3D::Axis:
                    return std::string("axis");
                case ParticleFacing3D::Flat:
                    return std::string("flat");
                }
                return std::string("invalid");
            },
            [](auto& e, const std::string& v) {
                if (v == "camera")
                    e.system.desc.look.facing = ParticleFacing3D::Camera;
                else if (v == "stretched")
                    e.system.desc.look.facing = ParticleFacing3D::Stretched;
                else if (v == "axis")
                    e.system.desc.look.facing = ParticleFacing3D::Axis;
                else if (v == "flat")
                    e.system.desc.look.facing = ParticleFacing3D::Flat;
                else
                    return false;
                return true;
            });
}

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
