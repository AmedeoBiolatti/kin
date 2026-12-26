#pragma once

#include <kin/core/types.hpp>

namespace kin {

struct ResourceGraphDesc;
struct CompiledResourceGraph;

// Portable template, also available before a view is rendered. The last native frame's
// concrete recipe and its CPU timings are in RenderDebugStats3D.
inline constexpr u32 frame_graph_passes3d = 18;
inline constexpr u32 max_frame_graph_passes3d = frame_graph_passes3d + 4; // screen space, filter, bloom, exposure
const ResourceGraphDesc& stock_frame_graph3d();

} // namespace kin
