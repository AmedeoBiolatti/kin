#pragma once
#include "../runtime/audit_trace.hpp"
#ifdef KIN_ENABLE_RENDER_PROBE
#include <kin/ui2/layout.hpp>

namespace kin::ui2 {
inline void trace_layout_node(u32 context, i32 index, const LayoutNode& node, u64 owner, Rectf visible) {
    const auto& s = node.style;
    const auto& p = s.padding;
    audit::active->emit("layout", [&](JsonWriter& j) {
        j.field("context", context).field("index", index).field("parent", node.parent).field("owner", owner)
            .field("layer", s.layer).field("floating", s.floats).field("overlay", s.overlay)
            .field("scroll_x", s.scroll_x).field("scroll_y", s.scroll_y);
        audit::rect(j, "rect", node.solved);
        audit::rect(j, "visible", visible);
        j.key("padding").begin_array().value(p.left).value(p.top).value(p.right).value(p.bottom).end_array();
    });
}
} // namespace kin::ui2
#endif
