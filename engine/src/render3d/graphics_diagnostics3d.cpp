#include "explain3d.hpp"

#include <kin/core/json.hpp>
#include <kin/render3d/graphics3d.hpp>
#include <kin/render3d/renderer3d.hpp>

namespace kin {

void write_graphics_diagnostics3d(JsonWriter& json, const GraphicsSelection3D& selection, const Renderer3D& renderer,
                                  const View3D& view) {
    const auto can = renderer.capabilities();
    const auto& stats = renderer.stats();
    const Vec2i output = view.size(), shading = view.render_resolution();
    json.begin_object();
    json.field("schema", "kin.graphics3d/1");
    json.field("requested", graphics_preset_name3d(selection.requested));
    json.field("selected", graphics_preset_name3d(selection.selected));
    json.field("selection_reason", selection.selection_reason);
    json.field("software", can.software);
    json.field("width", output.x).field("height", output.y);
    json.field("shading_width", shading.x).field("shading_height", shading.y);
    json.field("max_samples", can.max_samples).field("max_samples_hdr", can.max_samples_hdr);
    json.field("max_anisotropy", can.max_anisotropy);
    json.field("target_samples", selection.target_samples)
        .field("selected_samples", selection.samples)
        .field("view_samples", view.samples())
        .field("rendered_samples", stats.samples);
    // Sample counts need not be contiguous. A device can advertise 4x and lack 2x.
    if (view.samples() < selection.samples)
        json.field("sample_fallback", "selected sample count unavailable for this view");
    else if (stats.samples < view.samples())
        json.field("sample_fallback", "render path used fewer samples than the view");
    else if (selection.samples < selection.target_samples)
        json.field("sample_fallback", "preset exceeds the device limit for this colour format");
    json.field("target_anisotropy", selection.target_anisotropy).field("anisotropy", selection.anisotropy);
    json.field("shadow_resolution", selection.shadow_resolution);
    json.field("local_shadow_resolution", selection.local_shadow_resolution);
    const auto reasons = [&](std::string_view name, std::span<const FeatureNote3D> notes) {
        json.key(name).begin_array();
        for (const auto& note : notes)
            json.begin_object().field("feature", feature_name3d(note.feature)).field("reason", note.why).end_object();
        json.end_array();
    };
    reasons("reductions", selection.reductions.all());
    reasons("inactive", renderer.inactive());
    json.end_object();
}

} // namespace kin
