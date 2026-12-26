#pragma once

// 3D physics for entities (experimental, docs/physics_3d.md): a rigid body and a collider on an entity, and a system
// that makes the World3D's bodies for them, moves them from and to Transform3D, steps the world at the fixed step and
// hands the contact events to game code.
//
//     kin::World3D physics;
//     kin::WorldPhysicsState3D bodies{world, physics};
//     world.entity().set(kin::Transform3D{.position = {0, 5, 0}})
//                   .set(kin::Collider3D{.kind = kin::Collider3D::Kind::Box, .half_extents = {0.5f, 0.5f, 0.5f}})
//                   .set(kin::RigidBody3D{.density = 600.0f});
//     ...each frame:  bodies.advance(frame_seconds);        // or step(fixed_dt) from the engine's fixed step
//                     for (const kin::ContactEvent3D& e : bodies.events()) { ... bodies.entity_of(e.user_a) ... }
//
// The rules (the same as the 2D bridge's, in 3D):
//  * An entity with Transform3D and Collider3D has a body; RigidBody3D says how it moves (without it: a static body).
//    Bodies are made, in entity id order, at the next sync (step/advance/sync_bodies), where the entity is in the WORLD
//    (its Transform3D composed with its parents'), with the entity's world scale applied to the collider's sizes. A
//    body is destroyed when its entity, its Collider3D or its Transform3D goes. Changing the components of a live body
//    (a collider's size, a body's density) does nothing until `rebuild(entity)`; changing RigidBody3D::motion
//    rebuilds by itself.
//  * Bodies are world level. A dynamic body of an entity with a parent is NOT carried by the parent: it is where the
//    simulation puts it, and the entity's Transform3D is rewritten each step as its place in the world seen from the
//    parent as it is now (the parent moving leaves the body behind). A kinematic body follows its entity (with the
//    parent's motion) and a static one is moved when its entity is.
//  * Dynamic bodies write Transform3D (position and rotation; the scale is left) after the step. If game code changes
//    a dynamic entity's Transform3D between steps, the body is moved there (velocities kept).
//  * Determinism: bodies are made and destroyed in ascending entity id order, so body numbers, the step and the events
//    are the same in two runs that do the same things.
//  * A body, character, ragdoll or rope that the world refuses (a dynamic TriangleMesh, a hull of fewer than four
//  points, a
//    character shorter than its width, a rotated collider under a scale that differs between axes) is warned about once
//    and not tried again at every step: it is tried again when its components change, when `sync_entities` names it,
//    after `rebuild(entity)`, when its components go and come back, and, if the world was full, when it has room.
//  * Rollback: `World3D::restore_state` puts the bodies back but not the entities. Call `resync_from_world()` right
//  after it
//    (and after any `teleport` of bodies made outside this system) to bring Transform3D and the interpolation history
//    to the world's poses, sleeping bodies included.
//  * Characters (kin/physics3d/character3d.hpp): an entity with Transform3D and CharacterController3D has a capsule
//    controller, made after the bodies of the same sync in ascending entity id order (and it gets no body from a
//    Collider3D). The game sets `input` each step (and `facing`); the system sends it, steps the world (which updates
//    the characters before its own step), and writes the feet into Transform3D::position, the facing into its rotation
//    (physics never turns the character), and the state back into the component. A character is world level like a
//    body. Its events (landed, left the ground, hit head, contacts begun and ended) come in `character_events()` with
//    the entity ids, in the world's order.
//  * Grab and climb (kin/physics3d/traversal3d.hpp): `CharacterController3D::desc.traversal.enabled` turns it on for a
//    character; `traversal` is the limbs' command and `traversal_state` what they hold. An entity with a body can carry
//    a SurfaceMaterial3D (what a hand finds: grippable, slippery, tiring) and a Hold3D (an authored hold); both are
//    read when the body is made (`rebuild(entity)` reads them again). The grips' events (Gripped, Slipped,
//    GripReleased, Exhausted, MantleStarted, MantleFinished, MantleBlocked, Fell) come with the character events, with
//    entity ids in `user_id` and `body_user_id`. With a CharacterAnimationLink3D that names hand constraints, the hands
//    of the model are put on the anchors by IK (weight fades while they reach, hold and let go) and the character faces
//    what it hangs from.
//  * Ragdolls (kin/physics3d/ragdoll3d.hpp): an entity with Transform3D, SkinnedMeshRenderer3D and Ragdoll3D gets a
//  ragdoll,
//    made after the characters in ascending entity id order, from the model's skeleton (auto_ragdoll_desc) at its rest
//    pose placed by the entity. Its bodies are kinematic and follow the animator's clip pose until `start_ragdoll`; the
//    pose of the bodies is then written into the Animator3D's `pose_override` after each step (and by `interpolate`),
//    which WorldRenderState3D applies after the clips and IK and before the joint matrices. `hand_over_to_ragdoll`
//    takes a character from controller to ragdoll (its capsule is disabled and follows the pelvis's ground point) and
//    `recover_from_ragdoll` back (a clearance check; refused with a Blocked event when there is no room).
//  * Ropes (kin/physics3d/rope3d.hpp): an entity with Rope3D gets a rope, made after the ragdolls. `Rope3D::points()`,
//    `closest_point` and `tension` read what the last step left; `render` draws it as a tube (collect_ropes).

#if !defined(KIN_EXPERIMENTAL_3D)
#error "kin's 3D physics is experimental: configure kin with -DKIN_EXPERIMENTAL_3D=ON"
#endif

#include <kin/ecs/render3d.hpp>
#include <kin/physics3d/debug_draw3d.hpp>
#include <kin/physics3d/world3d.hpp>
#include <kin/render3d/ik3d.hpp>
#include <kin/render3d/mesh3d.hpp>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace kin {

class Renderer3D;
class Scene3D;
class PhysicsAssets3D;
struct CookedCollider3D;

// What an entity collides as.
struct Collider3D {
    enum class Kind : u8 { Box, Sphere, Capsule, Cylinder, ConvexHull, TriangleMesh, Compound };
    Kind kind = Kind::Box;
    Vec3f half_extents{0.5f, 0.5f, 0.5f}; // Box
    f32 radius = 0.5f;                    // Sphere, Capsule, Cylinder
    f32 half_height = 0.5f;               // Capsule (its straight part's half), Cylinder: along the shape's Y
    // ConvexHull (the points are its vertices) and TriangleMesh: triangles on the CPU. The GPU's Mesh3D keeps none
    // (collider_from_mesh_data builds one from a MeshData3D). TriangleMesh is for static and kinematic bodies.
    std::shared_ptr<const MeshData3D> mesh;
    // Compound: each child places itself with its own offset and rotation.
    std::vector<Collider3D> children;
    // Where the shape sits in the entity's space (the entity's scale applies to it).
    Vec3f offset{};
    Quatf rotation{};
    // Times the entity's world scale (a collider that is not the size of its mesh).
    Vec3f scale{1.0f, 1.0f, 1.0f};
    // A shape made already (a level's mesh, shared by many entities): used as it is, in place of everything above bar
    // offset and rotation. The scale is not applied to it.
    Shape3D shape;
    // Authored recipe; binding is runtime-only and already scaled at bind time.
    ComponentAssetRef asset;
    std::shared_ptr<const CookedCollider3D> asset_binding;
};

// The same cooker used by the bridge; no world or renderer required.
Shape3D cook_collider3d(const Collider3D& collider, Vec3f entity_scale = {1, 1, 1});
// Explicit binding/validation; use before sync_bodies, or rebuild changed live
// bodies afterwards. Failures preserve last good bindings. No per-frame I/O.
Status3D resolve_physics3d_assets(EcsWorld& world, PhysicsAssets3D& assets, std::span<const EcsId> entities = {});

// An authored hold on an entity with a collider (the physics type's data, HoldDesc3D, as a component): the body is
// grippable by itself, with its own quality; `snap` puts the hand on `anchor` (in the entity's space) whatever was
// aimed at.
struct Hold3D {
    f32 quality = 1.0f;
    f32 drain = 1.0f;
    bool snap = false;
    Vec3f anchor{};
    Vec3f anchor_normal{0.0f, 0.0f, 1.0f};
    bool slide = false;
};

// How an entity moves.
struct RigidBody3D {
    Body3DMotion motion = Body3DMotion::Dynamic;
    f32 mass = 0.0f; // kg when above 0, else density times the collider's volume
    f32 density = 1000.0f;
    f32 friction = 0.2f;
    f32 restitution = 0.0f;
    f32 linear_damping = 0.0f;
    f32 angular_damping = 0.0f;
    f32 gravity_factor = 1.0f;
    u8 layer = layers3d::Auto;
    bool sensor = false;
    bool allow_sleeping = true;
    bool continuous = false;
    // At creation.
    Vec3f linear_velocity{};
    Vec3f angular_velocity{};
};

// The body made for an entity: set by the system, read by game code (apply forces through World3D with it).
struct PhysicsBody3D {
    Body3D body{};
};

// The events of the last step (or advance), on the ECS world as a singleton too.
struct PhysicsContacts3D {
    std::vector<ContactEvent3D> events;
};

// A character controller on an entity (see the rules at the top). `desc` is read when the character is made (position
// and user id come from the entity; `rebuild(entity)` makes it again from the descriptor as it is); `input` is the
// command for the next steps; `state` is the controller as the last step left it.
struct CharacterController3D {
    CharacterDesc3D desc;
    CharacterInput3D input;
    // Written to Transform3D::rotation after each step when `apply_facing` (the game turns the character, not physics).
    // While it hangs it faces the surface it holds (and this is set to that, so that it keeps the way it faced when it
    // lets go).
    Quatf facing{};
    bool apply_facing = true;
    // Grab and climb: the limbs' command (see TraversalInput3D; the move command is `input.move`, up the surface while
    // hanging), sent each step. Written by the system: the limbs and the resource as the last step left them.
    TraversalInput3D traversal;
    TraversalState3D traversal_state;
    // Written by the system.
    CharacterState3D state;
};

// The character made for an entity (set by the system, as PhysicsBody3D is).
struct PhysicsCharacter3D {
    Character3D character{};
};

// The character events of the last step (or advance), on the ECS world as a singleton too (user ids are entity ids).
struct CharacterEvents3D {
    std::vector<CharacterEvent3D> events;
};

// Break events from the last bridge step/advance, published lazily on first use.
struct ConstraintEvents3D {
    std::vector<ConstraintEvent3D> events;
};

// Maps a character's state to an Animator3D on the same entity each step (set it up with `locomotion_animator`, or
// make your own machine that reads the same parameters): `speed` the ground speed in m/s, `airborne` true when not on
// the ground (a jump, a slide, a fall of 0.05 s or more), `crouching`, `vertical` the speed up. The foot placer
// constraint `feet` (an IKKind3D::FootPlacer) is given the physics world as its ground, ignoring the character's own
// capsule, and its weight is 1 on the ground and 0 in the air (it fades by the constraint's own fade_seconds). Names
// that are empty are not set.
struct CharacterAnimationLink3D {
    std::string speed = "speed";
    std::string airborne = "airborne";
    std::string crouching = "crouching";
    std::string vertical = "vertical";
    std::string hanging = "hanging";
    std::string feet = "feet";
    // Grab and climb: the IK constraints (two-bone, hand joints as their end) that put each limb's hand on its grip, by
    // limb number (limb 0 first); none: the hands are not driven. While a limb reaches the constraint's weight goes to
    // 1 and its target is the anchor, with its rotation from the surface when `align_hands`; free or let go, the weight
    // goes to 0. The constraints' own `fade_seconds` make the hand come and go smoothly.
    std::vector<std::string> hands;
    bool align_hands = true;
    // The target is this far off the surface, out along its normal (the hand's own thickness: a ball of 5 cm).
    f32 hand_clearance = 0.0f;
    // Turns the hand joint's own axes to the hold: the rotation that takes the rig's rest hand to "palm into the
    // surface, fingers up it" (model +Z into the surface, +Y up it, +X to the character's left: what the identity gives
    // for a hand modelled as the biped fixture's ball).
    Quatf hand_offset{};
    // What the foot rays hit: all layers but the character layers and sensors.
    Layer3DMask ground_mask = all_layers3d & ~layer_bit(layers3d::Character) & ~layer_bit(layers3d::Sensor);
    // The ground speed as the character sees it, for a blend of two parameters: the way it faces (below 0 going
    // backwards), and to its right.
    std::string forward = "forward";
    std::string sideways = "sideways";
};

// A ragdoll on a skinned entity (see the rules at the top). `desc` is read when the ragdoll is made; with no bones it
// is made from the model's skeleton at its rest pose by auto_ragdoll_desc with `auto_options`. Commands go through
// WorldPhysicsState3D (start_ragdoll, ragdoll_get_up, ...); `state` is what the last step left.
struct Ragdoll3D {
    RagdollDesc desc;
    AutoRagdollOptions auto_options;
    // Written by the system.
    RagdollState3D state;
};

// The ragdoll made for an entity (set by the system, as PhysicsBody3D is).
struct PhysicsRagdoll3D {
    RagdollHandle3D ragdoll{};
};

// The ragdoll events of the last step (and of calls since), on the ECS world as a singleton too (user ids are entity
// ids).
struct RagdollEvents3D {
    std::vector<RagdollEvent3D> events;
};

// What hand_over_to_ragdoll does: the character's velocity becomes every body's, plus an optional impulse at a bone.
struct RagdollHandOver3D {
    f32 blend_seconds = 0.1f;
    bool inherit_velocity = true;
    i32 impulse_bone = -1;
    Vec3f impulse{};
    Vec3f impulse_point{};
    bool point_given = false;
};

// What recover_from_ragdoll needs: how long the blend back to the clip takes, how far below the pelvis to look for
// ground, the layers that are ground and obstacles, and how much of the capsule's volume may overlap something (a
// hair).
struct RagdollRecover3D {
    f32 get_up_seconds = 0.8f;
    f32 max_ground_distance = 3.0f;
    Layer3DMask mask = all_layers3d & ~layer_bit(layers3d::Character) & ~layer_bit(layers3d::Sensor);
    f32 allowed_penetration = 0.01f;
};

struct RagdollRecoverResult3D {
    bool recovered = false;
    // Refused: no ground was found under the pelvis, or the standing capsule does not fit there.
    bool blocked = false;
    RagdollPlace3D place{};
};

// What one end of a rope is fixed to (the entity form of RopeAnchor3D).
struct RopeAttach3D {
    enum class Kind : u8 {
        Free,   // nothing; where it starts (the first end) is `point` in the rope entity's space
        World,  // a point of the world
        Entity, // a point of another entity's body, in that body's own space (the entity needs a Collider3D)
    };
    Kind kind = Kind::Free;
    Vec3f point{};
    flecs::entity_t entity = 0;

    static RopeAttach3D free(Vec3f offset = {}) { return {Kind::Free, offset, 0}; }
    static RopeAttach3D at(Vec3f world_point) { return {Kind::World, world_point, 0}; }
    static RopeAttach3D on(flecs::entity e, Vec3f offset = {}) { return {Kind::Entity, offset, e.id()}; }
};

// A rope on an entity (the rules are at the top; the fields are RopeDesc3D's). Read when the rope is made
// (`rebuild(entity)` makes it again), except `target_length` and `reel_speed`, which are read each step.
struct Rope3D {
    RopeAttach3D start{};
    RopeAttach3D end{};
    f32 length = 0.0f;
    u32 segments = 0;
    f32 segment_length = 0.25f;
    f32 radius = 0.04f;
    f32 mass_per_metre = 1.0f;
    f32 friction = 0.6f;
    f32 linear_damping = 0.02f;
    f32 angular_damping = 0.6f;
    Vec3f sag_direction{};
    Vec3f hang_direction{};
    u8 layer = layers3d::Dynamic;
    bool collide_world = true;
    bool self_collision = false;
    bool continuous = false;
    u32 velocity_steps = 0;
    u32 position_steps = 0;
    f32 break_tension = 0.0f;

    // Each step: a length at or above 0 is moved toward at `reel_speed` m/s (0: at once). A winch sets these.
    f32 target_length = -1.0f;
    f32 reel_speed = 0.0f;

    // Drawing (collect_ropes): a round tube of `sides` sides along the points, `render_radius` thick (0: the rope's
    // own).
    bool render = false;
    Material3D material{.color = Color::rgb(150, 112, 70), .roughness = 0.9f};
    Color tint = colors::white;
    f32 render_radius = 0.0f;
    u32 sides = 6;

    // Written by the system, as the last step left it.
    RopeState3D state;
    f32 tension_start = 0.0f;
    f32 tension_end = 0.0f;
    std::vector<RopePoint3D> sampled;

    // The polyline: state.segments + 1 joints with the direction at each.
    const std::vector<RopePoint3D>& points() const { return sampled; }
    // The closest point of the polyline to `point`: segment, parameter along it, distance.
    std::optional<RopeClosest3D> closest_point(Vec3f point) const;
    // The force on an anchor along the rope (N, positive when it pulls the anchor toward the rope).
    f32 tension(RopeEnd3D end) const { return end == RopeEnd3D::Start ? tension_start : tension_end; }
};

// The rope made for an entity (set by the system).
struct PhysicsRope3D {
    RopeHandle3D rope{};
};

// The rope events of the last step (a joint broke), on the ECS world as a singleton too (user ids are entity ids).
struct RopeEvents3D {
    std::vector<RopeEvent3D> events;
};

struct PhysicsDebug3DSettings {
    // Debug lines for the 3D view (collect_debug); off draws nothing and costs nothing.
    bool enabled = false;
    DebugDraw3DOptions options{};
    // Draw the contacts of the step as well (persist events must be on in the World3DConfig to see resting contacts).
    bool contacts = true;
    // Draw the grips (anchors, surface normals, the hands' lines, the ledge's top) of characters with traversal on.
    bool grips = true;
};

struct WorldPhysicsState3DConfig {
    // Used only by advance(); step(dt) always performs one authoritative step.
    f32 fixed_dt = 1.0f / 60.0f;
    i32 max_steps = 8;
    PhysicsDebug3DSettings debug;
};

class WorldPhysicsState3D {
public:
    WorldPhysicsState3D(flecs::world& world, World3D& physics, WorldPhysicsState3DConfig config = {});
    WorldPhysicsState3D(EcsWorld& world, World3D& physics, WorldPhysicsState3DConfig config = {})
        : WorldPhysicsState3D(world.raw(), physics, config) {}

    WorldPhysicsState3DConfig& config() { return _config; }
    const WorldPhysicsState3DConfig& config() const { return _config; }

    // Makes and destroys bodies for the entities that gained or lost their components (ascending entity id).
    // step() does it itself first; call it to have the bodies before the first step (to query them).
    void sync_bodies();
    // Reconcile only these entity IDs (including recently destroyed IDs).
    // Keeps unrelated bindings/rebuild requests intact. Empty means no work. A named entity whose body, character,
    // ragdoll or rope was refused before is tried again.
    void sync_entities(std::span<const EcsId> entities);
    // One fixed step of `dt`: sync_bodies, entities to bodies, World3D::step, bodies to entities, events.
    void step(f32 dt);
    // Steps for `frame_seconds` of time at the configured fixed step (carrying the remainder); returns the steps
    // taken. Pass alpha() to SceneFrame3D::collect() for read-only presentation.
    i32 advance(f32 frame_seconds);
    f32 alpha() const { return _config.fixed_dt > 0.0f ? _accumulator / _config.fixed_dt : 0.0f; }
    // Legacy: writes presentation poses into gameplay Transform3D components.
    // Prefer SceneSession3D::render(alpha), SceneFrame3D::collect(..., alpha), or
    // render_transform(entity, alpha), which leave authoritative transforms intact.
    [[deprecated("use read-only presentation through SceneSession3D, SceneFrame3D or render_transform")]]
    void interpolate(f32 alpha);
    // Read-only fixed-step presentation for a body/character or its descendants.
    // Does not write ECS transforms, physics poses or interpolation history.
    std::optional<Mat4f> render_transform(flecs::entity entity, f32 alpha) const;
    // Build one read-only presentation snapshot for this collection. Only moving
    // bodies/characters and their descendants enter the transform cache.
    void prepare_presentation(f32 alpha);
    // Also needed at alpha 1: hands follow the drawn rope polyline.
    void prepare_hand_presentation(f32 alpha);
    std::optional<Mat4f> presentation_transform(flecs::entity entity) const;
    const PoseOverride3D* presentation_pose(flecs::entity entity) const;
    std::optional<IKTargetPose3D> presentation_ik_target(const IKConstraint3D& constraint) const;
    // Writes the Transform3D of every dynamic and kinematic body, the feet of every character, and the pose override
    // and state of every ragdoll and rope from the world as it is now, awake or asleep, and makes that the pose that
    // interpolate() lerps from. Call it right after World3D::restore_state (a rollback), whose restored bodies the step
    // would not write back while they sleep and whose awake ones would otherwise be interpolated from before the
    // rollback. It moves nothing in the world and does not touch the fixed-step accumulator (alpha() is the caller's).
    void resync_from_world();

    // Destroys the entity's body and makes it again at the next sync from the components as they are now (a refused one
    // is tried again then).
    void rebuild(flecs::entity entity);

    struct BodyEdit {
        flecs::entity target, source; // source may belong to an isolated staging ECS world
        bool keep_pose = true, keep_linear_velocity = true, keep_angular_velocity = true;
    };
    // Prepare ALL replacements while old bodies remain alive. On refusal the
    // commit callback is not run and old handles remain valid. On success call
    // the non-throwing component commit, then exchange bodies. Needs spare body
    // capacity; constrained bodies and characters/ragdolls/ropes are refused.
    Status3D replace_bodies(std::span<const BodyEdit> edits, const std::function<void()>& commit);

    // The contact events of the last step() (all the steps of one advance()), in the world's order, with the
    // entity ids in user_a and user_b.
    std::span<const ContactEvent3D> events() const { return _events; }
    std::span<const ConstraintEvent3D> constraint_events() const { return _constraint_events; }
    // The character events of the same steps (entity ids in `user_id` and `body_user_id`).
    std::span<const CharacterEvent3D> character_events() const { return _character_events; }
    // The character made for an entity (invalid when it has none yet).
    Character3D character_of(flecs::entity entity) const;
    // Entities that have a character now, in ascending id order.
    std::size_t character_count() const { return _characters.size(); }
    // The limbs and resource of an entity's character as the last step left them (a default state for none).
    TraversalState3D traversal_of(flecs::entity entity) const;
    // --- ragdolls (the entity needs Ragdoll3D, a SkinnedMeshRenderer3D with a model and Transform3D; these return
    // false for an entity that has no ragdoll yet: step() or sync_bodies() makes it)
    RagdollHandle3D ragdoll_of(flecs::entity entity) const;
    bool start_ragdoll(flecs::entity entity, const RagdollStart3D& start = {});
    bool blend_ragdoll(flecs::entity entity, f32 alpha, f32 seconds);
    bool ragdoll_get_up(flecs::entity entity, f32 seconds);
    bool animate_ragdoll(flecs::entity entity);
    // The bone of the joint called `joint_name` and the bones below it get `weight`, the others 0: a partial ragdoll.
    bool set_ragdoll_subtree(flecs::entity entity, std::string_view joint_name, f32 weight = 1.0f);
    // From controller to ragdoll: the character's capsule is disabled (it collides with nothing and follows the
    // pelvis's ground point each step, so that the entity's Transform3D does too), the bodies take its velocity and the
    // ragdoll starts.
    bool hand_over_to_ragdoll(flecs::entity entity, const RagdollHandOver3D& options = {});
    // Back: finds the ground under the pelvis and checks that the standing capsule fits there. When it does, the
    // character is enabled there facing the way the pelvis says (`facing` is set), the ragdoll blends back to the clip
    // and the result is `recovered`. When it does not, nothing changes, a Blocked event is made and the result is
    // `blocked`.
    RagdollRecoverResult3D recover_from_ragdoll(flecs::entity entity, const RagdollRecover3D& options = {});
    // The ragdoll events of the last step and of the calls since (entity ids in `user_id`).
    std::span<const RagdollEvent3D> ragdoll_events() const { return _ragdoll_events; }

    // --- ropes
    RopeHandle3D rope_of(flecs::entity entity) const;
    // Draws every rope with `render` set as a tube of its own material (one mesh a material, remade each call and kept
    // until the next, so that the GPU is done with it). Call it with the frame's scene after step() or advance().
    void collect_ropes(Renderer3D& renderer, Scene3D& scene, f32 alpha = 1);
    std::span<const RopeEvent3D> rope_events() const { return _rope_events; }

    // The entity a user id of an event is (invalid when it is gone).
    flecs::entity entity_of(u64 user_id) const;
    // Verify the live native body belongs to the current binding, not merely a
    // matching user id. Includes rigid bodies, characters, ragdolls and ropes.
    flecs::entity entity_of_body(Body3D body) const;
    // The body of an entity (invalid when it has none yet).
    Body3D body_of(flecs::entity entity) const;
    // Place a bound rigid body in world space without sweeping; clear velocity
    // and start its presentation segment at the destination (also kinematic).
    Status3D teleport(flecs::entity entity, Vec3f position, Quatf rotation);
    // Through a portal (PortalTravel3D, kin/scene/planar_views3d.hpp): the entity's character or dynamic body at once
    // at `position` (its feet, or its body's origin, in the world), turned by `turn` with everything that has a way:
    // its rotation, a character's facing, its velocities (it goes on as fast, the way the portal sends it). No
    // interpolation from where it was. Failed for an entity with neither.
    Status3D carry(flecs::entity entity, Vec3f position, Quatf turn);

    // Draws the world's debug lines (the shapes, constraints, contacts) into `scene` as a wireframe, if
    // config().debug.enabled. Add your own with debug() first (rays, sweeps) and they are drawn too.
    DebugDraw3D& debug() { return _debug; }
    void collect_debug(Renderer3D& renderer, Scene3D& scene);

    World3D& physics() { return _physics; }
    const World3D& physics() const { return _physics; }
    // Entities that have a body now, in ascending id order.
    std::size_t body_count() const { return _bound.size(); }

private:
    bool replace_bodies_impl(std::span<const BodyEdit> edits, const std::function<void()>& commit, std::string* error);
    bool sync_selected(EcsId id) const;
    bool _selective_sync = false;
    std::span<const EcsId> _sync_entities;
    struct Bound {
        flecs::entity_t entity = 0;
        Body3D body{};
        Body3DMotion motion = Body3DMotion::Static;
        // Owned components stay valid until the structure-only query changes. Borrowed sources can move independently.
        const Transform3D* local = nullptr;
        const RigidBody3D* rigid = nullptr;
        bool inherited_rigid = false;
        // The entity's Transform3D as this system last wrote it (dynamic) or the world pose last sent (kinematic,
        // static).
        Vec3f last_position{}, presentation_position{};
        Quatf last_rotation{}, presentation_rotation{};
        // The body's pose after the last step and before it (interpolation), in the world.
        Vec3f position{}, previous_position{};
        Quatf rotation{}, previous_rotation{};
        Vec3f scale{1.0f, 1.0f, 1.0f}; // the world scale at creation
        bool rebuild = false;
        // A static or kinematic body whose entity has no parent: the entity's own Transform3D that the pose above was
        // made from. A step that finds it the same makes no matrix and decomposes nothing (a level has thousands of
        // colliders that never move). Cleared when the bound set is read again (an entity that gains a parent has
        // changed archetype).
        bool stamped = false;
        Vec3f stamp_position{};
        Quatf stamp_rotation{};
        Vec3f stamp_scale{1.0f, 1.0f, 1.0f};
        // What step() has found out about the entity since the bound set was last read (-1: not asked): whether it has
        // a parent, and whether it owns its Transform3D (it can only change with the archetype).
        i8 parented = -1;
        i8 owns_transform = -1;
    };

    void create_body(flecs::entity entity, Bound& out, u64 user_id = 0);
    // `in_step`: called by step() just after the sync, so what is known of the entity (its parent, its owning its
    // transform) is up to date.
    void write_back(Bound& b, Vec3f position, Quatf rotation, bool in_step = false);

    // What the world refused, with a hash of the components it was refused for: asked again only when the hash changes
    // (or the world was short of room and has more now, or the entity is named by sync_entities, rebuilt, or lost the
    // components).
    enum class Made : u8 { Body, Character, Ragdoll, Rope };
    struct Refused {
        flecs::entity_t entity = 0;
        Made what = Made::Body;
        u64 stamp = 0;
        i64 spare = -1; // spare body slots at the time when few (the refusal may be for room); -1: room was no matter
    };
    std::vector<Refused> _refused; // ascending (entity, what)
    // The first entry not before (entity, what): the one for it when its key matches.
    std::vector<Refused>::iterator find_refused(flecs::entity_t entity, Made what);
    i64 spare_bodies() const;
    // Whether the same refusal stands: nothing changed since, so the world is not asked again.
    bool refused_before(flecs::entity_t entity, Made what, u64 stamp);
    void refuse(flecs::entity_t entity, Made what, u64 stamp);
    void forgive(flecs::entity_t entity, Made what);
    // Drops the refusals of entities no longer wanted (components gone) so that a return is tried afresh.
    void prune_refused(Made what, const std::vector<flecs::entity>& wanted);

    struct GripSample {
        Body3D body{};
        EcsId entity = 0;
        Vec3f position{}, local_point{}, local_normal{};
        Quatf rotation{}, local_rotation{};
        RopeHandle3D rope{};
        f32 along = 0;
        u32 segments = 0;
    };
    struct HandHistory {
        std::string constraint;
        GripSample previous, current;
        IKTargetPose3D target;
        Quatf offset{};
        f32 clearance = 0;
        bool active = false, align = false;
    };
    struct BoundCharacter {
        flecs::entity_t entity = 0;
        Character3D character{};
        // The Transform3D position as this system last wrote it (a change by game code is a teleport).
        Vec3f last_position{};
        // The feet after the last step and before it (interpolation).
        Vec3f position{}, previous_position{};
        Quatf rotation{}, previous_rotation{}, last_rotation{}, simulation_rotation{};
        Vec3f scale{1.0f, 1.0f, 1.0f};
        std::vector<HandHistory> hands; // allocated only for traversal-linked animators
        bool rebuild = false;
    };
    void sync_characters();
    void characters_to_world(f32 dt);
    void characters_from_world();
    void write_character(BoundCharacter& c, Vec3f feet);
    void sample_hands(BoundCharacter& c, const TraversalState3D& traversal, const CharacterAnimationLink3D& link,
                      const Animator3D& animator);

    struct BoundRagdoll {
        flecs::entity_t entity = 0;
        RagdollHandle3D ragdoll{};
        // The joint of each desc bone, the skeleton's joint count, and the bodies' poses of the last two steps.
        std::vector<i32> joint;
        u32 joints = 0;
        std::vector<RagdollBonePose3D> previous, current;
        bool handed_over = false;
        bool rebuild = false;
    };
    void sync_ragdolls();
    void ragdolls_to_world();
    void ragdolls_from_world();
    void write_pose_override(BoundRagdoll& r, f32 alpha);
    void fill_pose_override(const BoundRagdoll& r, f32 alpha, PoseOverride3D& out) const;
    BoundRagdoll* bound_ragdoll(flecs::entity entity);
    const BoundRagdoll* bound_ragdoll(flecs::entity entity) const;

    struct BoundRope {
        flecs::entity_t entity = 0;
        RopeHandle3D rope{};
        std::vector<RopePoint3D> previous;
        bool sampled = false;
        f32 applied_target = -1.0f;
        f32 applied_speed = 0.0f;
        bool rebuild = false;
    };
    void sync_ropes();
    void ropes_to_world();
    void ropes_from_world();

    // Which entities have a body, character, ragdoll or rope is read again only when it can have changed: a sync after
    // the entities that match a query came, went or moved between tables (`changed()` of the cached query, which looks
    // at the structure and not at component values), after `rebuild`, with a refusal of that kind to be asked again, or
    // with a body the world lost or whose motion changed. Anything else is a frame in which no entity gained or lost a
    // component: nothing to sort or merge.
    bool bodies_stand();
    bool characters_stand();
    bool ragdolls_stand();
    bool ropes_stand();
    void reconcile_bodies();
    bool has_refused(Made what) const;
    bool changed_refusal(Made what) const;

    flecs::world _ecs;
    World3D& _physics;
    WorldPhysicsState3DConfig _config;
    flecs::query<> _query;           // Transform3D and Collider3D, structure only
    flecs::query<> _character_query; // Transform3D and CharacterController3D
    flecs::query<const Transform3D, const SkinnedMeshRenderer3D, const Ragdoll3D>
        _ragdoll_query;                 // read only to see that there is none
    flecs::query<> _rope_query;         // Rope3D
    std::vector<flecs::entity> _wanted; // the sync passes' gather, kept for its room
    bool _force_sync = true;            // the next sync reads every kind again (a new system, rebuild())
    bool _body_components_dirty = true;
    bool _ropes_waiting = false;             // a rope is waiting for the body of an entity it is fixed to
    std::vector<Bound> _bound;               // ascending entity id
    std::vector<BoundCharacter> _characters; // ascending entity id
    std::vector<ContactEvent3D> _events;
    std::vector<ConstraintEvent3D> _constraint_events, _advance_constraint_events;
    std::vector<CharacterEvent3D> _character_events;
    std::vector<ContactEvent3D> _advance_events;
    std::vector<CharacterEvent3D> _advance_character_events;
    std::vector<BoundRagdoll> _ragdolls; // ascending entity id
    std::vector<BoundRope> _ropes;       // ascending entity id
    std::vector<RagdollEvent3D> _ragdoll_events;
    std::vector<RopeEvent3D> _rope_events;
    std::vector<RagdollEvent3D> _native_ragdoll_events;
    std::vector<RopeEvent3D> _native_rope_events;
    std::vector<std::pair<EcsId, Mat4f>> _presentation_roots, _presentation_transforms;
    std::vector<std::pair<EcsId, PoseOverride3D>> _presentation_poses;
    std::vector<std::pair<const IKConstraint3D*, IKTargetPose3D>> _presentation_hands;
    std::vector<RopePoint3D> _rope_render_points;
    std::vector<Mesh3D> _rope_meshes; // the tubes of the last collect_ropes
    std::vector<Mat4f> _pose_scratch;
    Pose3D _rest_scratch; // a skeleton's rest pose for a ragdoll with no clip to follow, reused
    f32 _accumulator = 0.0f;
    DebugDraw3D _debug;
    Mesh3D _debug_mesh; // the lines of the last collect_debug, kept so the GPU is done with them before they go
};

// An Animator3D for a character: a machine with `ground` (a 1D blend over `speed`: `idle` at 0, `walk` at walk_speed,
// `run` at run_speed) and `air` (the clip `fall`), changing on `airborne`. The clips are looked up by name when it
// plays; a name that is empty or missing is left out of the blend. Pair it with CharacterAnimationLink3D (same names).
struct LocomotionClips3D {
    std::string idle = "idle";
    std::string walk = "walk";
    std::string run = "run";
    std::string fall = "fall";
    // Grab and climb: a clip for hanging by the hands (empty: the machine has no hanging state and the `fall` clip
    // plays in the air); the machine goes to it while the parameter is true.
    std::string hang = "";
    f32 walk_speed = 1.6f; // the speed (m/s) at which the walk clip is right for the feet
    f32 run_speed = 4.2f;
    f32 fade_seconds = 0.15f;
    std::string speed_param = "speed";
    std::string airborne_param = "airborne";
    std::string hanging_param = "hanging";
    // Instead of at walk_speed and run_speed, each clip is at the speed of its own steps (AnimClip3D::gait), and they
    // keep pace with the character, so that its feet do not slide (Animator3D::BlendSpace::match_speed).
    bool match_speed = false;
};
Animator3D locomotion_animator(const LocomotionClips3D& clips = {});

// Drives `animator` from the state as the component's system does (see CharacterAnimationLink3D); for entities that are
// not driven by the system (a replay, a puppet). `world` is where the foot rays go (`state.body` is ignored), `facing`
// the character's rotation in the world.
void drive_character_animator(Animator3D& animator, const CharacterState3D& state, const World3D& world,
                              const CharacterAnimationLink3D& link = {}, Quatf facing = {});
// The hands of the same: each limb in `link.hands` puts its constraint's target on the grip, in the world, with the
// weight of its phase. `up` and `facing` give a ceiling's frame. Called by drive_character_animator's system after it.
void drive_traversal_animator(Animator3D& animator, const TraversalState3D& traversal,
                              const CharacterAnimationLink3D& link, Vec3f up);

// A ground query for foot placement (kin/render3d/ik3d.hpp) over a World3D: the first surface along the segment, in the
// world's space, by raycast. `ignore` is the character's own body. The world must outlive the query.
GroundQuery3D ground_query_from_world(const World3D& world, Layer3DMask mask = all_layers3d, Body3D ignore = {});

// Colliders from what a mesh entity has. The GPU mesh keeps no triangles, so from the entity alone only its bounds are
// known: a box about them (offset to their centre). With the mesh's MeshData3D, a hull or the triangles.
std::optional<Collider3D> collider_from_mesh(flecs::entity entity);
Collider3D collider_from_bounds(const Bounds3D& bounds);
Collider3D collider_hull_from_mesh_data(std::shared_ptr<const MeshData3D> mesh);
Collider3D collider_triangles_from_mesh_data(std::shared_ptr<const MeshData3D> mesh);

// Debug lines drawn as a wireframe (an unlit, depth tested line mesh, one draw): makes a mesh of them with
// `renderer`, which the caller keeps until the frame is drawn (WorldPhysicsState3D keeps its own). An empty list draws
// nothing and returns an invalid mesh. Each line is a sliver triangle of the wireframe material, its ends moved a hair
// toward the eye (same pixel, nearer) so it wins against the face it edges.
Mesh3D draw_debug_lines(Renderer3D& renderer, Scene3D& scene, std::span<const DebugLine3D> lines);

} // namespace kin
