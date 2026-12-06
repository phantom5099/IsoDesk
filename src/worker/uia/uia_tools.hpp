#pragma once

#include "core/tool_registry.hpp"

namespace isodesk::worker {

inline void RegisterUiaTools(core::ToolRegistry& registry) {
    (void)registry.RegisterWorkerProxy(
        core::ToolSpec{
            .name = "desktop_act_element",
            .description = "Perform a zero-drift UIAutomation semantic action directly on an [#id] element from the latest desktop_observe call.",
            .input_schema_json = R"({"type":"object","properties":{"element_id":{"type":"integer","description":"1-based [#id] anchor from desktop_observe."},"action":{"type":"string","enum":["click","double_click","right_click","set_value","focus","toggle","scroll_down","scroll_up"],"description":"Action to perform on the element."},"value":{"type":"string","description":"Text value when action is set_value."}},"required":["element_id","action"],"additionalProperties":false})",
        },
        "act_element");
}

} // namespace isodesk::worker
