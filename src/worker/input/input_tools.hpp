#pragma once

#include "core/tool_registry.hpp"

namespace isodesk::worker {

inline void RegisterInputTools(core::ToolRegistry& registry) {
    (void)registry.RegisterWorkerProxy(
        core::ToolSpec{
            .name = "desktop_input",
            .description = "Inject native hardware-queue mouse or keyboard input inside the isolated desktop seat (updates idle/AFK timers in games without touching the host user's cursor or focus).",
            .input_schema_json = R"({"type":"object","properties":{"action":{"type":"string","enum":["click","double_click","right_click","move","drag","wheel","type","key_chord"],"description":"Input primitive to execute."},"x":{"type":"integer","description":"Target X coordinate in isolated desktop pixels."},"y":{"type":"integer","description":"Target Y coordinate in isolated desktop pixels."},"end_x":{"type":"integer","description":"Drag destination X coordinate."},"end_y":{"type":"integer","description":"Drag destination Y coordinate."},"delta_y":{"type":"integer","description":"Mouse wheel delta (e.g. -120 down, +120 up)."},"text":{"type":"string","description":"Unicode text to type when action is type."},"keys":{"type":"string","description":"Key chord such as 'Enter', 'Escape', 'Tab', 'Ctrl+L', 'Ctrl+Shift+I', 'Alt+F4'."}},"required":["action"],"additionalProperties":false})",
        },
        "input");
}

} // namespace isodesk::worker
