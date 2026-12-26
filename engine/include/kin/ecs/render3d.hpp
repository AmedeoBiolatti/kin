#pragma once

// 3D entities (experimental, docs/3d_plan.md): a place in the world, composed
// through the flecs hierarchy as Transform2D is, and a mesh to draw there.
//
//     world.entity().set(kin::Transform3D{.position = {2, 0, 0}})
//                   .set(kin::MeshRenderer3D{.mesh = crate, .material = {.color = brown}});
//     kin::WorldRenderState3D state{world};
//     ...each frame:
//     state.propagate_transforms();
//     state.collect(scene);   // one instanced draw a mesh and material
//     r3d.render(view, scene);
//
// A character: a skinned model and an animator, which a system steps and draws (docs/rendering_3d.md, Skinned meshes):
//
//     auto hero = std::make_shared<const kin::Model3D>(r3d.load_model("models/hero.glb").value_or({}));
//     world.entity().set(kin::Transform3D{}).set(kin::SkinnedMeshRenderer3D{.model = hero})
//                   .set(kin::Animator3D{.clip = "Walk"});
//     ...each fixed step (or frame):  state.animate(dt);   // clips, state machine, transitions, blends
//     ...each frame:                  state.propagate_transforms(); state.collect(scene);
//
// Inverse kinematics on top of the clips (docs/rendering_3d.md, Inverse kinematics): constraints on the animator,
// solved in collect() after the clips and before the joint matrices, from targets the game sets each frame:
//
//     auto& hand = animator.add_ik({.name = "right_hand", .kind = kin::IKKind3D::TwoBone,
//                                   .joints = {"shoulder_R", "elbow_R", "hand_R"}, .fade_seconds = 0.15f});
//     ...each frame:  entity.get_mut<kin::Animator3D>()->ik("right_hand").set_target(hold).set_weight(grabbing ? 1.0f :
//     0.0f);

#if !defined(KIN_EXPERIMENTAL_3D)
#error "kin's 3D rendering is experimental: configure kin with -DKIN_EXPERIMENTAL_3D=ON"
#endif

#include <flecs.h>
#include <kin/anim/state_machine.hpp>
#include <kin/core/math3d.hpp>
#include <kin/ecs/component.hpp>
#include <kin/ecs/world.hpp>
#include <kin/render3d/animation3d.hpp>
#include <kin/render3d/clip_library3d.hpp>
#include <kin/render3d/ik3d.hpp>
#include <kin/render3d/mesh3d.hpp>
#include <kin/render3d/model3d.hpp>
#include <kin/render3d/scene3d.hpp>
#include <kin/render3d/spring3d.hpp>
#include <kin/render3d/timeofday3d.hpp>
#include <kin/scene/joint_attachment3d.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kin {

class Renderer3D;

// Where an entity sits relative to its parent (flecs ChildOf), or to the
// world without one: scaled, then turned, then moved to `position`.
struct Transform3D {
    Vec3f position{};
    Quatf rotation{};
    Vec3f scale{1.0f, 1.0f, 1.0f};

    Mat4f matrix() const { return Mat4f::trs(position, rotation, scale); }
};

// Transform3D composed through the hierarchy (WorldRenderState3D::propagate_transforms):
// the entity's own space to the world's. Added with Transform3D.
struct WorldTransform3D {
    Mat4f matrix{};

    Vec3f position() const { return {matrix.m[12], matrix.m[13], matrix.m[14]}; }
};

// Optional world-space placement used only by collect(). Simulation, hierarchy,
// animation/IK targets and particles continue to use WorldTransform3D. Does not
// propagate to children; clear/disable it when no presentation override is needed.
struct RenderTransform3D {
    Mat4f matrix{};
    bool enabled = false;
};

// A mesh drawn at the entity's WorldTransform3D.
struct MeshRenderer3D {
    Mesh3D mesh;
    Material3D material{};
    Color tint = colors::white;
    bool visible = true;
    // Picking ID; zero uses the entity's low 32 bits. Temporal history has a separate
    // automatic identity including entity generation, collection scope and prefab lease.
    u32 id = 0;
};

// A complete static model, placed by Transform3D. `asset` is authored relative
// to Assets3D::root(); resolve_render3d_assets binds it on the renderer thread.
// `model` is runtime-only and may also be supplied directly from C++. With an
// Animator3D on the entity, a model whose animations move plain nodes (a door, a
// fan: Model3D::node_skeleton) plays its clips on them; without one it is drawn at rest.
struct ModelRenderer3D {
    std::shared_ptr<const Model3D> model;
    Color tint = colors::white;
    bool visible = true;
    u32 id = 0; // picking ID; zero uses the entity's low 32 bits. History is generation/lease aware.
    ComponentAssetRef asset;
};

struct MaterialBinding3D;
// Optional material patches for one static/skinned model. Only asset/variant
// are authored; binding is immutable runtime data shared through Assets3D.
struct ModelMaterials3D {
    ComponentAssetRef asset;
    std::string variant;
    std::shared_ptr<const MaterialBinding3D> binding;
};
// The materials an entity's model is drawn with: its ModelMaterials3D binding, where it was made for this model (one
// material a part); null: the model's own.
const MaterialBinding3D* bound_materials3d(flecs::entity entity, const ModelRenderer3D& renderer);

// A point light at the entity's WorldTransform3D (P3b; opt-in: no light components, no lights).
// WorldRenderState3D::collect adds each to Scene3D::lights.points, with the entity's id as the light's id (so its
// shadow slot is kept while it stays important).
struct PointLight3D {
    LinearRgb color{1.0f, 1.0f, 1.0f}; // linear; as PointLightSource3D::color
    f32 radius = 5.0f;
    f32 size = 0.01f;
    f32 volumetric = 1.0f; // times its light in the fog's air (Fog3D::volumetric); 0: none
    bool shadow_enabled = false;
    u32 shadow_resolution = 0;       // texels; 0 uses Lights3D::local_shadow_resolution
    f32 shadow_bias = 1.0f;          // map texels
    f32 shadow_normal_offset = 1.5f; // map texels
    f32 shadow_near_plane = 0.05f;   // metres
    f32 shadow_distance = 0.0f;      // metres; 0 uses radius
    f32 shadow_softness = 1.0f;      // map texels
    bool enabled = true;
    LightBake3D bake = LightBake3D::Realtime; // its part in baked lighting (SceneEnvironment3D::baked_lighting)
};

// A spot light at the entity's WorldTransform3D, shining down the entity's own -Z axis (the way a camera looks; turn
// the entity to aim it, or parent it to a camera or a hand). collect() adds each to Scene3D::lights.spots.
struct SpotLight3D {
    LinearRgb color{1.0f, 1.0f, 1.0f};
    f32 radius = 10.0f;
    f32 size = 0.01f;
    f32 inner_angle = 20.0f; // degrees; see SpotLightSource3D
    f32 outer_angle = 30.0f;
    f32 volumetric = 1.0f; // times its light in the fog's air (Fog3D::volumetric); 0: none
    bool shadow_enabled = false;
    u32 shadow_resolution = 0;       // texels; 0 uses Lights3D::local_shadow_resolution
    f32 shadow_bias = 1.0f;          // map texels
    f32 shadow_normal_offset = 1.5f; // map texels
    f32 shadow_near_plane = 0.05f;   // metres
    f32 shadow_distance = 0.0f;      // metres; 0 uses radius
    f32 shadow_softness = 1.0f;      // map texels
    bool enabled = true;
    LightBake3D bake = LightBake3D::Realtime; // its part in baked lighting (SceneEnvironment3D::baked_lighting)
};

// What stands still for baked lighting (docs/rendering_3d.md, "Baked lighting"; bake_scene_lighting): the entity's
// MeshRenderer3D, or its ModelRenderer3D's parts that neither bend nor morph, are baked where they are, hiding and
// bouncing light. `lightmapped`: each gets a lightmap (its meshes need lightmap UVs: a model's second UV set, or
// MeshOptions3D::lightmap_uv), else the bake's probes light it. `lightmap` is the bake's: the first part's placement
// plus one (a model's parts follow in order), 0: none; saved with the scene.
struct StaticLighting3D {
    bool lightmapped = true;
    f32 texel_scale = 1.0f; // times the bake's texels a unit, for this entity
    u32 lightmap = 0;
};

// A particle emitter at the entity's WorldTransform3D (P3c; opt-in: no emitters, no particles). The simulation is the
// component's own state (`system`: its seed, its desc, its live particles), stepped by
// WorldRenderState3D::simulate_particles and drawn by collect(). The emitter's shape and directions are in the entity's
// space (a cone's axis is the entity's +Y: turn the entity to aim it).
struct ParticleEmitter3D {
    ParticleSystem3D system{};
    bool enabled = true;             // false: no births, and not drawn (the live particles are kept)
    bool emitting = true;            // false: stop births while existing particles finish visibly
    ComponentAssetRef texture_asset; // empty: procedural disc, or a C++ texture
    bool texture_nearest = false;
    std::string bound_texture; // runtime-only; empty refs clear only authored bindings
};

// Mirrors and portals on entities (docs/rendering_3d.md, Mirrors and portals; PlanarViews3D in
// kin/scene/planar_views3d.hpp renders them, SceneSession3D on its own). Each is a surface in the entity's XY plane,
// centred on it, its front its +Z, `size` wide (its X) and high (its Y) times the entity's scale; PlanarViews3D draws
// it (pick answers the entity) and renders the picture it shows into a view of its own when it is on screen: of where
// it shows only, with the main view's samples and its pixels' density times `resolution` (1: as sharp as the view).
//
// A mirror, still water, a polished floor: its reflection is its picture, weighed as kin's material weighs a
// reflection (its colour, metallic and roughness: water reflects little head on and much at a glance, a silver mirror
// all of it). `normal_asset` (a normal map, linear: water's ripples) repeats `uv_scale` times across it and moves by
// `flow` a second; `distortion` (world units) is how far its ripples move where the picture is read.
struct Mirror3D {
    bool enabled = true;
    Vec2f size{2.0f, 2.0f};
    Color color = Color::rgb(235, 235, 240);
    f32 metallic = 1.0f;
    f32 roughness = 0.045f;
    ComponentAssetRef normal_asset;
    f32 normal_scale = 1.0f;
    Vec2f uv_scale{1.0f, 1.0f};
    Vec2f flow{0.0f, 0.0f};
    f32 distortion = 0.0f;
    f32 strength = 1.0f;   // how much of the reflection its picture is
    f32 resolution = 1.0f; // its picture's pixels' density, a share of the view's
    // Water you see into (refraction_view): `refraction` of what is below shows through (0: none, a mirror), bent by
    // the ripples by `refraction_distortion`, fading into `murk` as it deepens (half of it gone about `murk_depth`
    // down).
    f32 refraction = 0.0f;
    f32 refraction_distortion = 0.1f;
    Color murk = Color::rgb(28, 64, 70);
    f32 murk_depth = 1.5f;
    Texture normal; // runtime: normal_asset's (resolve_render3d_assets), or one from C++
    std::string bound_normal;
};

// A portal: the entity `exit` (another portal, or any entity: its placing is the exit's) is what it opens onto, in at
// this one's front and out of the exit's front (portal_view). `depth`: how many levels of it seen through itself are
// drawn (two portals facing each other show their corridor that deep); the deepest, and the portal in other planar
// views' pictures, is `stand_in`, unlit. Things go through it by portal_step (kin/scene/planar_views3d.hpp; Lua
// scene3d.portal_step).
// Goes through portals (PortalTravel3D, kin/scene/planar_views3d.hpp): when the point `height` above the entity's
// origin (a character's waist: the openings may start above its feet) crosses an enabled portal's opening from its
// front, the entity is put at the exit (its character or dynamic body carried by the physics, its velocity turned with
// it: WorldPhysicsState3D::carry; else its Transform3D moved and turned). SceneSession3D runs it after each physics
// step.
// A heightmap terrain (docs/rendering_3d.md, Terrain): a .kinterrain file (`terrain`, relative to the content root)
// drawn at its own origin moved by the entity's world position (not turned or scaled), with a static Jolt height field
// of it in the scene's physics (SceneSession3DOptions::physics) when `collision`. SceneSession3D loads, draws and keeps
// it (Terrains3D, kin/scene/terrains3d.hpp); Terrains3D::terrain gives game code the loaded terrain to sculpt.
struct TerrainRenderer3D {
    bool enabled = true;
    ComponentAssetRef terrain;
    bool collision = true;
    // Picking ID; zero uses the entity's low 32 bits.
    u32 id = 0;
};

struct PortalTraveller3D {
    bool enabled = true;
    f32 height = 1.0f;
};

struct Portal3D {
    // What the surface does to its picture (kin's planar_window surface): nothing; ripples spreading from where things
    // go through, as on water; a vortex turning round its middle, spun faster by what goes through; a glitching
    // signal, its picture torn and split in colour, worst where things go through; a liquid membrane, wobbling, a
    // soap film's colours at a glance, rippled by what goes through. Each with a glow at its rim.
    enum class Effect : u8 { None, Ripples, Vortex, Glitch, Membrane };
    bool enabled = true;
    Vec2f size{1.8f, 2.8f};
    ComponentEntityRef exit{};
    u32 depth = 1;
    f32 resolution = 1.0f;
    Color stand_in = Color::rgb(24, 40, 52);
    Effect effect = Effect::None;
    f32 effect_strength = 1.0f;
};

// A skinned model (a character) drawn at the entity's WorldTransform3D, in the pose of the entity's Animator3D (the
// rest pose without one). Not MeshRenderer3D: a mesh renderer's entities are instances of one mesh and merge into one
// draw, and a character is a model of several parts with a skeleton and a pose of its own.
// A reflection probe (kin/render3d/reflection_probes3d.hpp): the scene seen all round from the entity's place, which
// the glossy surfaces inside its box reflect, parallax-corrected, in place of the environment. Its boxes are round the
// entity (plus `box_offset`), turned and scaled as it is. Captured when it first shows, when it moves, when `recapture`
// changes, every `interval` seconds (0: not on a clock) or every frame (`every_frame`: a shiny thing's own probe, with
// `hide_self`, the entity's own copies left out of its picture; `faces_per_frame` of its six faces a frame, in turn,
// the picture updated (and filtered) when all six are new: 2 costs a third of 6, the reflection three frames late).
// With `baked` (a Radiance .hdr panorama in the content: ReflectionProbes3D::bake writes them) it is loaded from there
// instead, and captured only when `recapture` changes. SceneSession3D captures and places them (ReflectionProbes3D,
// kin/scene/reflection_probes3d.hpp).
struct ReflectionProbe3D {
    bool enabled = true;
    Vec3f extent{5.0f, 5.0f, 5.0f};
    Vec3f box_offset{};
    f32 blend = 0.5f;
    bool parallax = true;
    Vec3f parallax_extent{};
    f32 intensity = 1.0f;
    bool diffuse = true;
    i32 priority = 0;
    u32 resolution = 128;
    f32 interval = 0.0f;
    bool every_frame = false;
    u32 faces_per_frame = 6; // 1 to 6 (every_frame)
    bool hide_self = false;
    f32 z_near = 0.05f;
    u32 recapture = 0;
    ComponentAssetRef baked;
};

struct SkinnedMeshRenderer3D {
    // Its parts, skeleton and clips. Shared: the entity keeps it alive (the animator points into it).
    std::shared_ptr<const Model3D> model;
    Color tint = colors::white;
    bool visible = true;
    // Picking ID for every part; zero uses the entity's low 32 bits. Temporal history
    // uses an independent generation/lease-aware identity, subdivided per model part.
    u32 id = 0;
    // Optional authored reference; model stays runtime-only. Resolve before
    // animation/physics setup. An empty reference leaves C++ models untouched.
    ComponentAssetRef asset;
};

// One morph target weight by the target's name (MorphWeights3D).
struct MorphWeight3D {
    std::string target;
    f32 weight = 0.0f;
    friend bool operator==(const MorphWeight3D&, const MorphWeight3D&) = default;
};

// Morph target weights (docs/rendering_3d.md, Morph targets) for the model of the entity's SkinnedMeshRenderer3D or
// ModelRenderer3D: a face's expression, a door's dent. Each part of the model with a target of a listed name shows that
// weight (within [-1, 1]); the other targets keep what the clips of the entity's Animator3D give them (when `animated`)
// or the weights the model was made with. The model's meshes are shared by every entity drawing it, so the entity draws
// copies of its own of the parts with targets (made by WorldRenderState3D::apply_morphs, once a model; their memory is
// the parts' vertices again). Without this component an entity draws the model's shared meshes, at their weights.
// Authored as one string, "smile=0.8, blink=1" (`weights` in a scene file; Lua scene3d.set_morph_weight).
struct MorphWeights3D {
    std::vector<MorphWeight3D> weights;
    bool animated = true;
    // The weight set for `target`, or `fallback` when none is.
    f32 get(std::string_view target, f32 fallback = 0.0f) const {
        for (const MorphWeight3D& w : weights)
            if (w.target == target)
                return w.weight;
        return fallback;
    }
    // Sets (or adds) `target`'s weight; erase() takes it away (the clips' or the model's weight again).
    void set(std::string_view target, f32 weight) {
        for (MorphWeight3D& w : weights)
            if (w.target == target) {
                w.weight = weight;
                return;
            }
        weights.push_back({std::string(target), weight});
    }
    void erase(std::string_view target) {
        std::erase_if(weights, [&](const MorphWeight3D& w) { return w.target == target; });
    }

    // --- set by WorldRenderState3D::apply_morphs; not for setting
    std::vector<Mesh3D> meshes;            // by model part: the entity's copy, or empty (the part's own)
    std::weak_ptr<const Model3D> made_for; // the model they are copies of
    flecs::entity_t made_by = 0;           // the entity they were made for (a copied component makes its own)
};

// A decal (Decal3D: docs/rendering_3d.md, Decals) at the entity's WorldTransform3D: the box is the entity's space
// scaled by `size` (the picture's width along X, the depth it reaches along Y, its height along Z), projected along the
// entity's -Y. `decal.transform` is ignored. `texture_asset` and `normal_asset` are authored images relative to
// Assets3D::root(), bound by resolve_render3d_assets (empty: `decal.texture`/`decal.normal` as set from C++).
struct DecalRenderer3D {
    Decal3D decal{};
    Vec3f size{1.0f, 1.0f, 1.0f};
    bool visible = true;
    ComponentAssetRef texture_asset, normal_asset;
    std::string bound_texture, bound_normal; // runtime-only: the paths bound
};

// What a constraint aims at: a point of the world, a point carried by another entity (its WorldTransform3D of the
// current frame, so it follows it; an entity that is gone or has no WorldTransform3D counts as no target), or nothing.
struct IKTarget3D {
    enum class Kind : u8 { None, World, Entity, SceneEntity };
    Kind kind = Kind::None;
    // World: the point. Entity: an offset in that entity's own space (a hold's grip point).
    Vec3f position{};
    flecs::entity_t entity = 0;
    SceneEntity3D scene_entity; // scene generation and pool lease checked every animation/solve
};

enum class IKKind3D : u8 {
    TwoBone,    // joints: root, mid, end (shoulder, elbow, hand). The end goes to the target.
    LookAt,     // joints: root to tip (spine, neck, head). The tip's aim axis turns to the target.
    FootPlacer, // joints: the pelvis, then hip, knee, ankle for each leg. The `ground` query puts the feet; no target.
    Fabrik, // joints: root to tip, any number (a tail, a rope, a spine). The tip goes to the target; `pole` turns the
            // bulge.
};

// A collection-only world-space target pose.
struct IKTargetPose3D {
    Vec3f position{};
    Quatf rotation{};
};

// One constraint of an Animator3D. Joint names are looked up in the model's skeleton when the animator binds to it (and
// again when the model changes); one that is not found makes the constraint do nothing. Everything is plain data, so a
// constraint can be built in a prefab-like table and changed per frame through the setters.
struct IKConstraint3D {
    // Where a pole is given, for a two-bone chain (and the knees of a foot placer).
    enum class Pole : u8 {
        None,           // the elbow stays on the side the clips bend it to
        WorldPosition,  // a point of the world the elbow points to
        ModelDirection, // a direction in the model's space (the entity's own axes) the elbow points along
    };

    std::string name;
    IKKind3D kind = IKKind3D::TwoBone;
    std::vector<std::string> joints;
    // The goal weight 0..1 and how long a change of it takes to take effect (0: at once); the weight in force eases
    // linearly in that time and is shaped by a smoothstep, so a hand lifts to a hold and lets go without a jerk.
    f32 weight = 1.0f;
    f32 fade_seconds = 0.0f;

    IKTarget3D target;
    Pole pole = Pole::None;
    Vec3f pole_vector{};

    // Two-bone: stretch, minimum and maximum bend, the hinge and the twist limit (its weight and pole are taken from
    // the fields above); with `match_rotation` the end joint is turned to `target_rotation` (a world-space orientation:
    // a hand to a hold's surface) by `rotation_weight`. The knees of a foot placer take these too.
    TwoBoneOptions3D two_bone;
    bool match_rotation = false;
    Quatf target_rotation{};
    f32 rotation_weight = 1.0f;

    // Look-at: per joint (parallel to `joints`: weight and limits; `joint` is ignored) and the options.
    std::vector<LookAtJoint3D> look_links;
    LookAtOptions3D look_at;

    // Fabrik: tolerance, iterations, whether the first joint is fixed, its pole is `pole` above (the weight is taken
    // from above).
    FabrikOptions3D fabrik;

    // Foot placer: the ankle's height above the sole for each leg (0.1 when missing), the options, and the ground as
    // the game knows it, in WORLD space (a physics raycast); the knees follow the pole as above (none: they keep the
    // clips' bend). `foot.up`, `ground_level` and the heights are in the model's space. Foot locking (`foot.lock_feet`)
    // holds a planted foot in the world while the entity moves. `toe_joints` names a toe for each leg (an empty name:
    // none; the list may be shorter) and `toe_heights` the ball's height above the sole (0.03 when missing); each toe
    // costs the game's query one more call a frame. The same line is asked for once a frame, however many times the
    // constraints are solved; a foot that its clips lift asks for a few more, to see where it comes down.
    std::vector<f32> foot_heights;
    std::vector<std::string> toe_joints;
    std::vector<f32> toe_heights;
    FootPlacementOptions3D foot;
    GroundQuery3D ground;

    // --- the per-frame API (each returns the constraint, to chain)
    IKConstraint3D& set_target(Vec3f world_position) {
        target = {IKTarget3D::Kind::World, world_position, 0};
        return *this;
    }
    IKConstraint3D& set_target(flecs::entity entity, Vec3f local_offset = {}) {
        target = {IKTarget3D::Kind::Entity, local_offset, entity.id()};
        return *this;
    }
    IKConstraint3D& set_scene_target(SceneEntity3D entity, Vec3f local_offset = {}) {
        target = {IKTarget3D::Kind::SceneEntity, local_offset, 0, entity};
        return *this;
    }
    IKConstraint3D& clear_target() {
        target = {};
        return *this;
    }
    IKConstraint3D& set_weight(f32 goal) {
        weight = goal;
        return *this;
    }
    IKConstraint3D& set_pole_position(Vec3f world_position) {
        pole = Pole::WorldPosition;
        pole_vector = world_position;
        return *this;
    }
    IKConstraint3D& set_pole_direction(Vec3f model_direction) {
        pole = Pole::ModelDirection;
        pole_vector = model_direction;
        return *this;
    }
    IKConstraint3D& set_target_rotation(Quatf world_rotation, f32 weight_of_rotation = 1.0f) {
        match_rotation = true;
        target_rotation = world_rotation;
        rotation_weight = weight_of_rotation;
        return *this;
    }

    // --- set by the system; not for setting
    f32 current = 0.0f;        // the weight in force before the smoothstep
    bool target_valid = false; // the target exists this frame
    LookAtState3D look_state;  // the followed direction, in world space
    Vec3f last_target{};       // the last world point the target gave (a target that goes away is let go of from there)
    bool has_last_target = false;
    FootPlacementState3D foot_state;
    TwoBoneState3D bend_state; // the side the elbow was on (two_bone.bend_swing_degrees_per_second)
    struct GroundCache {
        u64 epoch = ~u64{0};
        Vec3f from{}, to{};
        std::optional<GroundHit3D> hit;
    };
    std::vector<GroundCache> ground_cache; // the query's answers of this frame
    std::vector<i32> resolved;             // joint indices of `joints`
    std::vector<i32> resolved_toes;        // joint indices of `toe_joints` (-1: none)
    // The skeleton `resolved` was looked up in. An address is not an identity (a skeleton freed and replaced can come
    // back at it), so this is only compared within one binding of the animator to a model: animate() clears it whenever
    // the animator rebinds.
    const Skeleton3D* resolved_for = nullptr;
};

// A pose that something else writes over the clips' and the constraints' (ragdoll physics:
// kin/physics3d/ragdoll3d.hpp): per joint a share (0 leaves the joint as the clips and IK made it, 1 takes the physics
// body's place) and that place in the WORLD. It is applied after the clips, layers and IK constraints and before the
// joint matrices, so that the skinned draw, the TAA velocity, the shadow pass and the shadow cache all see it. The
// rotation is taken from the body for every joint with a share; the translation too for the joints at the top of the
// shared part (their parent has less share), so that bone lengths and scale stay those of the pose. Empty (the default)
// changes nothing. WorldPhysicsState3D fills it for an entity with a Ragdoll3D; a game may fill it itself (a puppet).
struct PoseOverride3D {
    std::vector<f32> weights;    // by joint (the skeleton's joint count; any other size is ignored)
    std::vector<Vec3f> position; // world
    std::vector<Quatf> rotation;

    bool empty() const { return weights.empty(); }
    void clear() {
        weights.clear();
        position.clear();
        rotation.clear();
    }
};

// Shared, authored definitions. One playback in each slot (ActionPlayback3D::slot); no action queue.
struct CharacterAction3D {
    std::string name, clip, mask_joint;
    ActionPlayback3D playback; // mask_joint index is resolved from the name
};
using CharacterActions3D = std::vector<CharacterAction3D>;

// How far a character leans into its turns, starts and stops (Animator3D::lean).
struct Lean3D {
    f32 amount = 0.5f; // of what a body needs to keep its balance; 1: all of it
    f32 max_degrees = 12.0f;
    f32 seconds = 0.25f;   // how long it takes to follow
    f32 level_head = 0.5f; // how much of it the head of a human is turned back by
};

// What plays on a skinned entity, as data: a clip by name, or a state machine (kin/anim's AnimationStateMachine, driven
// by `params`) that chooses it, with transitions and blends by one or two parameters; layers over it with masks.
// WorldRenderState3D::animate steps it. A state `s` plays the blend space `blend_spaces[s]` if there is one, else the
// clip `machine->states[s]` (the state's own name if the machine gives none). It poses the first skin of a
// SkinnedMeshRenderer3D's model, or the node skeleton (Model3D::node_skeleton) of a ModelRenderer3D's: its clips,
// layers' masks and IK joints are looked up in that one.
struct Animator3D {
    // One point of a blend: `clip` plays at `position` of the parameter, and `across` of the second. With neither it is
    // at the speed that its feet go (AnimClip3D::gait): 0 for a clip that stands, below 0 for one that walks backwards;
    // in a blend of two parameters at how fast that is ahead, and to its right.
    struct BlendEntry {
        std::string clip;
        std::optional<f32> position{}, across{};
    };
    // Two or more clips blended by the float parameter `parameter` of `params` (speed: walk at 1.5, run at 4.5); or by
    // two, for a character that walks one way and looks another (forward and sideways).
    struct BlendSpace {
        std::string parameter;
        std::vector<BlendEntry> entries;
        std::string across{}; // the second parameter; none: a blend along the first
        // The parameters are the character's speed over the ground (what CharacterAnimationLink3D gives), and the clips
        // play at the pace that keeps their feet from sliding, whatever the entity's scale (BlendPlayback3D). When not
        // set: if no entry has a position.
        std::optional<bool> match_speed{};
        // How far the picture is behind the parameters, for it not to jump when they do (BlendPlayback3D).
        f32 ease_seconds = 0.1f;
        bool matches_speed() const;
    };
    // A layer over the base: `clip` on the joints of `mask_joint` and below (all, when empty), by `weight`; additive
    // layers add what the clip changes from its first frame (a lean, a breath).
    struct LayerConfig {
        std::string clip;
        std::string mask_joint;
        bool include_root = true;
        f32 weight = 1.0f;
        f32 speed = 1.0f;
        bool loop = true;
        bool additive = false;
        // The layer shows by this parameter: `weight` times it, a bool being 0 or 1 and a float held between them. It
        // comes and goes over `fade_seconds`, and starts its clip again each time it comes. None: it always shows.
        std::string parameter{};
        // Also how long a change of the layer's clip or joints takes, as a change of the base clip does.
        f32 fade_seconds = 0.2f;
    };
    // How long the change from state `from` to `to` takes; an empty name matches any. The first match decides; with
    // none it is the machine's own time for that transition (AnimTransition::blend, when above 0), else `fade_seconds`.
    struct Fade {
        std::string from, to;
        f32 seconds = 0.2f;
    };

    // Without a machine: the base clip's name. A change of clip or state is inertialized
    // (AnimationPlayer3D::transition_to): the new one plays at once, and what the old picture differed by dies away
    // over `fade_seconds`.
    std::string clip;
    // Clips of other files, for the names the model itself has no clip for: here, and in states, blends, layers and
    // actions. Fitted to the model's skeleton, whoever they were made for.
    std::shared_ptr<const ClipLibrary3D> library;
    f32 speed = 1.0f;
    bool loop = true;
    bool playing = true;
    f32 fade_seconds = 0.2f;
    std::vector<LayerConfig> layers;
    // The base layer's root motion moved onto the entity's Transform3D (its translation, turned by the entity's
    // rotation, and its rotation when `root_motion_axes.rotation`); the root joint is then held at rest in those axes.
    bool apply_root_motion = false;
    // Or only held: the root joint stays at rest in those axes (the character animates in place) and the entity is not
    // moved.
    bool remove_root_motion = false;
    RootMotionAxes3D root_motion_axes{};

    // With a machine: the state it is in (empty: machine->initial), its parameters (set them from game code: speed,
    // grounded, climbing; triggers are consumed by the transition that takes them), blend spaces by state, fade
    // lengths.
    std::shared_ptr<const AnimationStateMachine> machine;
    AnimationParams params;
    std::string state;
    std::unordered_map<std::string, BlendSpace> blend_spaces;
    std::vector<Fade> fades;
    // The states that play through once and hold their last frame (a jump, a landing), where `loop` has the others
    // repeat. A transition on CondOp::Finished leaves such a state at its end; one that repeats never finishes.
    std::vector<std::string> once;

    // Inverse kinematics, applied after the clips and layers, in this order, each seeing the one before's result (see
    // IKConstraint3D). An animator with none is exactly what it was without this field.
    std::vector<IKConstraint3D> ik_constraints;
    IKConstraint3D& add_ik(IKConstraint3D constraint) { return ik_constraints.emplace_back(std::move(constraint)); }
    // The constraint called `name`, or null.
    IKConstraint3D* find_ik(std::string_view name) {
        for (IKConstraint3D& c : ik_constraints) {
            if (c.name == name) {
                return &c;
            }
        }
        return nullptr;
    }
    const IKConstraint3D* find_ik(std::string_view name) const {
        for (const auto& constraint : ik_constraints)
            if (constraint.name == name)
                return &constraint;
        return nullptr;
    }
    // The constraint called `name`; one is made (a two-bone with no joints, which does nothing) when there is none, so
    // that `animator.ik("left_hand").set_target(...)` is always valid.
    IKConstraint3D& ik(std::string_view name) {
        if (IKConstraint3D* found = find_ik(name)) {
            return *found;
        }
        IKConstraint3D made;
        made.name = std::string(name);
        return ik_constraints.emplace_back(std::move(made));
    }

    // Leaning into turns, starts and stops, as a runner does: the body tips about the model's origin, where it stands,
    // by how its entity speeds up and turns, before the constraints.
    std::optional<Lean3D> lean{};

    // Physics (or any puppeteer) writing over the pose: see PoseOverride3D. The constraints' result and `ik_pose` /
    // `ik_world` below include it when it is set.
    PoseOverride3D pose_override;

    // Hair, straps, a tail: joints that swing by themselves, after all of the above (see SpringJoints3D).
    std::vector<SpringJoints3D> springs{};

    // Whether the clips' pose is worked on as it is drawn: by constraints, a lean or springs.
    bool adjusts_pose() const { return !ik_constraints.empty() || lean || !springs.empty(); }

    // After collect() (or apply_ik()) with any of them: the pose they made (the clips' pose with the IK on it), and the
    // world matrices of its joints in the model's space, for gameplay that wants to know where the hand is. Empty
    // without.
    Pose3D ik_pose;
    std::vector<Mat4f> ik_world;

    // Optional shared marker table; no per-entity string copies. Read after
    // animate(), before the next step. Dispatch drains; unhandled channels expire.
    std::shared_ptr<const CharacterActions3D> actions;
    std::shared_ptr<const AnimationEventTracks3D> event_tracks;
    AnimationEventBatch3D events;

    // Set by animate(): the player, and what it was bound to and plays. Not for setting.
    AnimationPlayer3D player;
    // The model the player is bound to. `bound` is only its address, kept for readers that compare it: a model freed
    // and replaced can come back at the same address, so what decides a rebind is `bound_model`'s owner (bound_to).
    const Model3D* bound = nullptr;
    std::weak_ptr<const Model3D> bound_model;
    std::shared_ptr<const ClipLibrary3D> bound_library; // whose clips it may be playing
    bool bound_to(const std::shared_ptr<const Model3D>& model) const {
        return model && bound == model.get() && !bound_model.owner_before(model) && !model.owner_before(bound_model);
    }
    std::string applied;
    std::vector<std::string> applied_layers;
    std::vector<f32> layer_shares; // how far each layer has come in, by its parameter
    // For drawing it between two steps: the animate() that last stepped it, where its entity stood then, and whether
    // that was a new place.
    u64 step = 0;
    Mat4f step_place{};
    bool step_moved = false;
    // How it leans (sideways off its up, for each unit up), before that step and after it, and how fast that changes;
    // the speed it went at; and the joint of its head (-2: not looked up).
    struct Leaning {
        Vec3f before{}, now{}, rate{}, pace{};
        i32 head = -2;
    } leaning;
    // The time its constraints and springs were last worked out for (none yet).
    f64 solved = std::numeric_limits<f64>::infinity();
};

// The clip an animated entity plays for `name`: its model's own, else its animator's library's. Null: neither has it.
const AnimClip3D* find_clip3d(EcsEntity actor, std::string_view name);
// Where `clip`, found for `entry`, is in its blend: at the entry's position, or at the speed of its own steps.
BlendPoint3D blend_point3d(const Animator3D::BlendSpace& space, const Animator3D::BlendEntry& entry,
                           const AnimClip3D* clip);

// Assets must already be resolved. Works before the first animate() as well as
// during ordinary fixed-step systems; invalid requests/busy slots return zero.
// Restart the same definition with Replace. Base locomotion continues underneath.
ActionToken3D play_action3d(EcsEntity actor, std::string_view name, ActionStart3D start = ActionStart3D::IfIdle);
bool cancel_action3d(EcsEntity actor, ActionToken3D token, f32 fade_seconds = -1);
ActionStatus3D action_status3d(EcsEntity actor, ActionToken3D token);

class AnimationEventDispatch;
// Consume once after animate(), e.g. in SystemPhase::Audio. Handlers receive the
// animated entity. 3D markers do not resolve the 2D target/offset fields. Returns
// the number of unhandled events; these are discarded, never kept in a queue.
u32 dispatch_animation_events3d(EcsWorld& world, const AnimationEventDispatch& dispatch);

enum class SceneMutationMode3D : u8 { Conservative, Tracked };

struct SceneWorkStats3D {
    u64 transform_flushes = 0, transform_visits = 0, transforms_recomputed = 0, transforms_reused = 0;
    u64 topology_rebuilds = 0, collection_visits = 0, collection_updates = 0, collection_reuses = 0;
    u64 collection_fallbacks = 0, tracking_bytes = 0;
    u64 particle_validation_runs = 0, particle_validation_reuses = 0;
};

class WorldRenderState3D {
public:
    explicit WorldRenderState3D(flecs::world& world);
    explicit WorldRenderState3D(EcsWorld& world) : WorldRenderState3D(world.raw()) { _ecs = &world; }
    ~WorldRenderState3D();
    WorldRenderState3D(const WorldRenderState3D&) = delete;
    WorldRenderState3D& operator=(const WorldRenderState3D&) = delete;

    // Conservative preserves escaped raw writes. Tracked requires set/modified
    // for component writes, or explicit invalidation after external changes.
    void mutation_mode(SceneMutationMode3D mode);
    SceneMutationMode3D mutation_mode() const;
    void invalidate();
    // Configuration revision for particle validation (tracked writes only).
    u64 particle_configuration_revision() const;
    SceneWorkStats3D work_stats() const;
    void reset_work_stats();

    // Every WorldTransform3D from its Transform3D and its parent's, parents first.
    void propagate_transforms();
    // (Also: a light in `scene` for each PointLight3D and SpotLight3D, at its entity's place.)
    // A draw into `scene` for each mesh and material the MeshRenderers use, all
    // their entities instances of it (in the order the world keeps them); and each SkinnedMeshRenderer3D's model in its
    // animator's pose (draw_skinned, one range of matrices for all its parts). A ModelRenderer3D's parts join the
    // MeshRenderers' draws, those that hang from an animated node placed by its animator's pose of them.
    using Presentation3D = std::function<std::optional<Mat4f>(flecs::entity)>;
    using PosePresentation3D = std::function<const PoseOverride3D*(flecs::entity)>;
    // Optional collection-only hand target sampling; does not replace authored targets.
    using IKPresentation3D = std::function<std::optional<IKTargetPose3D>(const IKConstraint3D&)>;
    // `alpha`: how far this frame is between the last two steps, for what is drawn between them: particles, and the
    // pose of an animator whose entity `presentation` (or a RenderTransform3D) places between them too, or that stood
    // still. One that moved with neither is drawn as the last step left it, so that its feet stay with its place.
    void collect(Scene3D& scene, const Presentation3D& presentation = {}, const PosePresentation3D& poses = {},
                 const IKPresentation3D& ik = {}, f32 alpha = 1);
    // Morph targets: for each entity with a MorphWeights3D and a model with targets, makes its own copies of the parts
    // with targets (once a model) and sets their weights: the model's, then its Animator3D's clips' (when `animated`),
    // then the named ones. Call it after animate() and before collect(), on the renderer's thread (SceneFrame3D does);
    // collect() draws the copies. Unchanged weights cost nothing.
    void apply_morphs(Renderer3D& renderer);
    // Release reusable mesh/material buckets after bulk removal. ECS-owned
    // handles remain intact; the next collect rebuilds active buckets.
    void clear_collection_cache();
    // Steps every Animator3D by `dt` seconds (call it once per fixed step, or per frame): binds it to its entity's
    // model, runs its state machine (one transition a step), transitions, blends, advances the clips and layers, and
    // moves the entity by root motion if asked. Deterministic: the same dt, parameters and clips give the same poses,
    // byte for byte.
    void animate(f32 dt);
    // Solves every animator's IK constraints against the current WorldTransform3Ds (call after propagate_transforms())
    // and fills `ik_pose` / `ik_world`. collect() does this itself; call it earlier only to read an IK'd joint before
    // drawing. Calling it more than once a frame is harmless (the smoothing advances only once per animate()), it just
    // costs again.
    void apply_ik();
    // Time of day (render3d/timeofday3d.hpp): a TimeOfDay3D component on any entity is a game clock.
    // advance_time_of_day steps each by `dt` real seconds (kin::advance: `speed` game seconds a second, hours wrapping
    // into days); apply_time_of_day puts the first one's sun, moonlight, ambient colours, sky moon and fog colour into
    // `scene` (kin::apply), and says whether there was one. Call the first once a frame (or fixed step) and the second
    // before render().
    void advance_time_of_day(f32 dt);
    bool apply_time_of_day(Scene3D& scene) const;
    // Particles and weather (render3d/particles3d.hpp, P3c). simulate_particles takes `dt` seconds for every
    // ParticleEmitter3D (each is placed at its entity's WorldTransform3D, so call propagate_transforms() first; `wind`:
    // null for still air); call it once a fixed step or frame. A Weather3D component on any entity is the game's
    // weather: advance_weather steps its clock by `dt` seconds, and apply_weather puts the first one into
    // `scene.weather`, dims `scene.lights` and thickens `scene.fog` by it from `base_fog` (call it after
    // apply_time_of_day; it says whether there was one). collect() draws the emitters' particles.
    void simulate_particles(f64 dt, const Wind3D* wind = nullptr);
    void advance_weather(f64 dt);
    bool apply_weather(Scene3D& scene, const Fog3D& base_fog) const;

private:
    friend class SceneFrame3D;
    void note_particle_validation(bool reused);
    struct Tracking;
    std::unique_ptr<Tracking> _tracking;
    u64 history_id(flecs::entity entity) const;
    u64 _history_identity; // collection scope, separate from simulation/rollback state
    const PosePresentation3D* _pose_presentation = nullptr;
    const IKPresentation3D* _ik_presentation = nullptr;
    const PoseOverride3D& pose_override_for(flecs::entity entity, const Animator3D& animator) const;
    const Presentation3D* _presentation = nullptr; // borrowed only during collect
    f32 _alpha = 1.0f;                             // collect()'s, during it
    u64 _step = 0;                                 // counts animate()
    f64 _clock = 0.0;                              // the seconds they made, and the last of them
    f32 _step_seconds = 0.0f;
    Pose3D _drawn_pose, _leaning_pose; // drawn_pose()'s and solve_pose()'s, reused
    // How far between its last two steps to draw `animator`, its entity standing at `world` and drawn at `placement`
    // (see collect()); and the clips' pose there.
    f32 drawn_alpha(const Animator3D& animator, const Mat4f& world, const Mat4f& placement) const;
    const Pose3D& drawn_pose(const Animator3D& animator, f32 alpha);
    // One animator's constraints over `base` (the clips' pose), `dt` after the last time and `ago` before the player's;
    // `world` is its entity's matrix.
    void solve_ik(Animator3D& animator, const Skeleton3D& skeleton, const Pose3D& base, const Mat4f& world,
                  const flecs::world& ecs, u64 epoch, f32 dt, f32 ago);
    // The clips' pose, `alpha` between two steps, leaning, with the constraints solved, the override applied and the
    // springs swung: in animator.ik_pose / ik_world.
    void solve_pose(Animator3D& animator, const Skeleton3D& skeleton, const Pose3D& base, const Mat4f& world,
                    const flecs::world& ecs, u64 epoch, f32 alpha, const PoseOverride3D* presented = nullptr);
    static void apply_override(Animator3D& animator, const Skeleton3D& skeleton, const PoseOverride3D& pose_override,
                               const Mat4f& to_model);
    void prepare_joint_attachments();
    std::optional<Mat4f> draw_placement(flecs::entity entity, const WorldTransform3D& world,
                                        const RenderTransform3D* presentation) const;
    bool attachment_pose_prepared(EcsId entity) const;
    EcsWorld* _ecs = nullptr; // checked scene targets need the owning registry
    flecs::query<JointAttachment3D> _attachments;
    std::array<EcsId, max_joint_attachments3d> _attachment_poses{};
    std::size_t _attachment_pose_count = 0, _active_attachments = 0;
    u64 _attachment_frame = 0;
    flecs::observer _transform_observer;
    flecs::query<WorldTransform3D, const Transform3D, const WorldTransform3D> _transforms;
    flecs::query<const WorldTransform3D, const MeshRenderer3D, const RenderTransform3D*> _meshes;
    flecs::query<const WorldTransform3D, const ModelRenderer3D, const RenderTransform3D*, Animator3D*>
        _models; // the animator is optional
    flecs::query<const SkinnedMeshRenderer3D*, const ModelRenderer3D*, Animator3D, Transform3D*>
        _animators; // optional renderers/transform: clear stale events even after renderer removal
    flecs::query<const WorldTransform3D, const SkinnedMeshRenderer3D, Animator3D*, const RenderTransform3D*>
        _skinned; // the animator is optional
    flecs::query<TimeOfDay3D> _time_of_day;
    flecs::query<const WorldTransform3D, const PointLight3D, const RenderTransform3D*> _point_lights;
    flecs::query<const WorldTransform3D, const SpotLight3D, const RenderTransform3D*> _spot_lights;
    flecs::query<const WorldTransform3D, const ParticleEmitter3D> _emitters;
    flecs::query<const WorldTransform3D, const DecalRenderer3D, const RenderTransform3D*> _decals;
    flecs::query<MorphWeights3D, const SkinnedMeshRenderer3D*, const ModelRenderer3D*, const Animator3D*> _morphs;
    std::vector<f32> _morph_scratch;
    std::vector<ParticleSprite3D> _particle_sprites;
    flecs::query<Weather3D> _weather;
    std::vector<Mat4f> _pose_scratch; // collect()'s matrices of one entity, reused
    Pose3D _rest_pose;                // a skeleton's rest pose for a model with no animator, reused
    struct RetainedBudget;
    struct Bucket {
        Mesh3D mesh;
        Material3D material;
        std::vector<MeshInstance3D> instances;
        InstanceBatch3D batch; // bounded automatic retention for substantial opaque/masked buckets
        InstanceBatch3D spare; // another live collected scene, or the previous count
        bool eligible(const RetainedBudget& budget) const;
        void rebuild();
        void retain(RetainedBudget& budget);
    };
    std::vector<Bucket> _buckets; // kept between frames, emptied each collect
    std::unordered_map<const IMeshBackend3D*, std::vector<std::size_t>> _bucket_lookup;
    bool _bucket_lookup_dirty = false;
    u64 _epoch =
        0; // advanced by animate() and propagate_transforms(): what the game's ground query said is good until it moves
};

} // namespace kin
