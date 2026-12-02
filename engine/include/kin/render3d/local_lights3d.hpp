#pragma once

// Spot lights and the shadows of lights that are not the sun (docs/3d_plan.md, P3b), the maths apart from the GPU so
// that it can be tested: the cone's falloff (the CPU twin of mesh.frag's), the view a spot's or a point light's shadow
// map is drawn from, how important a light is to the picture, and which lights hold the few shadow maps (with a
// hysteresis).

#include <kin/core/math3d.hpp>
#include <kin/core/types.hpp>
#include <kin/render3d/scene3d.hpp>
#include <span>
#include <vector>

namespace kin {

constexpr u32 max_spot_lights = 16;      // spot lights a frame (as Lights3D::points' 16)
constexpr u32 max_spot_shadow_maps = 8;  // Lights3D::max_shadowed_spots is clamped to this
constexpr u32 max_point_shadow_maps = 8; // Lights3D::max_shadowed_points is clamped to this
constexpr u32 cube_faces = 6;
// The maps of a frame: a spot's, then six a point light's. Renderer3D::render_local_shadows draws each into a layer of
// its own; the renderer's own array packs them, several to a layer when they are smaller than its side.
constexpr u32 max_local_shadow_layers = max_spot_shadow_maps + cube_faces * max_point_shadow_maps;
// A map's guard band: the view reaches this many texels past the cone's edge (or a cube face's), so that the filter's
// taps at the edge read the map and not the clamp.
constexpr f32 shadow_guard_texels = 2.0f;
// How much more important a light that held a shadow map last frame is taken to be, against one that did not.
constexpr f32 shadow_hysteresis = 1.5f;

// A cone as the shader holds it: the unit axis, the cosine of the outer angle and 1 / (cos inner - cos outer).
struct SpotCone3D {
    Vec3f axis{0.0f, -1.0f, 0.0f};
    f32 cos_outer = 0.0f;
    f32 cos_inner = 1.0f;
    f32 scale = 1.0f;
};

SpotCone3D spot_cone(const SpotLightSource3D& light);
// The cone's angular term for the cosine of the angle between its axis and the way to the surface point: 0 at and
// beyond the outer angle, 1 at and within the inner one, between, the square of the linear step in the cosine (glTF's).
f32 spot_cone_factor(const SpotCone3D& cone, f32 cos_angle);
// What a surface point is lit by, as a multiple of the light's colour (before the cosine of the surface's angle and the
// BRDF): the radius's window, the inverse square (at least the light's size), and the cone. The CPU twin of mesh.frag.
f32 spot_attenuation(const SpotLightSource3D& light, Vec3f point);
f32 point_attenuation(Vec3f position, f32 radius, f32 size, Vec3f point);

// A sphere that holds all the light of a spot (its cone out to its radius): for the view's culling and the importance.
void spot_bounding_sphere(const SpotLightSource3D& light, Vec3f& centre, f32& radius);

// The view a shadow map is drawn from (reverse Z, as the camera's and the sun's), and what the shader needs of it.
struct LocalShadowView3D {
    Mat4f view_projection{};
    f32 tan_half =
        1.0f; // the half angle's tangent, guard band included (a texel at distance d is 2 d tan_half / resolution)
    f32 near_plane = 0.05f;
    f32 far_plane = 10.0f;
};
// The view a spot light's map (`resolution` texels a side) is drawn from: from its position along its axis, a cone
// of the outer angle and the guard band. Distances are metres; see the light's shadow_distance and shadow_near_plane.
LocalShadowView3D spot_shadow_view(const SpotLightSource3D& light, u32 resolution);
// The far plane of a spot's or point light's map: its shadow distance, or the radius (never beyond it).
f32 local_shadow_far(f32 shadow_distance, f32 radius);
// One face (0 +x, 1 -x, 2 +y, 3 -y, 4 +z, 5 -z) of a point light's cube map.
LocalShadowView3D cube_face_view(const PointLightSource3D& light, u32 face, u32 resolution);
// The face a direction from the light falls in: the axis it is longest along, 2 * axis + (1 if negative).
u32 cube_face_of(Vec3f direction);

// How much a light matters to this picture: its intensity (the brightest component) times its reach (the radius) times
// the share of the view it fills (the square of its bounding sphere's angular radius over a right angle, at most 1;
// 1 from inside the sphere). For the choice of which lights get a shadow map.
f32 shadow_importance(f32 intensity, f32 reach, Vec3f centre, f32 sphere_radius, Vec3f eye);

// Which requests hold the slots, across frames. `key` names a light (0 is not a name); a light that holds a slot keeps
// it while it is among the most important `slots.held.size()` (its importance counted `hysteresis` times over); a
// light not chosen keeps its slot until a newcomer finds none free (ShadowSlots3D::asked), for at most `keep`.
// Deterministic: ties go to the first request.
struct ShadowSlots3D {
    std::vector<u64> held; // by slot, 0: free
    // By slot, the call that last chose its holder (assign_shadow_slots' count, `calls`): a light no call asks for
    // keeps its slot (and its cached map) until a newcomer finds no free slot and takes the one asked for longest ago,
    // so that views taking turns that ask for different lights do not take each other's.
    std::vector<u64> asked;
    u64 calls = 0;
    // The clock `asked` and `keep` count in: the caller's (a frame number, set before each call: every view of a frame
    // asks within it), or with 0 the calls themselves.
    u64 now = 0;
    // A holder not chosen for this long frees its slot (a light gone from every view does not keep its map, and the
    // array's place, for ever).
    u32 keep = 60;
};
struct ShadowRequest3D {
    u64 key = 0;
    f32 importance = 0.0f;
};
// Fills `slot_of` with each request's slot, -1 for those not chosen.
void assign_shadow_slots(ShadowSlots3D& slots, std::span<const ShadowRequest3D> requests, f32 hysteresis,
                         std::vector<i32>& slot_of);

} // namespace kin
