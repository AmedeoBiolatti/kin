#pragma once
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
    Occluders,
    OverlayVelocity,
    Subsurface,
    CloudsTrace,
    Main,
    FogSun,
    TemporalResolve,
    DepthOfField,
    MotionBlur,
    Picking,
    Output
};

struct FrameOperation3D {
    FrameStage3D stage;
    std::string marker;
};

struct FramePlan3D {
    std::shared_ptr<const CompiledResourceGraph> graph;
    std::vector<FrameOperation3D> operations;
    f64 compile_ms = 0;
    bool prepare();
};

} // namespace kin::detail
