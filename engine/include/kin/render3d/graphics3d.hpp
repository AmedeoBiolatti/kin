#pragma once

#include <kin/render3d/stats3d.hpp>
#include <optional>
#include <string_view>

namespace kin {

class JsonWriter;
class Renderer3D;
class Scene3D;
class View3D;
struct RendererCapabilities3D;
struct SceneEnvironment3D;
struct ViewOptions3D;

enum class GraphicsPreset3D { Auto, Low, Medium, High };

std::string_view graphics_preset_name3d(GraphicsPreset3D preset);
std::optional<GraphicsPreset3D> parse_graphics_preset3d(std::string_view name);

// What was selected before view creation. The renderer can still fall back at draw time.
struct GraphicsSelection3D {
    GraphicsPreset3D requested = GraphicsPreset3D::Auto, selected = GraphicsPreset3D::Low;
    std::string_view selection_reason;
    u32 target_samples = 1, target_anisotropy = 1;
    u32 samples = 1, anisotropy = 1, shadow_resolution = 0, local_shadow_resolution = 0;
    FeatureNotes3D reductions;
};

// Apply to fresh game settings before creating the view. When changing preset, start
// from the authored settings again so a previous reduction cannot become permanent.
// No GPU calls, resource ownership or writes to saved preferences.
GraphicsSelection3D apply_graphics_preset3d(GraphicsPreset3D preset, const RendererCapabilities3D& capabilities,
                                            Scene3D& scene, ViewOptions3D& view);
GraphicsSelection3D apply_graphics_preset3d(GraphicsPreset3D preset, const RendererCapabilities3D& capabilities,
                                            SceneEnvironment3D& environment);

// Write one JSON object after rendering the main view. No GPU readback or profiler needed.
void write_graphics_diagnostics3d(JsonWriter& json, const GraphicsSelection3D& selection, const Renderer3D& renderer,
                                  const View3D& view);

} // namespace kin
