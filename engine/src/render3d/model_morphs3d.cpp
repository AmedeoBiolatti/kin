#include <algorithm>
#include <cmath>
#include <kin/render3d/model3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <utility>

namespace kin {

Status3D apply_clip_morphs(Renderer3D& renderer, const Model3D& model, const AnimClip3D& clip, f32 time, bool loop) {
    if (clip.morphs.empty())
        return {};
    const f32 at = clip_time(clip, time, loop);
    std::vector<f32> weights;
    Diagnostics3D errors;
    for (const MorphChannel3D& channel : clip.morphs) {
        sample_morph_channel(channel, at, weights);
        for (f32& w : weights)
            w = std::isfinite(w) ? std::clamp(w, -1.0f, 1.0f) : 0.0f;
        for (const u32 part : channel.parts) {
            if (part >= model.parts.size() || model.parts[part].mesh.morph_target_count() != weights.size())
                continue;
            if (const Status3D status = renderer.set_morph_weights(model.parts[part].mesh, weights); !status)
                errors.insert(errors.end(), status.diagnostics.begin(), status.diagnostics.end());
        }
    }
    return status3d(errors.empty(), std::move(errors));
}

} // namespace kin
