#pragma once

#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace kin::gpu {

// Stay in the existing command buffer: external profilers can time nested
// operations without introducing submission splits or CPU/GPU waits.
struct PassMarker {
    SDL_GPUCommandBuffer* commands;
    PassMarker(SDL_GPUCommandBuffer* buffer, bool enabled, const char* name) : commands(enabled ? buffer : nullptr) {
        if (commands)
            SDL_PushGPUDebugGroup(commands, name);
    }
    ~PassMarker() {
        if (commands)
            SDL_PopGPUDebugGroup(commands);
    }
    PassMarker(const PassMarker&) = delete;
    PassMarker& operator=(const PassMarker&) = delete;
};

inline SDL_GPUSampleCount sample_count(u32 samples) {
    return samples >= 8   ? SDL_GPU_SAMPLECOUNT_8
           : samples >= 4 ? SDL_GPU_SAMPLECOUNT_4
           : samples >= 2 ? SDL_GPU_SAMPLECOUNT_2
                          : SDL_GPU_SAMPLECOUNT_1;
}

inline constexpr SDL_GPUTextureFormat pick_format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT; // position, id
// Ambient occlusion: the pre-pass's world normals (octahedral, two floats), and the result.
inline constexpr SDL_GPUTextureFormat ao_normal_format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
inline constexpr SDL_GPUTextureFormat ao_format = SDL_GPU_TEXTUREFORMAT_R8G8_UNORM; // full/detail AO
inline constexpr SDL_GPUTextureFormat contact_format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
inline constexpr u64 ao_chain_min_pixels =
    1'500'000; // the linear depth chain pays from about 1080p up (1280 x 720 is 0.92 M, 1920 x 1080 2.07 M)
inline constexpr u32 ao_chain_levels = 5; // the occlusion's linear depth chain
inline constexpr SDL_GPUTextureFormat hiz_format =
    SDL_GPU_TEXTUREFORMAT_R32_FLOAT; // the depth pyramid (Lod3D::occlusion)
inline constexpr u32 max_lights = 16;
// The light grid (the light variants'): at most this many point and as many spot lights a frame, each fragment looping
// over those of its cell only, a tile of grid_tile pixels by one of grid_slices slices of view depth (a slice farther
// than the last by a constant ratio, from grid_near). The fixed blocks (frame.lights, locals.spots: the plain and
// custom shaders, the overlay, particles) keep the 16 strongest of each.
inline constexpr u32 max_grid_lights = 256;
inline constexpr u32 grid_tile = 64;
inline constexpr u32 grid_slices = 32;
inline constexpr f32 grid_near = 0.1f;
static_assert(2 * max_grid_lights == LightGridLists::max_lights);

// The sky's and the fog's (kin_sky.inc.glsl's KinSky and kin_fog.inc.glsl's KinFog, vec4s all, so no padding to get
// wrong).
struct AtmosphereUniforms {
    f32 sun[4];    // toward the sun (unit), its light above the atmosphere
    f32 shape[4];  // Mie's optical depth at the zenith, its anisotropy, the sky's intensity, the moon's light
    f32 ground[4]; // the ground's colour
    f32 moon[4];   // toward the moon (unit)
    f32 night[4];  // the night sky's own light
};
static_assert(sizeof(AtmosphereUniforms) == 80);
struct FogParamUniforms {
    f32 colour[4];  // the fixed colour, 1 to take it from the sky
    f32 density[4]; // per unit of distance, the height fog's at its base, its fall-off, the base height
    f32 limits[4];  // the start, the greatest opacity, the sun's in-scattering and its anisotropy
    f32 view[4];    // 1 for an orthographic camera, 1 for a custom shader's, 1 to read the fog's sunlit share (fog_sun)
};
static_assert(sizeof(FogParamUniforms) == 64);
// fog_sun.comp's Params.
struct FogSunUniforms {
    f32 to_world[16];
    f32 unproject_xy[4];
    f32 unproject_zw[4];
    f32 sizes[4];
    f32 eye[4];
    f32 forward[4]; // w: the sun's shadows' strength
    FogParamUniforms fog;
    f32 shadow_matrix[4 * 16];
    f32 cascade_end[4];
    f32 cascade_bias[4];
    f32 shadow[4];    // cascades, the view depth the shadows reach, the walk's offset this frame, steps
    f32 sun[4];       // toward the sun (fog_sun_apply.frag's)
    f32 sun_light[4]; // its light
    f32 cloud_map[4]; // the clouds' shadow (kin_cloud_shadow's map and toward; toward.w 0: none)
    f32 cloud_toward[4];
};
static_assert(sizeof(FogSunUniforms) == 576);

// fog_volume_apply.frag's.
struct FogVolumeApplyUniforms {
    f32 to_world[16];
    f32 unproject_xy[4];
    f32 unproject_zw[4];
    f32 sizes[4];
    f32 forward[4]; // w: the volume's depth
    f32 cells[4];   // w: 1 when the volume holds the sun's in-scattering
    f32 eye[4];
    f32 sun[4];
    f32 sun_light[4];
    FogParamUniforms fog;
};
static_assert(sizeof(FogVolumeApplyUniforms) == 256);
// Scene3D::clouds: kin_clouds.inc.glsl's KinClouds (vec4s all).
struct CloudParamUniforms {
    f32 layer[4];         // the base, the top, 1 / 2R, the farthest distance
    f32 scales[4];        // 1 / the shape's tile, the detail's, the coverage map's; erosion
    f32 cover[4];         // coverage, kind, a full cloud's extinction, the most samples
    f32 shape_offset[4];  // w: samples toward the light
    f32 detail_offset[4]; // w: times the ambient light
    f32 phase[4];         // forward g, backward g, the backward's share, each octave's share
    f32 light[4];         // toward the light; w: 1 the sun through the atmosphere
    f32 light_color[4];   // w: the walk toward it
    f32 ambient_top[4];
    f32 ambient_bottom[4]; // w: 1 with the atmosphere's air in front
    f32 sun_light[4];      // w: 1 with the fog
};
static_assert(sizeof(CloudParamUniforms) == 176);

// clouds_apply.frag's.
struct CloudApplyUniforms {
    f32 inverse_view_projection[16];
    f32 view_projection[16];
    f32 eye[4];
    f32 target[4];
};
static_assert(sizeof(CloudApplyUniforms) == 160);

// mesh_light.frag's block (kin_material.inc.glsl's LocalLights), pushed in slot 2 (slot 3 with the fog): all vec4s and
// mat4s, std140 with no padding to get wrong.
struct LocalLightUniforms {
    f32 counts[4]; // spot lights, the moon's cascades, the moon's strength, the sun's
    f32 local[4];  // 1 / the local array's side
    f32 moon[4];   // a texel of the moon's map (uv)
    f32 moon_matrix[max_shadow_cascades * 16];
    f32 moon_bias[max_shadow_cascades * 4]; // per cascade: depth bias, normal offset
    f32 moon_end[4];
    f32 moon_blend[4];
    f32 spots[max_spot_lights * 16];
    f32 point_shadow[max_lights * 4];
    // The local maps (kin_local_lights.inc.glsl): a spot's map's matrix; each shadowed light's numbers (the spots' by
    // slot, then the point lights'); each map's place in the array; each cube's light (its faces are derived from it).
    f32 local_matrix[max_spot_shadow_maps * 16];
    f32 local_a[(max_spot_shadow_maps + max_point_shadow_maps) * 4];
    f32 local_b[(max_spot_shadow_maps + max_point_shadow_maps) * 4];
    f32 local_c[max_local_shadow_layers * 4]; // per map: its corner in its layer (uv), its layer
    f32 local_p[max_point_shadow_maps * 4];   // per cube: the light's position, its faces' half angle's tangent
};
// SDL_GPU binds at most 4 KiB of a uniform block (MAX_UBO_SECTION_SIZE).
static_assert(sizeof(LocalLightUniforms) <= 4096);

// What picks a copy's level of detail (Scene3D::lod) for one scene's camera.
struct LodView {
    bool on = false;
    i32 force = -1;
    bool orthographic = false;
    f32 pixels = 1.0f;   // the error allowed on the screen
    f32 per_unit = 1.0f; // pixels a world unit spans: at one unit's distance (perspective), or anywhere (orthographic)
    Vec3f eye{}, forward{};
};

inline void put(f32* out, Vec3f v, f32 w) {
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
    out[3] = w;
}
inline void put_color(f32* to, LinearRgb color, f32 w) {
    to[0] = color.r;
    to[1] = color.g;
    to[2] = color.b;
    to[3] = w;
}

inline void fill_atmosphere(AtmosphereUniforms& a, const Sky3D& sky, Vec3f sun_direction) {
    const Vec3f sun = length_squared(sun_direction) > 0.0f ? normalize(sun_direction) : Vec3f{0.0f, 1.0f, 0.0f};
    const Vec3f moon =
        length_squared(sky.moon_direction) > 0.0f ? normalize(sky.moon_direction) : Vec3f{0.0f, 1.0f, 0.0f};
    put(a.sun, sun, sky.sun_intensity);
    put(a.shape,
        {sky_model::mie_per_turbidity * std::clamp(sky.turbidity, 1.0f, 20.0f), sky_model::mie_anisotropy,
         sky.intensity},
        sky.moon ? std::max(sky.moon_light, 0.0f) : 0.0f);
    put_color(a.ground, sky.ground_color, 0.0f);
    put(a.moon, moon, 0.0f);
    put_color(a.night, sky.night_color, 0.0f);
}

// `colour_from_sky` takes the procedural atmosphere's colour; under SkyMode3D::Image's panorama the fixed colour stands
// in, in every pass alike (the particles' fog is made per vertex, where the panorama cannot be read), as in
// kin::fog_color.
inline void fill_fog(FogParamUniforms& f, const Fog3D& fog, const Sky3D& sky, bool orthographic) {
    put_color(f.colour, fog.colour, fog.colour_from_sky && sky.mode == SkyMode3D::Procedural ? 1.0f : 0.0f);
    put(f.density, {std::max(fog.density, 0.0f), std::max(fog.height_density, 0.0f), fog.height_falloff},
        fog.base_height);
    put(f.limits, {std::max(fog.start, 0.0f), std::clamp(fog.max_opacity, 0.0f, 1.0f), std::max(fog.sun_scatter, 0.0f)},
        std::clamp(fog.sun_anisotropy, -0.95f, 0.95f));
    put(f.view, {orthographic ? 1.0f : 0.0f, 0.0f, 0.0f}, 0.0f);
}

// A depth target cleared to the far plane (reverse Z: 0), whose stencil is not used.
inline SDL_GPUDepthStencilTargetInfo depth_target(SDL_GPUTexture* texture, SDL_GPUStoreOp store_op, bool cycle = false,
                                                  u32 layer = 0) {
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = texture;
    depth.layer = static_cast<Uint8>(layer);
    depth.clear_depth = 0.0f;
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.store_op = store_op;
    depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    depth.cycle = cycle;
    return depth;
}

// Two primary outputs of one size, with optional reconstruction confidence metadata.
inline bool compute_pass_two(SDL_GPUCommandBuffer* commands, SDL_GPUComputePipeline* pipeline, const GpuTexture& first,
                             const GpuTexture& second, std::span<const SDL_GPUTextureSamplerBinding> inputs,
                             const void* uniforms, u32 bytes, Vec2i part = {}, const GpuTexture* metadata = nullptr) {
    const std::array<SDL_GPUStorageTextureReadWriteBinding, 3> outputs{
        SDL_GPUStorageTextureReadWriteBinding{.texture = first.handle(), .mip_level = 0, .layer = 0, .cycle = false},
        SDL_GPUStorageTextureReadWriteBinding{.texture = second.handle(), .mip_level = 0, .layer = 0, .cycle = false},
        SDL_GPUStorageTextureReadWriteBinding{
            .texture = metadata ? metadata->handle() : nullptr, .mip_level = 0, .layer = 0, .cycle = false}};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, outputs.data(), metadata ? 3 : 2, nullptr, 0);
    if (!pass) {
        return false;
    }
    SDL_BindGPUComputePipeline(pass, pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), static_cast<u32>(inputs.size()));
    SDL_PushGPUComputeUniformData(commands, 0, uniforms, bytes);
    const u32 w = part.x > 0 ? static_cast<u32>(part.x) : first.width(),
              h = part.y > 0 ? static_cast<u32>(part.y) : first.height();
    SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

// The compute shaders' way back from a depth to a view-space position (see gtao.comp): the
// inverse projection's entries. A projection has no skew, so x and y over w follow from ndc.x
// and ndc.y alone.
struct Unprojection {
    f32 xy[4]; // a, b, c, d
    f32 zw[4]; // e, f, g, h
};

inline Unprojection unproject_coefficients(const Mat4f& projection) {
    const Mat4f inverse = projection.inverse();
    return {{inverse.at(0, 0), inverse.at(1, 1), inverse.at(0, 3), inverse.at(1, 3)},
            {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)}};
}

// What render()'s stages share. Filled in the order they run: setup_frame,
// fit_sun_shadow, choose_point_lights, choose_local_lights, cull_and_upload, order_draws, begin_commands,
// then the passes.
struct GpuRenderer3D::FrameCtx {
    FrameCtx(GpuView3D* v, const Scene3D& s, RenderDebugStats3D& st) : view(v), scene(s), stats(st) {}
    GpuView3D* view;
    GpuPreparedScene3D* prepared = nullptr;
    bool geometry_only = false, surface_only = false, public_shadow = false, public_local = false;
    bool portal_shadow_pass = false;
    PortalSunPlan portal_sun;
    SurfaceStage3D surface_stage = SurfaceStage3D::All;
    const GpuTexture* particle_depth = nullptr;
    const GpuTexture* sun_depth = nullptr;
    u32 sun_size = 0, sun_layers = 0;
    const GpuTexture* surface_depth = nullptr;
    const GpuTexture* local_depth = nullptr;
    u64 input_signature = 0;
    const Scene3D& scene;
    RenderDebugStats3D& stats;

    // The camera, and the overlay's (null without one).
    f32 aspect = 1.0f;
    std::array<const Scene3D*, 2> scenes{};
    std::array<Mat4f, 2> view_projections{}; // exact
    std::array<Mat4f, 2> drawn{};            // with the temporal anti-aliasing's jitter
    std::array<GpuFrustum, 2> frustums{};
    std::array<GpuFrustum, 2> whole_frustums{}; // without the clip plane: for draws it does not cut (DrawClip3D)
    bool sun_shines = false;
    bool decals = false; // Scene3D::decals to draw (they need the pre-pass)
    bool contact_wanted =
        false; // contact shadows asked for, with a sun that shines and casts (sun_shadow_strength > 0)

    // Temporal anti-aliasing for this frame (off where the device or the targets cannot do it).
    bool taa = false;
    bool temporal = false; // the frames are averaged (taa, and not only its velocity for motion blur)
    bool taa_reset = false;
    bool taa_reactive = false;
    bool shadow_history = false; // selected lit receivers actually consume content revisions
    bool mesh_coverage = false;
    u64 coverage_key = 1469598103934665603ull;
    u64 shadow_revision = 0;
    bool shadow_changed = false;
    Vec2f jitter{};
    Mat4f main_projection; // what the pre-pass's compute unprojects with: the camera's, jittered with temporal
                           // anti-aliasing

    // The sun's shadow: one map over the area, or a plan of cascades.
    bool sun_shadow_cached = false;
    // The sun's single map is the same whichever camera draws it (Lights3D::cache_shadows, one cascade, no levels of
    // detail): every caster in the light's view is drawn into it, not only those whose shadow reaches this camera's, so
    // that the views of a frame (a mirror's, a split screen's) and a camera that moves keep the map cached.
    bool sun_shared = false;
    // Baked probes taken once a copy this render (Scene3D::baked_probes_per_copy), for copies no larger than this.
    bool probe_copies = false;
    f32 probe_limit = 0.0f;
    bool shadows = false;
    u32 cascades = 0; // the maps to draw
    Mat4f light_vp{};
    GpuFrustum light_frustum{};
    f32 texel_world = 0.0f, depth_range = 1.0f;
    ShadowCascades3D plan; // with more than one
    std::array<GpuFrustum, max_shadow_cascades> cascade_frustums{}, slice_frustums{};

    std::vector<std::pair<f32, const PointLightSource3D*>> chosen;
    // Spot lights and the shadows of lights that are not the sun (P3b). `spots`: indices into Lights3D::spots of those
    // used. `lights_variant`: the main pass uses the light shaders. `lu`: their block for the scene's own space.
    // `moon_*`: the fill light's cascades (a single map is one cascade). The joints are uploaded for the frame (the
    // local views' skinned casters).
    std::vector<u32> spots;
    bool lights_variant = false;
    // The scene's baked lighting (Scene3D::baked_lighting) where its variants are made: Baked lights not drawn, lit
    // stock draws reading it (baked_variant).
    const GpuBakedLighting3D* baked = nullptr;
    // The light grid: possible (the light variants made, Scene3D::debug.light_grid), and then every point and spot
    // light in view is chosen (up to max_grid_lights each) and build_light_grid lists them by cell. Their shadows'
    // layers (-1: none), as ctx.chosen and ctx.spots. The grid's slicing, for the frame block.
    bool grid_possible = false;
    std::vector<f32> point_layers, spot_layers;
    std::array<u32, 3> grid_tiles{}; // across, down, slices
    u32 grid_cells = 0;
    f32 grid_scale = 0.0f;
    LocalLightUniforms lu{};
    u32 moon_cascades = 0;
    ShadowCascades3D moon_plan;
    bool joints_uploaded = false;
    u32 joint_total = 0;
    std::array<u32, 2> joint_base{};
    GpuEnvironment3D* environment = nullptr; // null: the hemisphere ambient
    // The reflection array (prepare_reflections; null: none) and the probes' records the light variants read.
    const GpuTexture* reflections = nullptr;
    u32 probe_count = 0;
    std::array<f32, max_reflection_probes3d * 24> probe_records{};
    bool sky_env_used =
        false; // `environment` is the sky's own (Lights3D::sky_lights_scene): in world space, no rotation
    // The sky and the fog (P3a): asked for and possible; `sky_pass` once the image sky's environment is known to be
    // there.
    bool sky = false;
    bool sky_pass = false;
    bool fog = false;

    // Recording.
    SDL_GPUCommandBuffer* commands = nullptr;
    SDL_GPUBuffer* storage = nullptr;                // the instances
    SDL_GPUBuffer* previous_storage = nullptr;       // last frame's matrices (temporal anti-aliasing)
    SDL_GPUBuffer* joints = nullptr;                 // skinned copies: the joint matrices,
    SDL_GPUBuffer* joint_offsets = nullptr;          // and each copy's first
    SDL_GPUBuffer* previous_joints = nullptr;        // with temporal anti-aliasing: last frame's joint matrices
    SDL_GPUBuffer* previous_joint_offsets = nullptr; // and where each copy's start in them
    bool overlaid = false;                           // the overlay has draws in view
    bool occluded = false;       // the world has ambient occlusion this render (set before it is drawn)
    bool contacted = false;      // and contact shadows
    bool velocity_drawn = false; // the pre-pass (or the main pass) began, so _ao_normals holds this frame's velocity
    bool geometry_ready = false; // every geometry subpass completed
    bool prepass_ran = false;    // the depth and normal pre-pass began this render
    bool fog_sun_wanted = false; // Fog3D::sun_shadows asks for the fog's sunlit share (which needs the pre-pass)
    bool ssr_wanted = false;     // Scene3D::ssr asks for screen-space reflections (which need the pre-pass)
    bool ssr = false;            // and this frame's trace is there for the main pass
    bool fog_sun = false;        // and it was walked this render (fog_sun): the main pass leaves the sun's out
    FogSunUniforms fog_sun_uniforms{}; // what fog_sun walked with, for fog_sun_apply
    bool fog_volume_wanted = false;    // Fog3D::volumetric asks for the lights' light in the fog (and the pre-pass)
    bool fog_volume = false;           // and it was lit this render (fog_volume): fog_volume_apply adds it
    bool fog_sun_applied = false;      // the fog's sunlight was added in the main pass, before the overlay
    bool fog_volume_applied = false;   // in the main pass, before the blended draws (else after it)
    bool fog_volume_sun = false; // with the sun's in-scattering (the main pass, the sky and particles leave it out)
    FogVolumeApplyUniforms fog_volume_uniforms{};
    bool clouds_ready = false; // their noise and shadow made (clouds): clouds_trace walks them after the pre-pass
    bool clouds = false;       // Scene3D::clouds were walked this render: clouds_apply draws them in the main pass
    CloudApplyUniforms clouds_uniforms{};
    CloudParamUniforms cloud_params{};     // the clouds' block (make_cloud_params, once a render)
    AtmosphereUniforms cloud_atmosphere{}; // and the atmosphere they are lit through
    bool cloud_params_made = false;
    // The fog as the clouds leave it (fog_under_clouds): the sky it takes its colour from, veiled toward the clouds'
    // light by the share they cover, and its sun's in-scattering dimmed by it. The scene's own without clouds.
    Sky3D fog_sky{};
    Fog3D fog_look{};
    bool cloud_shadow_wanted = false; // Clouds3D::shadows asks for the clouds' shadow (and the pre-pass)
    bool cloud_map = false;           // its map was made this render (cloud_map_at, cloud_toward say where)
    bool cloud_shadowed = false;      // and laid on what the pre-pass drew (view->_cloud_screen, for uContactShadow)
    f32 cloud_map_at[4]{};
    f32 cloud_toward[4]{};
    bool main_velocity = false;        // the main pass writes the velocity (taa with nothing else to need a pre-pass)
    const GpuTexture* shown = nullptr; // the picture after the temporal resolve
    std::array<LodView, 2> lod{};      // Scene3D::lod's choosing, for the scene and the overlay
    bool gpu_clusters = false;         // clustered meshes are cut in compute this render
    bool occlusion =
        false; // Lod3D::occlusion: the cut runs in two passes (the first drawn before the pyramid is built)
    bool occlusion_said =
        false; // the cut turned it off for a reason of its own (nothing to test, or too many clusters)
    bool occlusion_second = false; // and the second is recorded
    bool occlusion_tests =
        false; // the second pass tests against a pyramid (else it keeps every cluster the first pass did not draw)
    // Particles (P3c): some batch is soft (the pre-pass is made for its depth), and there are batches to draw in the
    // main pass.
    bool soft_particles = false;
    bool particles = false;
    bool gi = false;          // the view has a GI scene for this render (Scene3D::global_illumination)
    bool gi_lit = false;      // and its probes light the scene (the light variants read them)
    bool gi_resolved = false; // and their light on what the pre-pass drew was read (gi_resolve)
    // For the motion blur: last frame's camera (world to clip, no jitter), and whether this frame's resolve had a
    // velocity and a history to go with it (not the first frame, nor after a reset); whether it ran this render.
    Mat4f blur_before{};
    bool blur_velocity = false;
    bool blurred = false;
    // The temporal anti-aliasing this frame runs with: the scene's, or (motion blur without it) one with no jitter and
    // no history, only for the velocity.
    TemporalAA3D taa_settings{};
    // Depth of field: asked for and possible (a perspective camera, a float picture, a depth to read); whether the
    // pre-pass runs for its depth (no temporal anti-aliasing, whose main-pass depth it reads otherwise); whether it
    // ran.
    bool dof_wanted = false;
    bool dof_prepass = false;
    bool focused = false;
    // Subsurface scattering: scattering materials in view of a float picture (the pre-pass runs for it); the profiles'
    // radii this render (subsurface_profile); whether this main_pass is the subsurface pass, and the frame uniform's
    // part (kin_subsurface_keep: 0 all, 1 the main pass's split, 2 the subsurface pass); whether the spread is ready.
    bool sss_wanted = false;
    std::array<LinearRgb, 16> sss_profiles{};
    u32 sss_profile_count = 0;
    bool subsurface_pass = false;
    u32 subsurface_mode = 0;
    bool sss_scattered = false;
};

} // namespace kin::gpu
