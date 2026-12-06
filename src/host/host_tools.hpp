#pragma once

#include "core/mcp_protocol.hpp"
#include "core/tool_registry.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::host {

class HostSeatController {
public:
    virtual ~HostSeatController() = default;

    [[nodiscard]] virtual core::McpToolCallResult EnsureSeatTool(
        std::string_view preferred_backend,
        const std::vector<std::string>& mount_paths,
        std::string_view resolution) = 0;

    [[nodiscard]] virtual core::McpToolCallResult ReleaseSeatTool() = 0;

    [[nodiscard]] virtual core::McpToolCallResult RequestHumanHelpTool(
        std::string_view reason,
        std::int64_t timeout_sec) = 0;
};

using ToolRegistryBuilderFn = std::function<core::ToolRegistry(HostSeatController*)>;

void RegisterSeatLifecycleTools(core::ToolRegistry& registry, HostSeatController* controller);
void RegisterHumanHelpTool(core::ToolRegistry& registry, HostSeatController* controller);

} // namespace isodesk::host
