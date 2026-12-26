#include "limb3d.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <kin/render3d/ik3d.hpp>
#include <kin/render3d/retarget3d.hpp>
#include <span>

namespace kin {
namespace {

using Part = HumanJoint3D;

constexpr std::array<std::string_view, human_joint_count> part_names = {
    "root",
    "hips",
    "spine",
    "chest",
    "neck",
    "head",
    "left_shoulder",
    "left_upper_arm",
    "left_lower_arm",
    "left_hand",
    "left_upper_leg",
    "left_lower_leg",
    "left_foot",
    "left_toes",
    "left_thumb_1",
    "left_thumb_2",
    "left_thumb_3",
    "left_index_1",
    "left_index_2",
    "left_index_3",
    "left_middle_1",
    "left_middle_2",
    "left_middle_3",
    "left_ring_1",
    "left_ring_2",
    "left_ring_3",
    "left_pinky_1",
    "left_pinky_2",
    "left_pinky_3",
    "right_shoulder",
    "right_upper_arm",
    "right_lower_arm",
    "right_hand",
    "right_upper_leg",
    "right_lower_leg",
    "right_foot",
    "right_toes",
    "right_thumb_1",
    "right_thumb_2",
    "right_thumb_3",
    "right_index_1",
    "right_index_2",
    "right_index_3",
    "right_middle_1",
    "right_middle_2",
    "right_middle_3",
    "right_ring_1",
    "right_ring_2",
    "right_ring_3",
    "right_pinky_1",
    "right_pinky_2",
    "right_pinky_3",
};

// A left part on side 0 (left) or 1 (right).
constexpr Part on_side(Part left, u32 side) {
    return static_cast<Part>(static_cast<u32>(left) + side * human_side);
}
constexpr Part next(Part part, u32 count = 1) {
    return static_cast<Part>(static_cast<u32>(part) + count);
}

// --- what joints are called

// A joint's name taken apart: its words in lower case, the side it is on, and whether it is only there for the rig's
// sake (a control, a twist, the end of a chain). Without numbers, and without what is before a ':' ("mixamorig:").
struct Label {
    std::vector<std::string> words;
    i32 side = -1; // 0 left, 1 right, -1 neither
    bool helper = false;

    bool has(std::initializer_list<std::string_view> any) const {
        return std::ranges::any_of(any, [&](std::string_view w) { return std::ranges::find(words, w) != words.end(); });
    }
};

std::string_view without_namespace(std::string_view name) {
    const auto colon = name.rfind(':');
    return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

Label read_label(std::string_view name) {
    name = without_namespace(name);
    Label label;
    std::string word;
    const auto end_word = [&] {
        // "LeftHand", "lefthand", "hand_l", "Hand.L"
        if (word.starts_with("left")) {
            label.side = 0;
            word.erase(0, 4);
        } else if (word.starts_with("right")) {
            label.side = 1;
            word.erase(0, 5);
        } else if (word == "l" || word == "r") {
            label.side = word == "r" ? 1 : 0;
            word.clear();
        }
        if (!word.empty())
            label.words.push_back(word);
        word.clear();
    };
    const auto is = [](int (*test)(int), char c) { return test(static_cast<unsigned char>(c)) != 0; };
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (!is(std::isalpha, c)) {
            end_word();
            continue;
        }
        // "ForeArm" is two words, and so is "LThigh".
        if (is(std::isupper, c) &&
            ((i > 0 && is(std::islower, name[i - 1])) || (i + 1 < name.size() && is(std::islower, name[i + 1]))))
            end_word();
        word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    end_word();
    // "UpperArm", "upper_arm" and "arm_upper" are one word, not an arm.
    const auto limb = [](const std::string& w) { return w == "arm" || w == "leg"; };
    const auto which = [](const std::string& w) {
        return w == "upper" || w == "up" || w == "lower" || w == "low" || w == "fore";
    };
    for (std::size_t i = 0; i + 1 < label.words.size(); ++i) {
        std::string &a = label.words[i], &b = label.words[i + 1];
        if ((which(a) && limb(b)) || (limb(a) && which(b))) {
            a = which(a) ? a + b : b + a;
            label.words.erase(label.words.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        }
    }
    label.helper = label.has({"twist", "roll", "ik", "fk", "pole", "target", "ctrl", "control", "mch", "org", "share",
                              "helper", "tweak", "end", "nub", "tip", "dummy", "socket", "slot"});
    if (label.has({"thumb", "index", "middle", "mid", "ring", "pinky", "little"}))
        std::erase(label.words, "hand"); // "LeftHandThumb1" is no hand
    return label;
}

// --- how a skeleton stands

Vec3f place_of(const Mat4f& m) {
    return {m.m[12], m.m[13], m.m[14]};
}

// The axis `v` is nearest to, either way along it.
Vec3f nearest_axis(Vec3f v) {
    const f32 x = std::fabs(v.x), y = std::fabs(v.y), z = std::fabs(v.z);
    if (x >= y && x >= z)
        return {std::copysign(1.0f, v.x), 0, 0};
    return y >= z ? Vec3f{0, std::copysign(1.0f, v.y), 0} : Vec3f{0, 0, std::copysign(1.0f, v.z)};
}
// The rotation of quarter turns that takes X nearest to `x`, and then Y nearest to `y`.
Quatf quarter_turns(Vec3f x, Vec3f y) {
    x = nearest_axis(x);
    y = nearest_axis(y - x * dot(x, y));
    const Vec3f z = cross(x, y);
    Mat4f m;
    m.m[0] = x.x, m.m[1] = x.y, m.m[2] = x.z;
    m.m[4] = y.x, m.m[5] = y.y, m.m[6] = y.z;
    m.m[8] = z.x, m.m[9] = z.y, m.m[10] = z.z;
    return rotation_of(m);
}

// The pose a skeleton was bound to its mesh in, in the model's space: what a clip's movement is measured from. Its rest
// pose is not always that: exporters leave a frame of some animation there.
struct Stance {
    std::vector<Mat4f> world;
    std::vector<Quatf> turn;
    bool bound = false; // told by a mesh; false: the rest pose, which may be any
    Vec3f at(i32 joint) const { return place_of(world[static_cast<std::size_t>(joint)]); }
};

Stance stance_of(const Skeleton3D& sk) {
    Stance stance;
    compute_world_matrices(sk, sk.rest_pose(), stance.world);
    const std::size_t n = stance.world.size();
    const auto near_to = [](const Mat4f& a, const Mat4f& b, f32 tolerance) {
        return std::equal(a.m, a.m + 16, b.m, [&](f32 x, f32 y) { return std::fabs(x - y) <= tolerance; });
    };
    stance.bound =
        n > 0 && !std::ranges::all_of(sk.inverse_bind, [&](const Mat4f& m) { return near_to(m, Mat4f{}, 1e-6f); });
    if (stance.bound) {
        // The bind matrices can be of the space the mesh was modelled in, lying down or in centimetres. Where the first
        // joint rests tells how that one lies in the model's; to the nearest quarter turn, as it may be moving.
        const Mat4f lies = stance.world[0] * sk.inverse_bind[0];
        f32 size = std::cbrt(std::fabs(lies.determinant()));
        if (!std::isfinite(size) || std::fabs(size - 1.0f) < 0.01f || size <= 0.0f)
            size = 1.0f;
        const Quatf turn = quarter_turns(lies.apply_vector({1, 0, 0}), lies.apply_vector({0, 1, 0}));
        const Mat4f space = Mat4f::trs({}, turn, {size, size, size});
        std::vector<Mat4f> binds(n);
        bool rests = true; // as it was bound: then the rest pose itself, without the inverses' rounding
        f32 reach = 0.0f;
        for (const Mat4f& m : stance.world)
            reach = std::max(reach, length(place_of(m)));
        for (std::size_t j = 0; j < n; ++j) {
            binds[j] = space * sk.inverse_bind[j].inverse();
            if (!std::all_of(binds[j].m, binds[j].m + 16, [](f32 v) { return std::isfinite(v); }))
                binds[j] = stance.world[j];
            const Quatf a = rotation_of(binds[j]), b = rotation_of(stance.world[j]);
            rests = rests && length(place_of(binds[j]) - place_of(stance.world[j])) <= 2e-3f * reach &&
                    std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) > 0.99999f; // half a degree
        }
        if (!rests)
            stance.world = std::move(binds);
    }
    stance.turn.reserve(n);
    for (const Mat4f& m : stance.world)
        stance.turn.push_back(rotation_of(m));
    return stance;
}

// How a human stands in its model's space: turns X to its left, Y up and Z ahead. Files differ in which way they face.
Quatf facing_of(const Humanoid3D& body, const Stance& stance) {
    const i32 top = body[Part::Head] >= 0 ? body[Part::Head] : body[Part::Chest];
    const Vec3f up = top >= 0 ? stance.at(top) - stance.at(body[Part::Hips]) : Vec3f{0, 1, 0};
    return quarter_turns(stance.at(body[Part::LeftUpperLeg]) - stance.at(body[Part::RightUpperLeg]), up);
}

// An animal can have its joints named as a human's. This one was bound to its mesh on all fours: its back does not go
// on from its legs, and its hands are about as low as its feet.
bool on_all_fours(const Humanoid3D& body, const Stance& stance) {
    for (const Part part : {Part::LeftFoot, Part::RightFoot, Part::LeftHand, Part::RightHand})
        if (!stance.bound || body[part] < 0)
            return false;
    const auto middle = [&](Part left) { return (stance.at(body[left]) + stance.at(body[on_side(left, 1)])) * 0.5f; };
    const Vec3f hips = middle(Part::LeftUpperLeg), feet = middle(Part::LeftFoot);
    const Vec3f legs = hips - feet, back = middle(Part::LeftUpperArm) - hips;
    return dot(back, legs) < 0.5f * length(back) * length(legs) &&
           dot(middle(Part::LeftHand) - feet, legs) < 0.5f * dot(legs, legs);
}

} // namespace

std::string_view human_joint_name(HumanJoint3D part) {
    return part_names[static_cast<std::size_t>(part)];
}

Humanoid3D find_humanoid(const Skeleton3D& sk) {
    Humanoid3D body;
    const i32 n = static_cast<i32>(sk.joint_count());
    if (sk.names.size() != sk.parents.size())
        return body;
    std::vector<Label> labels;
    labels.reserve(sk.names.size());
    for (const std::string& name : sk.names)
        labels.push_back(read_label(name));
    const auto part = [&](Part p) -> i32& { return body.joints[static_cast<std::size_t>(p)]; };
    const auto parent = [&](i32 joint) { return sk.parents[static_cast<std::size_t>(joint)]; };
    const auto label = [&](i32 joint) -> const Label& { return labels[static_cast<std::size_t>(joint)]; };
    // (A parent's index is lower than its children's.) `joint` is `above`, or hangs from it.
    const auto below = [&](i32 joint, i32 above) {
        while (joint > above)
            joint = parent(joint);
        return joint == above;
    };
    // The lowest joint both hang from; -1: none.
    const auto shared = [&](i32 a, i32 b) {
        while (a != b)
            (a > b ? a : b) = parent(std::max(a, b));
        return a;
    };
    // The first joint of a side with one of `words`, below `above`; else, unless `strict`, the first anywhere (the feet
    // of a rig made for IK can hang from its root).
    const auto find = [&](i32 side, i32 above, std::initializer_list<std::string_view> words, bool strict = false) {
        i32 loose = -1;
        for (i32 j = 0; j < n; ++j) {
            if (label(j).helper || label(j).side != side || !label(j).has(words))
                continue;
            if (above < 0 || (j > above && below(j, above)))
                return j;
            if (loose < 0)
                loose = j;
        }
        return strict ? -1 : loose;
    };
    const auto first_of = [&](i32 side, i32 above, std::initializer_list<std::string_view> best,
                              std::initializer_list<std::string_view> else_, bool strict = false) {
        const i32 found = find(side, above, best, strict);
        return found >= 0 ? found : find(side, above, else_, strict);
    };
    for (u32 s = 0; s < 2; ++s) {
        const i32 side = static_cast<i32>(s);
        const auto on = [&](Part left) -> i32& { return part(on_side(left, s)); };
        // Kenney's rigs name joints and not bones: the hip is where the upper leg starts.
        const i32 thigh = on(Part::LeftUpperLeg) =
            first_of(side, -1, {"thigh", "upperleg", "upleg", "femur"}, {"hip", "leg"});
        if (thigh >= 0) {
            i32& shin = on(Part::LeftLowerLeg);
            shin = find(side, thigh, {"calf", "shin", "lowerleg", "lowleg", "knee", "tibia"});
            if (shin < 0)
                shin = find(side, thigh, {"leg"}, true); // Mixamo's LeftUpLeg, LeftLeg
            // (Where there is an ankle and a foot below it, the foot starts at the ankle.)
            const i32 foot = on(Part::LeftFoot) = find(side, shin >= 0 ? shin : thigh, {"foot", "ankle"});
            if (foot >= 0)
                on(Part::LeftToes) = first_of(side, foot, {"toe", "toes", "toebase", "ball"}, {"foot"}, true);
        }
        i32& upper = on(Part::LeftUpperArm);
        upper = first_of(side, -1, {"upperarm", "uparm", "shldr", "humerus", "bicep"}, {"arm"});
        if (upper < 0)
            upper = find(side, -1, {"shoulder"});
        if (upper < 0)
            continue;
        const i32 lower = on(Part::LeftLowerArm) = find(side, upper, {"lowerarm", "lowarm", "forearm", "elbow"});
        i32& hand = on(Part::LeftHand);
        hand = find(side, lower >= 0 ? lower : upper, {"hand", "wrist"});
        if (hand < 0)
            hand = find(side, lower >= 0 ? lower : upper, {"fist", "palm"});
        for (i32 j = parent(upper); j >= 0; j = parent(j))
            if (!label(j).helper && label(j).side == side &&
                label(j).has({"clavicle", "collar", "collarbone", "shoulder"}))
                on(Part::LeftShoulder) = j;
        if (hand < 0)
            continue;
        const std::array<std::initializer_list<std::string_view>, 5> fingers = {
            {{"thumb"}, {"index"}, {"middle", "mid"}, {"ring"}, {"pinky", "little"}}};
        for (u32 f = 0; f < 5; ++f) {
            i32 above = hand;
            u32 count = 0;
            for (i32 j = hand + 1; j < n && count < 3; ++j) {
                const bool in_palm = f > 0 && label(j).has({"metacarpal", "palm"});
                if (label(j).helper || in_palm || (label(j).side >= 0 && label(j).side != side) ||
                    !label(j).has(fingers[f]) || !below(j, above))
                    continue;
                on(next(Part::LeftThumb1, f * 3 + count++)) = above = j;
            }
        }
    }
    if (part(Part::LeftUpperLeg) < 0 || part(Part::RightUpperLeg) < 0 || part(Part::LeftUpperArm) < 0 ||
        part(Part::RightUpperArm) < 0)
        return body;
    // The trunk by how it hangs together, as its joints' names and number differ most: the hips carry both legs, and
    // the chest is where the arms part.
    const auto arm = [&](u32 s) {
        const i32 shoulder = part(on_side(Part::LeftShoulder, s));
        return shoulder >= 0 ? shoulder : part(on_side(Part::LeftUpperArm, s));
    };
    const i32 legs = shared(part(Part::LeftUpperLeg), part(Part::RightUpperLeg));
    i32 chest = shared(arm(0), arm(1));
    if (legs < 0 || chest < 0)
        return body;
    while (parent(chest) >= 0 && label(chest).has({"neck"}))
        chest = parent(chest); // 3ds Max's Biped has its arms on the neck
    i32 hips = -1;
    for (i32 j = 0; j <= legs && hips < 0; ++j)
        if (!label(j).helper && label(j).side < 0 && label(j).has({"hips", "hip", "pelvis"}) && below(legs, j))
            hips = j;
    if (hips < 0)
        hips = legs;
    if (!below(chest, hips))
        hips = shared(chest, hips);
    if (hips < 0)
        return body;
    part(Part::Hips) = hips;
    for (i32 j = parent(hips); j >= 0; j = parent(j))
        part(Part::Root) = j;
    const auto between = [&](i32 top, i32 bottom) {
        std::vector<i32> way;
        for (i32 j = parent(top); j > bottom; j = parent(j))
            way.insert(way.begin(), j);
        return way;
    };
    if (chest != hips) {
        part(Part::Chest) = chest;
        body.spine = between(chest, hips);
        // Where the legs hang from a joint above the one called hips, that one is no part of the back.
        while (!body.spine.empty() && label(body.spine.front()).has({"hips", "hip", "pelvis"}))
            body.spine.erase(body.spine.begin());
        part(Part::Spine) = body.spine.empty() ? chest : body.spine.front();
    }
    i32 head = find(-1, chest, {"head", "skull"}, true);
    if (head < 0) // Rigify's: the spine goes on to the head by number
        for (i32 j = chest + 1; j < n; ++j)
            if (!label(j).helper && label(j).side < 0 && label(j).has({"neck", "spine"}) &&
                below(j, head < 0 ? chest : head))
                head = j;
    if (head >= 0) {
        part(Part::Head) = head;
        body.neck = between(head, chest);
        if (!body.neck.empty())
            part(Part::Neck) = body.neck.front();
    }
    const Stance stance = stance_of(sk);
    if (on_all_fours(body, stance))
        return {};
    body.facing = facing_of(body, stance);
    return body;
}

i32 find_joint(const Skeleton3D& skeleton, std::string_view name) {
    if (const i32 found = skeleton.find(name); found >= 0)
        return found;
    const auto part = std::ranges::find(part_names, name);
    if (part == part_names.end())
        return -1;
    const Humanoid3D body = find_humanoid(skeleton);
    return body ? body.joints[static_cast<std::size_t>(part - part_names.begin())] : -1;
}

namespace {

// The middle of a human's hip joints, in a pose.
Vec3f seat_of(const Humanoid3D& body, const std::vector<Mat4f>& world) {
    const auto at = [&](Part part) { return place_of(world[static_cast<std::size_t>(body[part])]); };
    return (at(Part::LeftUpperLeg) + at(Part::RightUpperLeg)) * 0.5f;
}

// The part a limb's joint points at; none: Root.
Part limb_end(Part part) {
    const u32 left = static_cast<u32>(part) >= static_cast<u32>(Part::RightShoulder)
                         ? static_cast<u32>(part) - human_side
                         : static_cast<u32>(part);
    switch (static_cast<Part>(left)) {
    case Part::LeftUpperArm:
    case Part::LeftLowerArm:
    case Part::LeftUpperLeg:
    case Part::LeftLowerLeg:
        return next(part);
    case Part::LeftHand:
        return next(part, static_cast<u32>(Part::LeftMiddle1) - static_cast<u32>(Part::LeftHand));
    default: {
        const u32 finger = left - static_cast<u32>(Part::LeftThumb1);
        return left >= static_cast<u32>(Part::LeftThumb1) && finger % 3 < 2 ? next(part) : Part::Root;
    }
    }
}

// --- one skeleton's movement as another's

class Fit {
public:
    Fit(const Skeleton3D& from, const Skeleton3D& to, const RetargetOptions3D& options);
    const std::string& problem() const { return _problem; }
    AnimClip3D made(const AnimClip3D& clip) const;

private:
    // The joint of `from` one of `to` turns as; part of the way (`share`) to a second one when their numbers differ.
    struct Link {
        i32 from = -1, toward = -1;
        f32 share = 0.0f;
    };
    // A leg with its three joints in both, held as `from`'s was: from the hip to the knee, and on to the ankle.
    struct Leg {
        Part thigh;
        Vec3f upper, lower;
    };
    // Where `from`'s ankle is from its hip joint in a pose, for a leg of `to`'s size.
    Vec3f reach(const Leg& leg, const std::vector<Mat4f>& were) const {
        const auto at = [&](Part p) { return place_of(were[static_cast<std::size_t>(_man[p])]); };
        return _facing.rotate(at(next(leg.thigh, 2)) - at(leg.thigh)) * _size;
    }
    void link_chain(i32 start, std::span<const i32> from, i32 end, std::span<const i32> to);
    void link_human();
    void link_names(const RetargetOptions3D& options);
    void stand();
    bool copied(const AnimClip3D& clip, AnimClip3D& out) const;

    Link& link(i32 joint) { return _links[static_cast<std::size_t>(joint)]; }
    const Link& link(i32 joint) const { return _links[static_cast<std::size_t>(joint)]; }

    const Skeleton3D &_from, &_to;
    Stance _was, _is;       // as `from` and `to` were bound
    Humanoid3D _man, _body; // `from`'s and `to`'s
    Quatf _facing{};        // from `from`'s space to `to`'s
    f32 _size = 1.0f;       // of `to`, `from` being 1
    std::vector<Link> _links;
    std::vector<i32> _twins; // by joint of `from`: the very same joint of `to`, whose keys can be copied; -1
    // By joint of `to`:
    std::vector<JointPose3D> _local; // as bound
    std::vector<Quatf> _turn;        // in the model, standing the way `from` was bound
    std::vector<i32> _carrier;       // the joint it moves with where the rig does not hang it from that one; -1
    std::vector<Vec3f> _hold;        // and its place on it
    std::vector<i32> _order;         // parents and carriers first
    Vec3f _seat{};                   // the middle of its hip joints, standing so
    Vec3f _on_seat{};                // and the hips' joint from there, as that joint turns
    std::vector<Leg> _legs;
    std::string _problem;
};

// The joints between two that are linked already, by how far along they are.
void Fit::link_chain(i32 start, std::span<const i32> from, i32 end, std::span<const i32> to) {
    const auto joint = [&](std::size_t k) { return k == 0 ? start : k <= from.size() ? from[k - 1] : end; };
    for (std::size_t i = 0; i < to.size(); ++i) {
        const f32 along = f32(i + 1) / f32(to.size() + 1) * f32(from.size() + 1);
        const std::size_t k = static_cast<std::size_t>(along + 1e-4f);
        const f32 share = along - f32(k);
        link(to[i]) = share < 1e-3f ? Link{joint(k)} : Link{joint(k), joint(k + 1), share};
    }
}

void Fit::link_human() {
    for (std::size_t p = 0; p < human_joint_count; ++p)
        if (_man.joints[p] >= 0 && _body.joints[p] >= 0)
            link(_body.joints[p]) = {_man.joints[p]};
    const i32 chest = _man[Part::Chest], neck_end = _man[Part::Head];
    if (chest >= 0)
        link_chain(_man[Part::Hips], _man.spine, chest, _body.spine);
    if (neck_end >= 0)
        link_chain(chest >= 0 ? chest : _man[Part::Hips], _man.neck, neck_end, _body.neck);
}

void Fit::link_names(const RetargetOptions3D& options) {
    const auto plain = [](std::string_view name) {
        std::string text{without_namespace(name)};
        std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    };
    std::vector<u8> used(_from.names.size(), 0);
    for (const Link& l : _links)
        for (const i32 joint : {l.from, l.toward})
            if (joint >= 0)
                used[static_cast<std::size_t>(joint)] = 1;
    for (std::size_t j = 0; j < _links.size() && j < _to.names.size(); ++j) {
        if (_links[j].from >= 0)
            continue;
        const std::string name = plain(_to.names[j]);
        for (std::size_t s = 0; s < used.size(); ++s)
            if (!used[s] && plain(_from.names[s]) == name) {
                _links[j] = {static_cast<i32>(s)};
                used[s] = 1;
                break;
            }
    }
    for (const auto& match : options.joints) {
        const i32 s = find_joint(_from, match.from), j = find_joint(_to, match.to);
        if (s < 0 || j < 0) {
            _problem = "no joint '" + (s < 0 ? match.from : match.to) + "' in the " + (s < 0 ? "clip's" : "other") +
                       " skeleton";
            return;
        }
        link(j) = {s};
    }
}

Fit::Fit(const Skeleton3D& from, const Skeleton3D& to, const RetargetOptions3D& options)
    : _from(from), _to(to), _was(stance_of(from)), _is(stance_of(to)), _man(find_humanoid(from)),
      _body(find_humanoid(to)), _links(to.joint_count()) {
    const std::size_t n = _links.size();
    const bool human = _man && _body;
    if (human) {
        _facing = (_body.facing * _man.facing.conjugate()).normalized();
        link_human();
    }
    link_names(options);
    if (!_problem.empty())
        return;
    const auto linked = static_cast<std::size_t>(std::ranges::count_if(_links, [](Link l) { return l.from >= 0; }));
    if (!human && linked * 2 < std::min(n, _was.world.size())) {
        _problem = "only " + std::to_string(linked) + " of the skeletons' " + std::to_string(_was.world.size()) +
                   " and " + std::to_string(n) + " joints have the same name, and they are not two humans' (" +
                   (_man ? "the other one" : "the clip's") +
                   " has no hips with two legs and two arms that kin can tell)";
        return;
    }
    // As bound, in each joint's parent; where the skeleton rests so, exactly as it rests.
    const auto local = [](const Skeleton3D& sk, const Stance& stance) {
        std::vector<JointPose3D> out = sk.rest;
        std::vector<Mat4f> rest;
        compute_world_matrices(sk, sk.rest_pose(), rest);
        for (std::size_t j = 0; j < out.size(); ++j) {
            const i32 parent = sk.parents[j];
            const std::size_t p = static_cast<std::size_t>(parent);
            if (std::equal(rest[j].m, rest[j].m + 16, stance.world[j].m) &&
                (parent < 0 || std::equal(rest[p].m, rest[p].m + 16, stance.world[p].m)))
                continue;
            const Mat4f above = parent < 0 ? sk.root_transform : stance.world[p];
            const Quatf turn = parent < 0 ? rotation_of(sk.root_transform) : stance.turn[p];
            out[j].rotation = (turn.conjugate() * stance.turn[j]).normalized();
            out[j].translation = above.inverse().apply(place_of(stance.world[j]));
        }
        return out;
    };
    _local = local(_to, _is);
    const std::vector<JointPose3D> theirs = local(_from, _was);
    // Bones linked at both ends tell how big one is beside the other; a human's legs do, when it has them.
    const auto bone = [](const Stance& stance, i32 a, i32 b) {
        return a >= 0 && b >= 0 ? length(stance.at(a) - stance.at(b)) : 0.0f;
    };
    f32 was = 0.0f, is = 0.0f;
    for (const Part side : {Part::LeftUpperLeg, Part::RightUpperLeg})
        for (const u32 k : {0u, 1u}) {
            const Part a = next(side, k), b = next(side, k + 1);
            if (human && _man[a] >= 0 && _man[b] >= 0 && _body[a] >= 0 && _body[b] >= 0) {
                was += bone(_was, _man[a], _man[b]);
                is += bone(_is, _body[a], _body[b]);
            }
        }
    for (std::size_t j = 0; j < n && !(was > 0.0f); ++j) {
        const i32 s = _links[j].from, parent = _to.parents[j];
        const i32 above = parent >= 0 ? link(parent).from : -1;
        if (s >= 0 && above >= 0 && s != above) {
            was += bone(_was, s, above);
            is += bone(_is, static_cast<i32>(j), parent);
        }
    }
    if (was > 0.0f && is > 0.0f)
        _size = is / was;
    stand();
    // The same joint in both, hanging from the same one and bound the same way.
    _twins.assign(_was.world.size(), -1);
    const Mat4f &a = _from.root_transform, &b = _to.root_transform;
    if (!std::equal(a.m, a.m + 16, b.m, [](f32 x, f32 y) { return std::fabs(x - y) < 1e-4f; }))
        return;
    f32 reach = 0.0f;
    for (const JointPose3D& p : _local)
        reach = std::max(reach, length(p.translation));
    for (std::size_t s = 0; s < _twins.size() && s < _from.names.size(); ++s) {
        const i32 j = _to.find(_from.names[s]);
        if (j < 0)
            continue;
        const i32 above = _from.parents[s], ours = _to.parents[static_cast<std::size_t>(j)];
        const JointPose3D &p = theirs[s], &q = _local[static_cast<std::size_t>(j)];
        const f32 alike = p.rotation.x * q.rotation.x + p.rotation.y * q.rotation.y + p.rotation.z * q.rotation.z +
                          p.rotation.w * q.rotation.w;
        if ((above < 0 ? ours < 0 : _twins[static_cast<std::size_t>(above)] == ours) && std::fabs(alike) > 0.99999f &&
            length(p.translation - q.translation) < 5e-3f * reach && length(p.scale - q.scale) < 1e-3f)
            _twins[s] = j;
    }
}

// How `to` holds itself when it stands the way `from` was bound: limbs along `from`'s, whatever way its own were.
void Fit::stand() {
    const std::size_t n = _links.size();
    const auto below = [&](i32 joint, i32 above) {
        while (joint > above)
            joint = _to.parents[static_cast<std::size_t>(joint)];
        return joint == above;
    };
    std::vector<i32> parts(n, -1);
    std::vector<u8> upright(n, 0); // the trunk: bound upright by everyone, so its joints' places mean no lean
    _carrier.assign(n, -1);
    _hold.assign(n, {});
    const bool human = _man && _body;
    if (human) {
        for (std::size_t p = 0; p < human_joint_count; ++p)
            if (_body.joints[p] >= 0)
                parts[static_cast<std::size_t>(_body.joints[p])] = static_cast<i32>(p);
        for (const Part p : {Part::Root, Part::Hips, Part::Chest, Part::Head, Part::LeftShoulder, Part::RightShoulder})
            if (_body[p] >= 0)
                upright[static_cast<std::size_t>(_body[p])] = 1;
        for (const std::vector<i32>* chain : {&_body.spine, &_body.neck})
            for (const i32 j : *chain)
                upright[static_cast<std::size_t>(j)] = 1;
        for (const Part side : {Part::LeftUpperArm, Part::RightUpperArm, Part::LeftUpperLeg, Part::RightUpperLeg})
            for (const u32 k : {1u, 2u}) {
                const i32 joint = _body[next(side, k)];
                const i32 on = k == 2 && _body[next(side)] >= 0 ? _body[next(side)] : _body[side];
                if (joint < 0 || on < 0 || below(joint, on))
                    continue;
                _carrier[static_cast<std::size_t>(joint)] = on;
                _hold[static_cast<std::size_t>(joint)] =
                    _is.world[static_cast<std::size_t>(on)].inverse().apply(_is.at(joint));
            }
    }
    std::vector<u8> done(n, 0);
    while (_order.size() < n) {
        const std::size_t before = _order.size();
        for (std::size_t j = 0; j < n; ++j) {
            const auto ready = [&](i32 joint) { return joint < 0 || done[static_cast<std::size_t>(joint)]; };
            if (!done[j] && ready(_to.parents[j]) && ready(_carrier[j])) {
                done[j] = 1;
                _order.push_back(static_cast<i32>(j));
            }
        }
        if (_order.size() == before) // carried by a joint below it: left to the rig
            _carrier.assign(n, -1);
    }
    std::vector<Quatf> align(n);
    _turn.resize(n);
    for (const i32 joint : _order) {
        const std::size_t j = static_cast<std::size_t>(joint);
        const i32 above = _carrier[j] >= 0 ? _carrier[j] : _to.parents[j];
        Quatf& turn = align[j];
        if (above >= 0 && !upright[j])
            turn = align[static_cast<std::size_t>(above)];
        if (parts[j] >= 0 && !upright[j] && _man.joints[static_cast<std::size_t>(parts[j])] >= 0) {
            const Part part = static_cast<Part>(parts[j]);
            // From a part to another: `to`'s, held as it is so far, and `from`'s.
            const auto way = [&](Part a, Part b, Vec3f& ours, Vec3f& theirs) {
                if (_body[a] < 0 || _body[b] < 0 || _man[a] < 0 || _man[b] < 0)
                    return false;
                ours = turn.rotate(_is.at(_body[b]) - _is.at(_body[a]));
                theirs = _facing.rotate(_was.at(_man[b]) - _was.at(_man[a]));
                return length(ours) > 0.0f && length(theirs) > 0.0f;
            };
            const auto across = [](Vec3f v, Vec3f axis) { return v - axis * dot(v, axis); };
            Vec3f ours{}, theirs{};
            if (part == Part::LeftFoot || part == Part::RightFoot) {
                // A sole is bound flat on the ground, however high its ankle: only which way it points is taken.
                turn = {};
                const Vec3f up = _body.facing.rotate({0, 1, 0});
                if (way(part, next(part), ours, theirs) && length(across(ours, up)) > 1e-4f * length(ours) &&
                    length(across(theirs, up)) > 1e-4f * length(theirs))
                    turn = rotation_between(across(ours, up), across(theirs, up));
            } else if (const Part end = limb_end(part); end != Part::Root && way(part, end, ours, theirs)) {
                turn = (rotation_between(ours, theirs) * turn).normalized();
                if (part == Part::LeftHand || part == Part::RightHand) {
                    // And the palm the same way round.
                    const Part index = next(part, 8), pinky = next(part, 17);
                    static_assert(static_cast<u32>(Part::LeftIndex1) - static_cast<u32>(Part::LeftHand) == 8 &&
                                  static_cast<u32>(Part::LeftPinky1) - static_cast<u32>(Part::LeftHand) == 17);
                    const Vec3f axis = normalize(theirs);
                    if (way(index, pinky, ours, theirs) && length(across(ours, axis)) > 0.1f * length(ours) &&
                        length(across(theirs, axis)) > 0.1f * length(theirs))
                        turn = (rotation_between(across(ours, axis), across(theirs, axis)) * turn).normalized();
                }
            }
        }
        _turn[j] = (turn * _is.turn[j]).normalized();
    }
    if (!human)
        return;
    // The two hip joints are at one place in any body, while the joint called hips is anywhere between them and the
    // belly: those are what follows `from`'s.
    _seat = seat_of(_body, _is.world);
    _on_seat =
        _is.turn[static_cast<std::size_t>(_body[Part::Hips])].conjugate().rotate(_is.at(_body[Part::Hips]) - _seat);
    // Standing so, its legs may reach less far down than as it was bound (legs apart): it is as much lower.
    f32 lower = 0.0f;
    for (const Part thigh : {Part::LeftUpperLeg, Part::RightUpperLeg}) {
        const Part shin = next(thigh), foot = next(thigh, 2);
        const auto matched = [&](Part p) { return _body[p] >= 0 && _man[p] >= 0 && link(_body[p]).from == _man[p]; };
        if (!matched(thigh) || !matched(shin) || !matched(foot))
            continue;
        const Vec3f upper = _is.at(_body[shin]) - _is.at(_body[thigh]),
                    rest = _is.at(_body[foot]) - _is.at(_body[shin]);
        _legs.push_back({thigh, align[static_cast<std::size_t>(_body[thigh])].rotate(upper),
                         align[static_cast<std::size_t>(_body[shin])].rotate(rest)});
        lower += dot(reach(_legs.back(), _was.world) - (upper + rest), _body.facing.rotate({0, 1, 0}));
    }
    if (!_legs.empty())
        _seat = _seat - _body.facing.rotate({0, 1, 0}) * (lower / f32(_legs.size()));
}

// Between rigs with the same joints, bound the same way, the keys are good as they are.
bool Fit::copied(const AnimClip3D& clip, AnimClip3D& out) const {
    for (std::size_t j = 0; j < _links.size(); ++j)
        if (const i32 s = _links[j].from; s >= 0 && _twins[static_cast<std::size_t>(s)] != static_cast<i32>(j))
            return false;
    for (std::size_t s = 0; s < clip.channels.size(); ++s)
        if (!clip.channels[s].translation.empty() || !clip.channels[s].rotation.empty())
            if (s >= _twins.size() || _twins[s] < 0)
                return false;
    for (std::size_t s = 0; s < _twins.size(); ++s) {
        if (_twins[s] < 0)
            continue;
        const std::size_t j = static_cast<std::size_t>(_twins[s]);
        if (s < clip.channels.size())
            out.channels[j] = clip.channels[s];
        // One that the clip leaves alone rests as it does there.
        const auto rest = [](auto& track, const auto& there, const auto& here) {
            if (track.empty() && !(there == here)) {
                track.times = {0.0f};
                track.values = {there};
            }
        };
        rest(out.channels[j].translation, _from.rest[s].translation, _to.rest[j].translation);
        rest(out.channels[j].rotation, _from.rest[s].rotation, _to.rest[j].rotation);
    }
    return true;
}

AnimClip3D Fit::made(const AnimClip3D& clip) const {
    AnimClip3D out;
    out.name = clip.name;
    out.duration = clip.duration;
    const std::size_t n = _links.size();
    out.channels.resize(n);
    if (copied(clip, out))
        return out;
    // At the clip's own keys, all joints'; along a curve also between them.
    std::vector<f32> times;
    bool steps = true;
    const auto add_times = [&](const auto& track) {
        if (track.empty())
            return;
        steps = steps && track.interpolation == Interpolation3D::Step;
        times.insert(times.end(), track.times.begin(), track.times.end());
        if (track.interpolation == Interpolation3D::CubicSpline)
            for (std::size_t k = 1; k < track.times.size(); ++k)
                for (f32 t = track.times[k - 1] + 1.0f / 30.0f; t < track.times[k]; t += 1.0f / 30.0f)
                    times.push_back(t);
    };
    for (const JointChannels3D& c : clip.channels) {
        add_times(c.translation);
        add_times(c.rotation);
    }
    std::ranges::sort(times);
    times.erase(std::unique(times.begin(), times.end(), [](f32 a, f32 b) { return b - a < 1e-4f; }), times.end());
    if (times.empty())
        times.push_back(0.0f);

    const bool human = _man && _body;
    const i32 hips = human ? _body[Part::Hips] : -1, root = human ? _body[Part::Root] : -1;
    Pose3D pose;
    std::vector<Mat4f> were, are(n);
    std::vector<Quatf> turns(n), bend(n);
    const auto see = [&](f32 time) {
        sample_clip(clip, _from, time, false, pose);
        compute_world_matrices(_from, pose, were);
    };
    const auto were_at = [&](i32 joint) { return place_of(were[static_cast<std::size_t>(joint)]); };
    // Root motion is taken from the root, so that goes as what carries the character in this clip does: the highest
    // joint over the hips that the clip moves or turns, on the ground. (In a file without a skin the armature's node is
    // over its root, and 3ds Max's Biped has a joint over the hips at their height, which sways with them.)
    i32 carrier = root >= 0 && link(root).from != _man[Part::Root] ? link(root).from : -1; // when told
    bool rooted = carrier >= 0;
    if (root >= 0 && !rooted) {
        const Vec3f up = _man.facing.rotate({0, 1, 0});
        const auto height = [&](i32 joint) { return dot(_was.at(joint), up); };
        const i32 top = _man[Part::Hips];
        f32 ground = height(top);
        for (const i32 joint : _man.joints)
            ground = joint >= 0 ? std::min(ground, height(joint)) : ground;
        const f32 tall = height(top) - ground;
        for (i32 s = _from.parents[static_cast<std::size_t>(top)]; s >= 0;
             s = _from.parents[static_cast<std::size_t>(s)]) {
            if (static_cast<std::size_t>(s) >= clip.channels.size() || height(s) - ground > 0.5f * tall)
                continue;
            const JointChannels3D& c = clip.channels[static_cast<std::size_t>(s)];
            const i32 over = _from.parents[static_cast<std::size_t>(s)];
            const Mat4f& place = over < 0 ? _from.root_transform : _was.world[static_cast<std::size_t>(over)];
            // (Exporters write keys for joints that keep still too.)
            const auto changes = [](const auto& track, const auto& alike) {
                const std::size_t each = track.interpolation == Interpolation3D::CubicSpline ? 3 : 1, first = each / 2;
                for (std::size_t k = first; k < track.values.size(); k += each)
                    if (!alike(track.values[k], track.values[first]))
                        return true;
                return false;
            };
            const bool goes = changes(
                c.translation, [&](Vec3f a, Vec3f b) { return length(place.apply_vector(a - b)) < 1e-3f * tall; });
            if (goes || changes(c.rotation, [](Quatf a, Quatf b) {
                    return std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) > 1.0f - 1e-6f;
                })) {
                carrier = s;
                rooted = goes;
            }
        }
    }
    // One that travels by its hips alone (Mixamo's) goes evenly, from its first place to its last.
    Vec3f travel{};
    if (root >= 0 && !rooted && clip.duration > 0.0f) {
        see(clip.duration);
        const Vec3f end = were_at(_man[Part::Hips]);
        see(0.0f);
        const Vec3f up = _body.facing.rotate({0, 1, 0});
        const Vec3f way = _facing.rotate(end - were_at(_man[Part::Hips])) * _size;
        travel = way - up * dot(way, up);
        if (length(travel) < 0.1f * length(_is.at(hips) - _is.at(root)))
            travel = {};
    }
    // A joint that is no part of a body and that the clip moves about (a prop, a tail on springs) is moved about too.
    std::vector<u8> moves(n, 0);
    std::vector<u8> parts(n, 0);
    if (human)
        for (const i32 joint : _body.joints)
            if (joint >= 0)
                parts[static_cast<std::size_t>(joint)] = 1;
    for (std::size_t j = 0; j < n; ++j) {
        const Link& l = _links[j];
        moves[j] = !parts[j] && l.from >= 0 && l.toward < 0 &&
                   static_cast<std::size_t>(l.from) < clip.channels.size() &&
                   !clip.channels[static_cast<std::size_t>(l.from)].translation.empty();
    }
    std::vector<Vec3f> theirs(_was.world.size()); // each joint's place in its parent, as bound
    for (std::size_t s = 0; s < theirs.size(); ++s) {
        const i32 parent = _from.parents[s];
        theirs[s] = (parent < 0 ? _from.root_transform : _was.world[static_cast<std::size_t>(parent)])
                        .inverse()
                        .apply(_was.at(static_cast<i32>(s)));
    }
    for (JointChannels3D& c : out.channels) {
        c.rotation.interpolation = c.translation.interpolation =
            steps ? Interpolation3D::Step : Interpolation3D::Linear;
        c.rotation.values.reserve(times.size());
        c.translation.values.reserve(times.size());
    }
    const Quatf ground = rotation_of(_to.root_transform);
    for (const f32 time : times) {
        see(time);
        const auto turned = [&](i32 joint) {
            const std::size_t s = static_cast<std::size_t>(joint);
            return (rotation_of(were[s]) * _was.turn[s].conjugate()).normalized();
        };
        // Its ankles are where `from`'s are, though its shins may be the longer part of its legs: so its feet are on
        // the ground when those are, and pass over it at their pace.
        for (const Leg& leg : _legs) {
            const i32 thigh = _body[leg.thigh], shin = _body[next(leg.thigh)];
            const auto now = [&](i32 joint) { return _facing * turned(link(joint).from) * _facing.conjugate(); };
            const Vec3f upper = now(thigh).rotate(leg.upper), lower = now(shin).rotate(leg.lower);
            const Vec3f ahead = now(hips).rotate(_body.facing.rotate({0, 0, 1}));
            const auto [a, b] = bones_to(reach(leg, were), upper, lower, ahead);
            bend[static_cast<std::size_t>(thigh)] = rotation_between(upper, a);
            bend[static_cast<std::size_t>(shin)] = rotation_between(lower, b);
        }
        for (const i32 joint : _order) {
            const std::size_t j = static_cast<std::size_t>(joint);
            const i32 parent = _to.parents[j];
            const Mat4f& above = parent >= 0 ? are[static_cast<std::size_t>(parent)] : _to.root_transform;
            const Quatf above_turn = parent >= 0 ? turns[static_cast<std::size_t>(parent)] : ground;
            const Link l = joint == root ? Link{carrier} : _links[j];
            JointPose3D p = _local[j];
            if (l.from >= 0) {
                const Quatf by = l.toward < 0 ? turned(l.from) : slerp(turned(l.from), turned(l.toward), l.share);
                turns[j] = (bend[j] * _facing * by * _facing.conjugate() * _turn[j]).normalized();
                p.rotation = (above_turn.conjugate() * turns[j]).normalized();
            } else {
                turns[j] = (above_turn * p.rotation).normalized();
            }
            std::optional<Vec3f> place; // in the model, when not at its bone's end
            if (joint == hips)
                place = _seat + _facing.rotate(seat_of(_man, were) - seat_of(_man, _was.world)) * _size +
                        turns[j].rotate(_on_seat);
            else if (joint == root && rooted)
                place = _is.at(root) + _facing.rotate(were_at(l.from) - _was.at(l.from)) * _size;
            else if (joint == root && clip.duration > 0.0f)
                place = _is.at(root) + travel * (time / clip.duration);
            else if (_carrier[j] >= 0)
                place = are[static_cast<std::size_t>(_carrier[j])].apply(_hold[j]);
            else if (moves[j]) {
                const std::size_t s = static_cast<std::size_t>(l.from);
                const i32 over = _from.parents[s];
                const Vec3f still =
                    (over < 0 ? _from.root_transform : were[static_cast<std::size_t>(over)]).apply(theirs[s]);
                place = above.apply(p.translation) + _facing.rotate(were_at(l.from) - still) * _size;
            }
            if (place)
                p.translation = above.inverse().apply(*place);
            are[j] = above * p.matrix();
            out.channels[j].rotation.values.push_back(p.rotation);
            out.channels[j].translation.values.push_back(p.translation);
        }
    }
    // What does not move needs one key, and none where the joint rests anyway.
    const f32 small = 1e-5f * std::max(1e-6f, length(_is.at(human ? hips : 0)));
    for (std::size_t j = 0; j < n; ++j) {
        const auto keep = [&](auto& track, const auto& rest, const auto& same) {
            const auto still = [&](const auto& with) {
                return std::ranges::all_of(track.values, [&](const auto& v) { return same(v, with); });
            };
            if (still(rest)) {
                track = {};
            } else if (const auto first = track.values.front(); still(first)) {
                track.times = {0.0f};
                track.values = {first};
            } else {
                track.times = times;
            }
        };
        keep(out.channels[j].rotation, _to.rest[j].rotation,
             [](Quatf a, Quatf b) { return std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) > 1.0f - 1e-7f; });
        keep(out.channels[j].translation, _to.rest[j].translation,
             [&](Vec3f a, Vec3f b) { return length(a - b) <= small; });
    }
    return out;
}

} // namespace

Result3D<AnimClip3D> retarget_clip(const AnimClip3D& clip, const Skeleton3D& from, const Skeleton3D& to,
                                   const RetargetOptions3D& options) {
    const auto fail = [&](const std::string& why) {
        return Result3D<AnimClip3D>{std::nullopt, {"retarget_clip(" + clip.name + "): " + why}};
    };
    for (const Skeleton3D* skeleton : {&from, &to})
        if (const Status3D status = skeleton->validate(); !status)
            return fail(diagnostics3d_text(status.diagnostics));
    const Fit fit{from, to, options};
    if (!fit.problem().empty())
        return fail(fit.problem());
    AnimClip3D made = fit.made(clip);
    made.gait = measure_gait(made, to);
    return result3d(std::move(made));
}

} // namespace kin
