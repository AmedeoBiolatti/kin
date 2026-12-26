#pragma once

// Inverse kinematics for kin's experimental 3D (docs/3d_plan.md, P1b): solvers that bend a posed skeleton so that a
// hand reaches a hold, a foot stands on the ground, a head looks at something. Plain data and maths on the CPU, no GPU.
//
// Every solver takes the skeleton, the LOCAL pose (what the clips produced) and the joints' MODEL-SPACE world matrices
// of that pose (compute_world_matrices: the entity's own transform is not in them), changes the pose's local rotations
// (and, for a stretch or a pelvis, local translations) and keeps `world` in step, recomputing only the joints below the
// ones it moved. So solvers chain: each sees what the one before it did, and the matrices the shader wants are one
// multiplication a joint away (world_to_joint_matrices). Targets are points of the model's space; the ECS hook
// (Animator3D::ik, kin/ecs/render3d.hpp) converts world-space targets with the entity's matrix.
//
//     kin::Pose3D pose = player.pose();
//     std::vector<kin::Mat4f> world;
//     kin::compute_world_matrices(skeleton, pose, world);
//     kin::TwoBoneOptions3D arm;
//     arm.pole_mode = kin::PoleMode3D::Direction;
//     arm.pole = {0, 0, -1};                                  // the elbow points back
//     kin::solve_two_bone(skeleton, pose, world, {shoulder, elbow, hand}, hold_position, arm);
//     kin::world_to_joint_matrices(skeleton, world, matrices); // for draw_skinned
//
// Nothing here is a hidden state: the pose is the input, so solving it again gives the same pose (idempotence), and a
// weight of zero returns it bit for bit. The two stateful helpers (look-at smoothing, foot placement's pelvis) take a
// state object that the caller keeps between frames.

#include <array>
#include <functional>
#include <kin/core/math3d.hpp>
#include <kin/core/types.hpp>
#include <kin/render3d/animation3d.hpp>
#include <kin/render3d/skeleton3d.hpp>
#include <optional>
#include <span>
#include <vector>

namespace kin {

// --- matrices kept in step with the pose
// ------------------------------------------------------------------------------

// Recomputes the world matrix of `joint` and of every joint below it from `pose` (a parent before its children), after
// a local TRS of `joint` or of one of its ancestors changed. `world` holds joint_count() matrices.
void update_world_below(const Skeleton3D& skeleton, const Pose3D& pose, std::span<Mat4f> world, i32 joint);

// The matrices the vertex shader applies, from the world matrices: world * inverse bind, a joint at a time (what
// compute_joint_matrices makes, without walking the hierarchy again). `out` may be `world` itself.
void world_to_joint_matrices(const Skeleton3D& skeleton, std::span<const Mat4f> world, std::span<Mat4f> out);

// The rotation of a matrix's linear part, with scale and shear taken out (Gram-Schmidt on its columns: exact for R *
// S).
Quatf rotation_of(const Mat4f& m);

// The shortest rotation that turns the direction `from` onto `to` (any lengths but zero). Exactly opposite directions
// give a half turn about some axis perpendicular to `from` (chosen the same way each time).
Quatf rotation_between(Vec3f from, Vec3f to);

// --- two bones: an arm to a hold, a leg to the ground ----------------------------------------------------------------

// Three joints of one chain: `root` (shoulder, hip), `mid` (elbow, knee) and `end` (hand, foot). `mid` is below `root`
// and `end` below `mid`; joints between them (twist joints) are carried along and keep their local pose.
struct TwoBoneChain3D {
    i32 root = -1;
    i32 mid = -1;
    i32 end = -1;
};

enum class PoleMode3D : u8 {
    None,      // keep the side the elbow is on in the pose it is given
    Position,  // a point of the model's space the elbow points to (seen from the root)
    Direction, // a direction in the model's space the elbow points along
};

struct TwoBoneOptions3D {
    // 0 leaves the pose as it is, bit for bit; 1 reaches; between, the rotations are blended (a hand half way).
    f32 weight = 1.0f;
    PoleMode3D pole_mode = PoleMode3D::None;
    Vec3f pole{};
    // How much longer than itself the chain may get to reach: 1 never stretches; 1.2 up to 20% (a soft clamp: the
    // stretch eases in as the target passes the full reach, and tends to the limit and never beyond).
    f32 max_stretch = 1.0f;
    // The least the mid joint stays bent from a straight chain, in degrees: a knee that never locks. A target past that
    // reach is reached as nearly as the chain can (the end on the line to the target).
    f32 min_bend_degrees = 0.0f;
    // Also turn the end joint (a hand to a hold's surface, a foot to a slope): its model-space orientation, blended in
    // by `rotation_weight` on top of `weight`.
    bool match_rotation = false;
    Quatf end_rotation{};
    f32 rotation_weight = 1.0f;

    // --- joint limits of the mid joint and the twist of the root (all off by default: the pose is then what it always
    // was).
    //
    // The most the mid joint bends from a straight chain, in degrees (a knee that folds to 150 and no further; 180: no
    // limit). A target nearer than the chain can then fold to is aimed at through the point its own axis adds to it, as
    // with unequal bones (a hole round the root), so the end stands at the chord of the fold, toward the target, and
    // the pose is continuous in the target. `reached` is false there.
    f32 max_bend_degrees = 180.0f;
    // The mid joint is a hinge about `hinge_axis` (in ITS OWN local space: a knee's X): it only bends one way about it,
    // the positive way (the rotation of the upper bone's direction onto the lower's, about the axis). A pose that is
    // straight, or bent the wrong way by a clip, takes its plane from the hinge, so that a knee is never driven
    // backwards by a pole behind it: the root turns to carry the hinge round to the pole instead (see
    // `max_twist_degrees`).
    bool hinge = false;
    Vec3f hinge_axis{1.0f, 0.0f, 0.0f};
    // The most the root joint turns about its own bone from what the clips did (the swing-twist decomposition of the
    // root's turn about the bone's axis), in degrees; 180: no limit. Past it the elbow's side falls short of the pole's
    // (the end still reaches the target), and eases back toward the clips' side as the pole goes round behind, so that
    // nothing flips. Needs a plane to measure from: a `hinge`, or a pose that is bent (with a pose that is nearly
    // straight and no hinge the limit fades with how bent it is).
    f32 max_twist_degrees = 180.0f;
    // With a TwoBoneState3D (and a dt): the elbow's side swings toward the pole's at no more than this many degrees a
    // second (0: at once). This is the one treatment that makes the side continuous in TIME where a pole passes through
    // the target's axis (see TwoBoneState3D).
    f32 bend_swing_degrees_per_second = 0.0f;
};

// What to keep between frames for `bend_swing_degrees_per_second`: the side the elbow was on, as a direction in the
// space of the root joint's parent. The caller keeps it; the first call (valid false) starts from the side the solver
// wants.
struct TwoBoneState3D {
    Vec3f bend{};
    f32 sense =
        1.0f; // which way round the target's axis the last swing went (used when the two sides are exactly opposite)
    bool valid = false;
};

struct TwoBoneResult3D {
    bool solved = false;     // false: nothing was done (weight 0, a bad chain, a zero-length bone)
    bool reached = false;    // the end joint is at the target (to rounding) at weight 1
    f32 stretch = 1.0f;      // the factor the bones were lengthened by
    f32 bend_degrees = 0.0f; // how far the mid joint is bent from straight in the solution
};

// Rotates the root and mid joints (local rotations; the pose's local translations and scales are kept, bar a stretch)
// so that the end joint reaches `target`, or stands as near as the chain can on the line to it. Solved in the space of
// the root joint's parent, so a scaled or turned model, or a non-uniform scale above the chain, is exact. Degenerate
// input (target at the root, on the chain's axis, a pole on the axis, a straight chain) falls back to the bend plane of
// the pose given and varies continuously with the target. The side a straight chain with no pole bends to is the rest
// pose's bend (what the rig's author built), else the hinge's, else -Y of the root's parent.
//
// A non-uniform scale on the root joint itself (or on a joint between the root and the mid joint) makes the forearm's
// drawn length depend on how it is turned, which no rotation of rigid bones can follow: the solve is repeated from its
// own result (at most 8 times) until the end is on its goal, which it is to 1e-5 of the reach for scales within a
// factor of about 2. `state` and `dt` are for `bend_swing_degrees_per_second`; both may be left out.
TwoBoneResult3D solve_two_bone(const Skeleton3D& skeleton, Pose3D& pose, std::span<Mat4f> world,
                               const TwoBoneChain3D& chain, Vec3f target, const TwoBoneOptions3D& options = {},
                               TwoBoneState3D* state = nullptr, f32 dt = 0.0f);

// --- look at: a head, or a spine to a neck to a head
// ------------------------------------------------------------------

// One joint of a look-at chain, root to tip. The joints' `weight`s say how the turn is shared (a spine 0.2, a neck 0.3,
// a head 0.5: normalised here). The limits are on the turn this joint contributes, seen from the aimer: its yaw (about
// its up axis), pitch up and pitch down, in degrees; the default is no limit.
struct LookAtJoint3D {
    i32 joint = -1;
    f32 weight = 1.0f;
    f32 max_yaw_degrees = 180.0f;
    f32 max_pitch_up_degrees = 180.0f;
    f32 max_pitch_down_degrees = 180.0f;
};

struct LookAtOptions3D {
    // In the last joint's local space: the axis that is to point at the target (a glTF character faces +Z), the axis
    // that is up for the yaw and pitch limits, and the point of the head the sight goes from (the eyes).
    Vec3f aim_axis{0.0f, 0.0f, 1.0f};
    Vec3f up_axis{0.0f, 1.0f, 0.0f};
    Vec3f eye_offset{};
    f32 weight = 1.0f; // 0: untouched bit for bit; the turn is scaled by it
    // The goal direction is followed, not jumped to: an exponential approach with this time constant (0: at once) and
    // at most this speed in degrees a second (0: any). Needs a LookAtState3D and a dt.
    f32 smooth_seconds = 0.0f;
    f32 max_speed_degrees = 0.0f;
    // A target further round than a joint's limit pulls the head back toward forward over this many degrees instead of
    // holding it at the limit, so that a target passing behind the head does not make it flip sides.
    f32 release_degrees = 30.0f;
};

// What to keep between frames: the smoothed direction the head is following, in the space the target is given in.
struct LookAtState3D {
    Vec3f direction{};
    bool valid = false;
};

struct LookAtResult3D {
    bool solved = false;
    f32 goal_degrees = 0.0f;    // how far the aim had to turn to face the (smoothed) target
    f32 applied_degrees = 0.0f; // how far it did turn, after limits and weight
};

// Turns the chain so that the last joint's `aim_axis` points at `target` (its `eye_offset` seen from there), the turn
// shared by the weights, limited per joint, scaled by the weight and smoothed by `state` over `dt`. The shortest turn
// is used, so nothing twists. `state` may be null (no smoothing).
LookAtResult3D solve_look_at(const Skeleton3D& skeleton, Pose3D& pose, std::span<Mat4f> world,
                             std::span<const LookAtJoint3D> chain, Vec3f target, const LookAtOptions3D& options = {},
                             LookAtState3D* state = nullptr, f32 dt = 0.0f);

// --- FABRIK: tails, spines, a rope held by a hand
// ---------------------------------------------------------------------

struct FabrikOptions3D {
    f32 weight = 1.0f;
    u32 max_iterations = 16;
    f32 tolerance = 1e-4f; // in the model's units: the tip is this near the target
    bool fix_root = true;  // the first joint stays where it is; false lets the chain's start follow the target
    // A pole: the solved chain is turned about the line from its first joint to its tip (which moves neither end nor
    // any length) so that the chain's bulge points toward it, as a two-bone's elbow does. A straight chain has no bulge
    // and a pole on the line says nothing: both fade out smoothly. Direction: a model-space direction; Position: a
    // point of the model's space seen from the first joint.
    PoleMode3D pole_mode = PoleMode3D::None;
    Vec3f pole{};
};

struct FabrikResult3D {
    bool solved = false;
    bool reached = false;
    u32 iterations = 0;
    f32 error = 0.0f; // the tip's distance from the target
};

// Forward-and-backward reaching IK for any number of joints. `chain` lists joints root to tip, each below the one
// before it; bone lengths are those of the pose and are kept. Each joint but the last is turned (the shortest turn)
// onto the new direction of its bone; the tip keeps its local rotation.
FabrikResult3D solve_chain_fabrik(const Skeleton3D& skeleton, Pose3D& pose, std::span<Mat4f> world,
                                  std::span<const i32> chain, Vec3f target, const FabrikOptions3D& options = {});

// --- foot placement
// ---------------------------------------------------------------------------------------------------

struct GroundHit3D {
    Vec3f position{};
    Vec3f normal{0.0f, 1.0f, 0.0f};
    Vec3f velocity{}; // of the ground there, as its last step went: a lift, a train
};
// Where the ground is along the segment from `from` to `to` (the first hit), in whatever space the planner works in.
// P2's physics raycast is one of these.
using GroundQuery3D = std::function<std::optional<GroundHit3D>(Vec3f from, Vec3f to)>;

struct FootLeg3D {
    TwoBoneChain3D leg;     // hip, knee, ankle
    f32 foot_height = 0.1f; // how far the ankle is above the sole of the foot
    // The toe (the ball of the foot: a child of the ankle), or -1. With it, a second ground query is made for the leg,
    // from the animated toe, and the toe turns to that ground's normal (see
    // FootPlacementOptions3D::toe_max_tilt_degrees).
    i32 toe = -1;
    f32 toe_height = 0.03f; // how far the toe joint (the ball) is above the sole
    // What the foot does next by its clips (AnimationPlayer3D::foot_step). With it, one in the air is taken over what
    // is on its way to the ground where it comes down. Without it, it keeps its height over the ground under it.
    std::optional<FootStep3D> step{};
};

struct FootPlacementOptions3D {
    Vec3f up{0.0f, 1.0f, 0.0f};
    // The height (along `up`) of the floor the clips were made for; a hit above it lifts the foot by the difference.
    f32 ground_level = 0.0f;
    // The ground is looked for from `ray_up` above the ankle of a foot on the clips' floor to `ray_down` below that
    // floor (further down where it comes down ahead). What rises higher at once is a wall: a foot comes down before it.
    f32 ray_up = 0.5f;
    f32 ray_down = 0.6f;
    // How far the pelvis may go down and up. It goes along the middle of the ground that the feet stand on, come from
    // and are off to, no higher than the legs reach down from.
    f32 max_pelvis_drop = 0.5f;
    f32 max_pelvis_raise = 0.3f;
    // The slope the foot follows is clamped to this many degrees from `up`, and not followed at all by a foot in the
    // air (more than `tilt_blend_height` of sole above the ground), easing between.
    f32 max_tilt_degrees = 30.0f;
    f32 tilt_blend_height = 0.15f;
    // The pelvis and the feet go along with ground that rises or falls evenly; what it jumps by is eased with this time
    // constant (but no foot is in the ground meanwhile). 0: no smoothing.
    f32 smooth_seconds = 0.1f;

    // --- toes (a FootLeg3D with a toe joint; off with none)
    // The toe turns to the normal of the ground under it (clamped to the same slope as the foot's, then to this many
    // degrees from its animated turn), only while the foot is on the ground, easing out over `tilt_blend_height` as the
    // foot's tilt does. The heel comes up around it by as much, and by no more than 35, where a leg would not reach the
    // foot of a body that goes; one that stands keeps its heels down.
    f32 toe_max_tilt_degrees = 40.0f;

    // --- foot locking (needs a FootPlacementState3D). A foot that is put down is held there, in the world (the
    // caller's `model_to_world`), until its clips lift it; it is back in their place by the time it comes down again.
    // Off: a foot on the ground is where its clips have it, and slides when they do. A body that starts, stops or turns
    // leaves its feet behind: one further than `lock_release_distance` (metres) or `lock_release_degrees` from where
    // its clips have it takes a step of its own to there, one foot at a time.
    bool lock_feet = true;
    f32 lock_release_distance = 0.15f;
    f32 lock_release_degrees = 40.0f;
    f32 step_seconds = 0.25f;
    f32 step_height = 0.07f;
    // For a leg whose clips do not tell its steps (FootLeg3D::step): its foot is down within `lock_height` of the
    // ground and up past `lock_release_height`, and is back in its clips' place after `lock_replant_seconds`.
    f32 lock_height = 0.02f;
    f32 lock_release_height = 0.06f;
    f32 lock_replant_seconds = 0.15f;
};

// Kept between frames; the first call (valid false) starts from the plan itself. Points and directions are in the space
// `model_to_world` leads to, heights in the model's.
struct FootPlacementState3D {
    f32 pelvis_offset = 0.0f;
    bool valid = false;
    // A height that goes along with one that changes evenly: that one as it was last, its pace, and how far off it is.
    struct Height {
        f32 last = 0.0f, pace = 0.0f, off = 0.0f;
    };
    struct Foot {
        // On the ground, lifted by its clips, or on a step of its own (FootPlacementOptions3D::lock_feet).
        enum class Is : u8 { New, Planted, Lifted, Stepping } is = Is::New;
        Vec3f at{};       // the ground under its ball
        Vec3f velocity{}; // of the ground that it stands on, or left
        f32 spin = 0.0f;  // how fast that turns about up, in radians a second
        Vec3f normal{0.0f, 1.0f, 0.0f};
        Quatf turn{};     // the ankle's, as it was put down
        f32 since = 0.0f; // it was put down
        f32 goes = 0.0f;  // how much the body went on over it, of late: 1 from half a metre a second
        // How far it is from where its clips have it, along the ground and turned about up in radians; and the part of
        // that which has it on a stair rather than over the edge.
        Vec3f shift{}, fit{};
        f32 twist = 0.0f;
        // In the air: where it left, where it comes down (its clips aim at `aim`) and the edges it goes over between
        // the two; how much of its way is behind it, and the seconds left of a step of its own.
        bool lands = false;
        Vec3f from{}, to{}, aim{}, to_normal{0.0f, 1.0f, 0.0f}, to_velocity{};
        std::array<Vec3f, 4> edges{};
        u32 edge_count = 0;
        f32 progress = 0.0f, seconds = 0.0f;
        Height rise;
    };
    std::vector<Foot> feet; // one a leg
    Height pelvis;
    f32 crouch = 0.0f;               // how much lower the legs had the pelvis, of late, to reach the ground
    Vec3f body{}, ground_velocity{}; // where it was, and how fast the ground under it went
    SteadySpeed3D pace;              // its own speed over that
};

struct FootTarget3D {
    bool grounded = false; // the ray hit; otherwise `target` is the animated ankle
    Vec3f target{};        // where the ankle goes (model space)
    Quatf rotation{};      // the end orientation to give the two-bone solver (model space)
    f32 rotation_weight = 0.0f;
    Vec3f normal{0.0f, 1.0f, 0.0f}; // the (clamped) normal the foot follows
    bool locked = false;            // held in its place, or on its way back to where its clips have it
    // The toe (a leg with a toe joint, the foot on the ground, and ground under the toe): the orientation to give it
    // (model space), and how much of the way (the foot's tilt blend).
    bool toe_grounded = false;
    Quatf toe_rotation{};
    f32 toe_weight = 0.0f;
    f32 toe_max_degrees = 0.0f; // how far from its animated turn it may go
};

struct FootPlan3D {
    std::vector<FootTarget3D> feet; // one a leg
    f32 pelvis_offset = 0.0f;       // along `up`: negative lowers
};

// Where each foot goes on the ground that the query finds, and how the pelvis goes over it. A foot on the ground stands
// on it with its ball, tilted to its slope and flat on the higher side of an edge. One in the air goes over what is
// between the place it left and the place it comes down at (FootLeg3D::step), which is moved along the foot by up to
// about 10 cm to have it on one stair. Touches no pose: the targets go to solve_two_bone (apply_foot_placement does
// it). `state` may be null: nothing is then smoothed or held. `model_to_world` (optional): where the working space sits
// in a space that stays still while the character moves (null: it stays still itself). The query is called for each
// leg, and once more for each leg that has a toe joint; more often for a foot whose landing it has just found.
FootPlan3D plan_foot_placement(const Skeleton3D& skeleton, const Pose3D& pose, std::span<const Mat4f> world,
                               std::span<const FootLeg3D> legs, const GroundQuery3D& ground,
                               const FootPlacementOptions3D& options = {}, FootPlacementState3D* state = nullptr,
                               f32 dt = 0.0f, const Mat4f* model_to_world = nullptr);

// Moves the pelvis joint along `up` by the plan's offset (its local translation, in its parent's space), then solves
// each grounded leg to its target with `leg_options` (its pole, stretch, weight; the foot's rotation from the plan),
// then turns each toe the plan has one for (by `leg_options.weight`, within `toe_max_tilt_degrees` of its animated
// turn).
void apply_foot_placement(const Skeleton3D& skeleton, Pose3D& pose, std::span<Mat4f> world, i32 pelvis_joint,
                          std::span<const FootLeg3D> legs, const FootPlan3D& plan,
                          const TwoBoneOptions3D& leg_options = {}, Vec3f up = {0.0f, 1.0f, 0.0f});

} // namespace kin
