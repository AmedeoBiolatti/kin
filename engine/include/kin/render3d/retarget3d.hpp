#pragma once

// Clips made for one character played by another, for kin's experimental 3D: which joints of a skeleton are which parts
// of a human body, told from their names and from how they hang together (Mixamo's, Unreal's, Blender's and Rigify's,
// VRM's, 3ds Max's), a clip of one skeleton carried over to another, and how fast a clip walks. Plain data and maths on
// the CPU.
//
//     auto moves = kin::read_model_clips("animations/locomotion.glb");
//     if (!moves) return report(diagnostics3d_text(moves.diagnostics));
//     const kin::Skeleton3D& theirs = moves->skeletons[0];
//     auto walk = kin::retarget_clip(moves->clips[0], theirs, hero.skeletons[0]);
//     if (!walk) return report(diagnostics3d_text(walk.diagnostics));
//     hero.clips.push_back(std::move(*walk)); // before a player borrows the model's clips
//
// For a cast of characters that share files of animations, kin/render3d/clip_library3d.hpp does this by name.

#include <array>
#include <kin/render3d/animation3d.hpp>
#include <kin/render3d/errors3d.hpp>
#include <kin/render3d/skeleton3d.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kin {

// The parts of a human body a skeleton can have a joint for. A part's joint is where the part begins: the lower arm's
// is the elbow. The shoulder is the collarbone; the chest is the joint the neck and the shoulders hang from. A right
// part comes human_side after its left one.
enum class HumanJoint3D : u8 {
    Root, // above the hips, on the ground: what carries the whole character, when a rig has one
    Hips,
    Spine, // the lowest joint above the hips
    Chest,
    Neck,
    Head,
    LeftShoulder,
    LeftUpperArm,
    LeftLowerArm,
    LeftHand,
    LeftUpperLeg,
    LeftLowerLeg,
    LeftFoot,
    LeftToes,
    LeftThumb1,
    LeftThumb2,
    LeftThumb3,
    LeftIndex1,
    LeftIndex2,
    LeftIndex3,
    LeftMiddle1,
    LeftMiddle2,
    LeftMiddle3,
    LeftRing1,
    LeftRing2,
    LeftRing3,
    LeftPinky1,
    LeftPinky2,
    LeftPinky3,
    RightShoulder,
    RightUpperArm,
    RightLowerArm,
    RightHand,
    RightUpperLeg,
    RightLowerLeg,
    RightFoot,
    RightToes,
    RightThumb1,
    RightThumb2,
    RightThumb3,
    RightIndex1,
    RightIndex2,
    RightIndex3,
    RightMiddle1,
    RightMiddle2,
    RightMiddle3,
    RightRing1,
    RightRing2,
    RightRing3,
    RightPinky1,
    RightPinky2,
    RightPinky3,
};
constexpr u32 human_joint_count = 52, human_side = 23;

// A part's name in files and to find_joint: "hips", "left_upper_arm", "right_index_2".
std::string_view human_joint_name(HumanJoint3D part);

// A skeleton's joints by the part of the body they are, -1 for a part it has no joint for. False when it is not a
// human's: it has no hips with two legs below them and two arms above, or its mesh stands on all fours.
struct Humanoid3D {
    std::array<i32, human_joint_count> joints = none();
    // Every joint between the hips and the chest, and the chest and the head, lowest first.
    std::vector<i32> spine, neck;
    // How it stands in its model's space: turns X to its left, Y up and Z ahead. (Most files' characters face +Z.)
    Quatf facing{};

    i32 operator[](HumanJoint3D part) const { return joints[static_cast<std::size_t>(part)]; }
    explicit operator bool() const {
        return (*this)[HumanJoint3D::Hips] >= 0 && (*this)[HumanJoint3D::LeftUpperLeg] >= 0 &&
               (*this)[HumanJoint3D::RightUpperLeg] >= 0 && (*this)[HumanJoint3D::LeftUpperArm] >= 0 &&
               (*this)[HumanJoint3D::RightUpperArm] >= 0;
    }

private:
    static constexpr std::array<i32, human_joint_count> none() {
        std::array<i32, human_joint_count> all{};
        all.fill(-1);
        return all;
    }
};
Humanoid3D find_humanoid(const Skeleton3D& skeleton);

// The joint called `name`; when there is none, the joint of the part of the body `name` is ("left_hand"), so that a
// mask, an IK chain or an attachment can be written once for every human rig. -1: neither.
i32 find_joint(const Skeleton3D& skeleton, std::string_view name);

struct RetargetOptions3D {
    // Joints that belong together where their names do not tell; joints' names, or parts of the body.
    struct Match {
        std::string from, to;
        friend bool operator==(const Match&, const Match&) = default;
    };
    std::vector<Match> joints;
    friend bool operator==(const RetargetOptions3D&, const RetargetOptions3D&) = default;
};

// `clip` of the skeleton `from`, as a clip of `to`. Two human rigs are matched part by part, whatever their joints'
// names, number of spine joints, bone lengths, facing and binding pose (a T-pose, arms down); any other joints by name.
// Each joint turns in the character's space as its match does, the hips travel in proportion to the legs, and bones
// keep the length they have in `to`. Joints without a match stay as they were bound. Between two rigs with the same
// joints the keys are copied as they are. The result has no morph targets, and is of skeleton 0. Fails when the
// skeletons have too little in common.
Result3D<AnimClip3D> retarget_clip(const AnimClip3D& clip, const Skeleton3D& from, const Skeleton3D& to,
                                   const RetargetOptions3D& options = {});

// The steps of a clip of a human skeleton (AnimClip3D::gait), measured from the movement of its feet: for one that
// repeats, on the spot or travelling by its root. Empty for any other clip, and for a skeleton that is not a human's.
// Clips read from files and those retarget_clip makes have it already; `body` is find_humanoid(skeleton), for many.
ClipGait3D measure_gait(const AnimClip3D& clip, const Skeleton3D& skeleton);
ClipGait3D measure_gait(const AnimClip3D& clip, const Skeleton3D& skeleton, const Humanoid3D& body);

} // namespace kin
