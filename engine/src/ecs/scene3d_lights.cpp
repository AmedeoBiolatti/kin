#include <cmath>
#include <kin/ecs/scene3d.hpp>
#include <type_traits>

namespace kin {

void register_light3d_components(EcsWorld& world) {
    auto& registry = world.components();
    const auto light_fields = [&]<class T>(const char* name) {
        if (registry.find(name))
            return;
        auto b = registry.native<T>(name);
        b.template property<Vec3f>(
             "color", [](const T& v) { return Vec3f{v.color.r, v.color.g, v.color.b}; },
             [](T& v, const Vec3f& c) {
                 if (c.x < 0 || c.y < 0 || c.z < 0)
                     return false;
                 v.color = {c.x, c.y, c.z};
                 return true;
             })
            .description("Linear; above 1 is brighter.")
            .field("radius", &T::radius)
            .units("m")
            .description("How far it reaches: nothing is lit beyond.")
            .field("size", &T::size)
            .units("m")
            .description("The light's own size: a larger one has softer shadows.")
            .field("enabled", &T::enabled);
        b.template property<bool>(
            "shadow_enabled", [](const T& v) { return v.shadow_enabled; },
            [](T& v, const bool& value) {
                v.shadow_enabled = value;
                return true;
            });
        b.template property<u32>(
            "shadow_resolution", [](const T& v) { return v.shadow_resolution; },
            [](T& v, const u32& value) {
                if (value && (value < 64 || value > 8192))
                    return false;
                v.shadow_resolution = value;
                return true;
            });
        const auto scalar = [&](const char* field, f32 T::*member, bool positive = false) {
            b.template property<f32>(
                field, [member](const T& v) { return v.*member; },
                [member, positive](T& v, const f32& value) {
                    if (!std::isfinite(value) || value < 0 || (positive && value == 0))
                        return false;
                    v.*member = value;
                    return true;
                });
        };
        scalar("shadow_bias", &T::shadow_bias);
        scalar("shadow_normal_offset", &T::shadow_normal_offset);
        scalar("shadow_near_plane", &T::shadow_near_plane, true);
        scalar("shadow_distance", &T::shadow_distance);
        scalar("shadow_softness", &T::shadow_softness);
        scalar("volumetric", &T::volumetric);
        b.template property<std::string>(
             "bake", [](const T& v) { return std::string(light_bake_name(v.bake)); },
             [](T& v, const std::string& name) {
                 const auto mode = light_bake_from_name(name);
                 if (mode)
                     v.bake = *mode;
                 return mode.has_value();
             })
            .description("Its part in baked lighting: \"realtime\" (drawn, not baked), \"mixed\" (drawn, its bounce "
                         "baked) or \"baked\" (all baked; not drawn where the scene has its bake).");
        if constexpr (std::is_same_v<T, SpotLight3D>) {
            b.field("inner_angle", &T::inner_angle)
                .units("degrees")
                .description("Inside it, full light; it fades out to the outer angle.")
                .field("outer_angle", &T::outer_angle)
                .units("degrees")
                .description("Beyond it, no light.");
        }
    };
    light_fields.template operator()<PointLight3D>("PointLight3D");
    light_fields.template operator()<SpotLight3D>("SpotLight3D");
}

} // namespace kin
