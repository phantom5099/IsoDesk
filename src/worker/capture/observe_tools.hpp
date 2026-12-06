#pragma once

#include "core/tool_registry.hpp"

namespace isodesk::worker {

inline void RegisterObserveTools(core::ToolRegistry& registry) {
    (void)registry.RegisterWorkerProxy(
        core::ToolSpec{
            .name = "desktop_observe",
            .description = "Observe the isolated desktop: returns visible windows (including OpenGL/Chromium full-bleed framebuffer capture), pruned interactive UIAutomation elements with [#id] anchors, and an optional screenshot.",
            .input_schema_json = R"({"type":"object","properties":{"include_screenshot":{"type":"boolean","description":"Attach compressed JPEG screenshot (default: true)."},"annotate_som":{"type":"boolean","description":"Draw [#id] Set-of-Marks boxes on the screenshot (default: false)."},"max_elements":{"type":"integer","description":"Maximum interactive UIA elements to return (default: 100)."},"window_filter":{"type":"string","description":"Optional substring filter on window title."}},"additionalProperties":false})",
        },
        "observe");
}

} // namespace isodesk::worker
