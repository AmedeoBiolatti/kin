#include <algorithm>
#include <array>
#include <cmath>
#include <kin/ecs/scene3d.hpp>

namespace kin {

void register_scene3d_settings(EcsWorld& world);
void register_particle3d_components(EcsWorld& world);
void register_surface_details3d_components(EcsWorld& world);

void register_render3d_components(EcsWorld& world) {
    register_scene3d_settings(world);
    register_particle3d_components(world);
    register_surface_details3d_components(world);
    auto& registry = world.components();
    if (!registry.find("Transform3D"))
        registry.native<Transform3D>("Transform3D")
            .field("position", &Transform3D::position)
            .units("m")
            .description("Where it is, from its parent (or the world).")
            .field("rotation", &Transform3D::rotation)
            .description("How it is turned from its parent: a quaternion (x, y, z, w).")
            .field("scale", &Transform3D::scale)
            .description("Its size on each of its axes; 1 is as made.");
    if (!registry.find("ModelRenderer3D"))
        registry.native<ModelRenderer3D>("ModelRenderer3D")
            .field("asset", &ModelRenderer3D::asset)
            .asset_type("Model")
            .description("The model drawn: a .glb or .gltf without a skin (one with a skin is SkinnedMeshRenderer's).")
            .field("tint", &ModelRenderer3D::tint)
            .description("Multiplies its materials' colours.")
            .field("visible", &ModelRenderer3D::visible)
            .field("id", &ModelRenderer3D::id)
            .description("What picking answers for it; 0: the entity's own.");
    if (!registry.find("StaticLighting3D"))
        registry.native<StaticLighting3D>("StaticLighting3D")
            .field("lightmapped", &StaticLighting3D::lightmapped)
            .description("Baked with a lightmap (its meshes need lightmap UVs); else lit by the bake's probes.")
            .field("texel_scale", &StaticLighting3D::texel_scale)
            .description("Times the bake's lightmap texels a unit, for this entity.")
            .field("lightmap", &StaticLighting3D::lightmap)
            .description("Written by the bake: its first part's lightmap placement plus one; 0: none.");
    if (!registry.find("ModelMaterials3D"))
        registry.native<ModelMaterials3D>("ModelMaterials3D")
            .field("asset", &ModelMaterials3D::asset)
            .asset_type("Materials3D")
            .description("A .kinmaterials file: changes to its model's materials.")
            .field("variant", &ModelMaterials3D::variant)
            .description("Which of the file's variants; empty: its base.");
    if (!registry.find("SkinnedMeshRenderer"))
        registry.native<SkinnedMeshRenderer3D>("SkinnedMeshRenderer")
            .field("asset", &SkinnedMeshRenderer3D::asset)
            .asset_type("Model")
            .description("The model drawn: a .glb or .gltf with a skin (Animator3D moves its joints).")
            .field("tint", &SkinnedMeshRenderer3D::tint)
            .description("Multiplies its materials' colours.")
            .field("visible", &SkinnedMeshRenderer3D::visible)
            .field("id", &SkinnedMeshRenderer3D::id)
            .description("What picking answers for it; 0: the entity's own.");
    if (!registry.find("Animator3D"))
        registry.native<Animator3D>("Animator3D")
            .field("clip", &Animator3D::clip)
            .description("The model's clip it plays, by name.")
            .field("speed", &Animator3D::speed)
            .description("1 plays at the clip's own speed.")
            .field("loop", &Animator3D::loop)
            .field("playing", &Animator3D::playing)
            .field("fade_seconds", &Animator3D::fade_seconds)
            .units("s")
            .description("How long a new clip fades in over the last.")
            .field("apply_root_motion", &Animator3D::apply_root_motion)
            .field("remove_root_motion", &Animator3D::remove_root_motion);
    if (!registry.find("Mirror3D"))
        registry.native<Mirror3D>("Mirror3D")
            .field("enabled", &Mirror3D::enabled)
            .field("size", &Mirror3D::size)
            .units("m")
            .description("How wide and high it is, in the entity's X and Y (its front faces +Z).")
            .field("color", &Mirror3D::color)
            .description("What it reflects with: white silver; a dark colour with metallic 0 for water or glass.")
            .field("metallic", &Mirror3D::metallic)
            .range(0.0, 1.0)
            .description("1: a metal mirror, which reflects all of it; 0: water, glass, a floor (more at a glance).")
            .field("roughness", &Mirror3D::roughness)
            .range(0.045, 1.0)
            .description("0.045 sharp; the picture blurs as it grows and gives way to the sky's past 0.4.")
            .field("normal", &Mirror3D::normal_asset)
            .asset_type("Image")
            .description("A normal map (water's ripples); empty: flat.")
            .field("normal_scale", &Mirror3D::normal_scale)
            .field("uv_scale", &Mirror3D::uv_scale)
            .description("How many times the normal map repeats across it.")
            .field("flow", &Mirror3D::flow)
            .description("How far the normal map moves a second (its repeats).")
            .field("distortion", &Mirror3D::distortion)
            .units("m")
            .description("How far its ripples move where the reflection is read: 0.25 for water.")
            .field("strength", &Mirror3D::strength)
            .range(0.0, 1.0)
            .description("How much of its reflection the picture is (the rest the sky's).")
            .field("resolution", &Mirror3D::resolution)
            .range(0.05, 1.0)
            .description("Its picture's sharpness, a share of the view's (1: as sharp; it covers only where it shows).")
            .field("refraction", &Mirror3D::refraction)
            .range(0.0, 1.0)
            .description("Water you see into: how much of what is below shows through (0: none, a mirror).")
            .field("refraction_distortion", &Mirror3D::refraction_distortion)
            .units("m")
            .description("How far its ripples bend what is seen below.")
            .field("murk", &Mirror3D::murk)
            .description("The water's colour where it is deep (what is below fades into it).")
            .field("murk_depth", &Mirror3D::murk_depth)
            .units("m")
            .description("How deep the water is before what is below is mostly gone into its murk.");
    if (!registry.find("TerrainRenderer3D"))
        registry.native<TerrainRenderer3D>("TerrainRenderer3D")
            .field("enabled", &TerrainRenderer3D::enabled)
            .field("terrain", &TerrainRenderer3D::terrain)
            .asset_type("Terrain3D")
            .description("A .kinterrain file (Terrain3D::save; the terrain_editor sample writes them).")
            .field("collision", &TerrainRenderer3D::collision)
            .description("A static height field of it in the scene's physics.")
            .field("id", &TerrainRenderer3D::id)
            .description("Picking ID; 0: the entity's.");
    if (!registry.find("Portal3D"))
        registry.native<Portal3D>("Portal3D")
            .field("enabled", &Portal3D::enabled)
            .field("size", &Portal3D::size)
            .units("m")
            .description("Its opening, wide and high, in the entity's X and Y (its front faces +Z).")
            .field("exit", &Portal3D::exit)
            .description("The entity it opens onto: in at this one's front, out of the exit's front.")
            .field("depth", &Portal3D::depth)
            .range(1.0, 8.0)
            .description("How many levels of it seen through itself are drawn.")
            .field("resolution", &Portal3D::resolution)
            .range(0.05, 1.0)
            .description(
                "Its pictures' sharpness, a share of the view's (1: as sharp; each covers only where it shows).")
            .field("stand_in", &Portal3D::stand_in)
            .description("What it shows where it has no picture (its deepest level, in mirrors).")
            .property<std::string>(
                "effect",
                [](const Portal3D& portal) {
                    static constexpr std::array names{"none", "ripples", "vortex", "glitch", "membrane"};
                    return std::string(names[std::min<std::size_t>(std::size_t(portal.effect), names.size() - 1)]);
                },
                [](Portal3D& portal, const std::string& name) {
                    static constexpr std::array names{"none", "ripples", "vortex", "glitch", "membrane"};
                    for (std::size_t i = 0; i < names.size(); ++i)
                        if (name == names[i]) {
                            portal.effect = Portal3D::Effect(i);
                            return true;
                        }
                    return false;
                })
            .choices({"none", "ripples", "vortex", "glitch", "membrane"})
            .description("What its surface does to its picture; all but none answer what goes through it.")
            .field("effect_strength", &Portal3D::effect_strength)
            .range(0.0, 2.0)
            .description("How strong its effect is.");
    if (!registry.find("PortalTraveller3D"))
        registry.native<PortalTraveller3D>("PortalTraveller3D")
            .field("enabled", &PortalTraveller3D::enabled)
            .field("height", &PortalTraveller3D::height)
            .units("m")
            .description("Where above its origin it goes through a portal (a character's waist).");
    if (!registry.find("ReflectionProbe3D"))
        registry.native<ReflectionProbe3D>("ReflectionProbe3D")
            .field("enabled", &ReflectionProbe3D::enabled)
            .field("extent", &ReflectionProbe3D::extent)
            .units("m")
            .description("Its influence box's half extents, round the entity: the surfaces inside reflect it.")
            .field("box_offset", &ReflectionProbe3D::box_offset)
            .units("m")
            .description("Where its boxes' centre is from the entity (where it is captured from).")
            .field("blend", &ReflectionProbe3D::blend)
            .units("m")
            .description("How far inside its box's faces it fades out, toward the probes it overlaps or the sky.")
            .field("parallax", &ReflectionProbe3D::parallax)
            .description("Read as lying on its parallax box (a room's walls); off: as if infinitely far, as the sky.")
            .field("parallax_extent", &ReflectionProbe3D::parallax_extent)
            .units("m")
            .description("The parallax box's half extents (a room's walls); zero: the influence box's.")
            .field("intensity", &ReflectionProbe3D::intensity)
            .field("diffuse", &ReflectionProbe3D::diffuse)
            .description("Lights what is inside its box too (the light it saw all round); off: reflections only.")
            .field("priority", &ReflectionProbe3D::priority)
            .description("Where boxes overlap, the higher first (equal: the smaller box first).")
            .field("resolution", &ReflectionProbe3D::resolution)
            .range(16.0, 1024.0)
            .description("Its picture's pixels a face of six (64 to 256 is plenty).")
            .field("interval", &ReflectionProbe3D::interval)
            .units("s")
            .description("Captured again this often (0: only when it first shows, moves or is asked to).")
            .field("every_frame", &ReflectionProbe3D::every_frame)
            .description("Captured every frame (six renders a frame: a shiny thing's own, small probe).")
            .field("faces_per_frame", &ReflectionProbe3D::faces_per_frame)
            .range(1.0, 6.0)
            .description(
                "With every_frame: faces rendered a frame, in turn (2: a third of the cost, three frames late).")
            .field("hide_self", &ReflectionProbe3D::hide_self)
            .description("The entity's own copies left out of its picture (a shiny sphere's probe at its centre).")
            .field("z_near", &ReflectionProbe3D::z_near)
            .units("m")
            .description("What is nearer to it than this is not in its picture.")
            .field("recapture", &ReflectionProbe3D::recapture)
            .description("Change it to capture it again.")
            .field("baked", &ReflectionProbe3D::baked)
            .asset_type("ReflectionProbe")
            .description("Its picture baked (a Radiance .hdr panorama): loaded instead of captured at run time.");
    if (!registry.find("AnimatorAsset3D"))
        registry.native<AnimatorAsset3D>("AnimatorAsset3D")
            .field("asset", &AnimatorAsset3D::asset)
            .asset_type("Animator3D")
            .description("A kin.animator3d/1 file (.kinanimator): its states, blends, layers and IK.");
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
