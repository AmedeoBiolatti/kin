#include "particles3d_fields.hpp"

#include <kin/ecs/scene3d.hpp>
#include <stdexcept>

namespace kin {

namespace {
using particle_fields::scalar;
using particle_fields::vector;
void require(bool valid, const char* why) {
    if (!valid)
        throw std::runtime_error(why);
}
bool positive(Vec3f v) {
    return vector(v) && v.x >= 0 && v.y >= 0 && v.z >= 0;
}
bool positive(LinearRgb c) {
    return scalar(c.r) && scalar(c.g) && scalar(c.b) && c.r >= 0 && c.g >= 0 && c.b >= 0;
}
bool unit(f32 v) {
    return scalar(v) && v >= 0 && v <= 1;
}
void validate(const ParticleEmitter3D& e) {
    const auto& d = e.system.desc;
    const auto& l = d.look;
    require(d.shape <= ParticleShape3D::Disc && l.blend <= ParticleBlend3D::Premultiplied &&
                l.facing <= ParticleFacing3D::Flat,
            "unknown particle enum");
    const auto range = [](ParticleRange3D r) { return scalar(r.min) && scalar(r.max) && r.min <= r.max; };
    require(range(d.lifetime) && d.lifetime.min >= .001f && d.lifetime.max <= 3600,
            "lifetime must be an ordered range in [0.001,3600] seconds");
    require(range(d.speed) && range(d.size) && d.size.min >= 0 && range(d.rotation) && range(d.spin),
            "invalid speed/size/rotation/spin range");
    require(positive(d.extent) && vector(d.velocity_min) && vector(d.velocity_max) && vector(d.gravity) &&
                positive(d.colour_start) && positive(d.colour_end),
            "invalid particle vectors");
    require(d.velocity_min.x <= d.velocity_max.x && d.velocity_min.y <= d.velocity_max.y &&
                d.velocity_min.z <= d.velocity_max.z,
            "velocity ranges are reversed");
    require(scalar(d.cone_angle) && d.cone_angle >= 0 && d.cone_angle <= 180 && scalar(d.spread) && d.spread >= 0 &&
                d.spread <= 180,
            "particle spread/cone must be in [0,180] degrees");
    const f32 nonnegative[] = {
        d.rate,    d.drag,        d.wind_influence,   d.size_start, d.size_mid, d.size_end, d.frames_per_life,
        l.stretch, l.stretch_min, e.system.rate_scale};
    for (auto v : nonnegative)
        require(scalar(v) && v >= 0, "particle rates/forces/size scales/stretch must be finite and nonnegative");
    // Keep the native per-step birth count representable before its u32 cast.
    require(f64(d.rate) * e.system.rate_scale * ParticleSystem3D::step <= 1e6,
            "particle birth rate exceeds step budget");
    require(unit(d.alpha_start) && unit(d.alpha_end) && unit(d.fade_in) && unit(d.colour_variation) && unit(d.bounce) &&
                unit(l.softness) && unit(l.ring) && unit(l.lit) && unit(l.shadow_cutoff),
            "particle alpha/fade/bounce/softness/ring/lit/shadow cutoff must be in [0,1]");
    require(vector(l.axis) && ((l.facing != ParticleFacing3D::Axis && l.facing != ParticleFacing3D::Flat) ||
                               length_squared(l.axis) > 1e-12f),
            "axis/flat particles require a nonzero finite axis");
    require(scalar(d.ground_height) && scalar(l.soft_distance) && l.soft_distance >= 0 &&
                (!l.soft || l.soft_distance > 0),
            "invalid ground/soft-particle distance");
    require(l.atlas_columns && l.atlas_columns <= 256 && l.atlas_rows && l.atlas_rows <= 256 &&
                l.atlas_frames <= u64(l.atlas_columns) * l.atlas_rows,
            "invalid particle atlas dimensions/frame count");
}
} // namespace

static std::vector<std::string> validate_particles3d_impl(EcsWorld& world, ParticleLimits3D limits,
                                                          std::span<const EcsId> selected) {
    std::vector<std::string> errors;
    u64 capacity = 0;
    size_t count = 0;
    const auto inspect = [&](flecs::entity entity, const ParticleEmitter3D& e) {
        ++count;
        capacity += e.system.desc.max_particles;
        try {
            require(entity.has<Transform3D>(), "particle emitter requires Transform3D");
            validate(e);
            require(e.system.desc.max_particles > 0 && e.system.desc.max_particles <= limits.per_emitter,
                    "particle emitter capacity exceeds per-emitter budget (or is zero)");
            require(e.system.count() <= e.system.desc.max_particles,
                    "live particle count exceeds edited capacity; clear/restart the emitter");
            require(e.texture_asset.id.size() <= 4096, "particle texture path exceeds byte limit");
        } catch (const std::exception& error) {
            errors.push_back("entity '" + EcsEntity{entity}.name() + "', ParticleEmitter3D: " + error.what());
        }
    };
    // Pool/reference entities retain their particle storage while disabled.
    // Include them in configured capacity budgets; prefab templates stay excluded.
    if (selected.empty())
        world.raw().query_builder<const ParticleEmitter3D>().query_flags(EcsQueryMatchDisabled).build().each(inspect);
    else
        for (auto id : selected)
            if (auto e = world.entity_by_id(id); e && e.has<ParticleEmitter3D>())
                inspect(e.raw(), *e.get<ParticleEmitter3D>());
    if (count > limits.emitters)
        errors.push_back("particle scene exceeds emitter budget");
    if (capacity > limits.total_particles)
        errors.push_back("particle scene exceeds total configured particle capacity");
    return errors;
}
Status3D validate_particles3d(EcsWorld& world, ParticleLimits3D limits, std::span<const EcsId> selected) {
    auto diagnostics = validate_particles3d_impl(world, limits, selected);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}

} // namespace kin
