#include <kin/ecs/scene3d.hpp>

namespace kin {

void register_model3d_components(EcsWorld& world) {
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
}

} // namespace kin
