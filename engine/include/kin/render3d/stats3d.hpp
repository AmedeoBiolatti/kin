#pragma once

#include <array>
#include <cstddef>
#include <kin/core/types.hpp>
#include <span>

namespace kin {

// What a scene or its view can ask for and not get (RenderStats3D::inactive).
enum class Feature3D : u8 {
    SunShadows,
    LocalShadows,
    ContactShadows,
    SkyLight,
    FogSkyColor,
    FogSunShadows,
    VolumetricFog,
    Clouds,
    AmbientOcclusion,
    Reflections,
    GlobalIllumination,
    AreaLightInterleave,
    Subsurface,
    Decals,
    TemporalAntiAliasing,
    TemporalUpscaling,
    MotionBlur,
    DepthOfField,
    LensFilmGrade,
    Glow,
    AutoExposure,
    LevelsOfDetail,
    OcclusionCulling,
    Count
};

// A feature asked for that a render leaves out, and why: what else it needs. `why` is static text.
struct FeatureNote3D {
    Feature3D feature{};
    const char* why = "";
};
// At most one note a feature.
struct FeatureNotes3D {
    std::array<FeatureNote3D, static_cast<std::size_t>(Feature3D::Count)> notes{};
    u32 count = 0;
    std::span<const FeatureNote3D> all() const { return {notes.data(), count}; }
};
static_assert(static_cast<u32>(Feature3D::Count) <= 32, "RenderStats3D::inactive_features");

// Last render's game-facing summary. Reading it never waits for the GPU.
// Counts cover the main scene and its overlay unless stated otherwise.
struct RenderStats3D {
    u32 draws = 0;     // main-pass draw calls (including indirect calls)
    u32 instances = 0; // main-pass mesh copies submitted after CPU culling
    u32 culled = 0;    // mesh copies rejected by CPU view culling
    u64 triangles = 0; // main-pass triangles known to the CPU
    // GPU cluster cuts contribute only with explicit debug readback. False
    // means triangles is a partial count, not an estimate or a complete total.
    bool triangles_complete = true;
    f64 cpu_ms = 0.0;                                              // CPU recording time; excludes present/GPU execution
    u32 samples = 0;                                               // effective MSAA samples (1 with temporal AA)
    u32 lights = 0, spots = 0;                                     // point/spot lights selected for the view
    u32 shadow_draws = 0, shadow_casters = 0, shadow_cascades = 0; // sun maps drawn
    bool shadow_cached = false;                                    // sun maps reused without drawing
    u32 skinned_copies = 0, skinned_draws = 0;
    u32 particles_drawn = 0, particles_dropped = 0;
    u32 pipelines_made = 0; // first-use work; warm_up() avoids these hitches
    // Reported feature-target/local-shadow allocations only, not total VRAM.
    u64 feature_bytes = 0, local_shadow_bytes = 0;
    // What the scene and the view asked for that this render left out (a failed one too), a bit a Feature3D: an option
    // that another option switches off, or that the device cannot do. Renderer3D::inactive() says why.
    u32 inactive_features = 0;
    bool inactive(Feature3D feature) const { return (inactive_features >> static_cast<u32>(feature)) & 1u; }
};

} // namespace kin
