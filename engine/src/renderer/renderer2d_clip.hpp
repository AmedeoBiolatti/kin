#pragma once

#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>

namespace kin {

// An open clip or mask (push_clip, push_mask).
struct Renderer2D::OpenClip {
    enum class Kind : u8 {
        Scissor, // the backend's clip rectangle
        Mask,    // two layers: the mask, then what it masks
        Stencil, // the backend's stencil (a hard clip; `mask` kept while a mask layer is read)
        Through, // nothing to undo: drawn straight through
    };
    Kind kind = Kind::Scissor;
    MaskOptions options;
    PooledTarget mask;
    PooledTarget content;
    IRenderer2DBackend::LayerBounds mask_bounds;
    std::optional<Rectf> extent; // where the mask can be, when known (a backend may not say)
};

} // namespace kin
