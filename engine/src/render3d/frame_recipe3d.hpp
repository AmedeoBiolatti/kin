#pragma once
#include <array>
#include <kin/render3d/frame_graph3d.hpp>
#include <kin/renderer/resource_graph.hpp>
#include <memory>

namespace kin::detail {

enum class FrameStage3D : u8 {
    Clusters,
    LocalShadows,
    GiScene,
    GiProbes,
    SunShadow,
    Clouds,
    Prepass,
    ScreenSpace,
    Occluders,
    OverlayVelocity,
    Subsurface,
    CloudsTrace,
    Main,
    FogSun,
    CameraFilter,
    TemporalResolve,
    DepthOfField,
    MotionBlur,
    Picking,
    Bloom,
    Exposure,
    Output
};

struct FrameOperation3D {
    FrameStage3D stage;
    std::string marker;
};

// Structural choices only. Time, camera and the contents of history are per-frame inputs.
struct FrameConfig3D {
    Vec2i size{};
    bool linear = false, bloom = false, exposure = false;
    bool custom_bloom = false, filter = false, before_temporal = false;
    bool geometry = false;
    Vec2i shading{};
    bool velocity = false;
    bool gi = false, ssr = false, fog_volume = false;
    bool shadow_cache = false, borrowed_gi = false, clouds = false;
    TextureFormat depth = TextureFormat::Depth32Float;
    bool operator==(const FrameConfig3D&) const = default;
};

struct FrameVariant3D {
    FrameConfig3D config;
    std::shared_ptr<const CompiledResourceGraph> graph;
    std::vector<FrameOperation3D> operations;
    u32 bloom_scratch_slot = graph_no_slot;
};

// Keep the last two structural choices at the current resolution. No per-frame bindings live here.
class FramePlan3D {
public:
    const FrameVariant3D& current() const { return _variants[_active]; }
    bool prepare(const FrameConfig3D& requested, bool reference = false);
    bool reused = false;
    f64 compile_ms = 0;

private:
    std::array<FrameVariant3D, 2> _variants;
    u32 _active = 0;
};

} // namespace kin::detail
