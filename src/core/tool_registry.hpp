#pragma once

#include "core/error.hpp"
#include "core/mcp_protocol.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::core {

// Narrow execution port injected into registered MCP tools (`S-A02` / `S-A03`).
class ToolExecutionSink {
public:
    virtual ~ToolExecutionSink() = default;
    [[nodiscard]] virtual Result<JsonValue> InvokeWorkerOp(std::string_view op_name, JsonValue req) = 0;
};

using ToolHandlerFn = std::function<McpToolCallResult(ToolExecutionSink& sink, const JsonValue& arguments)>;

struct ToolDefinition {
    ToolSpec spec;
    ToolHandlerFn handler;
};

class ToolRegistry {
public:
    bool Register(ToolDefinition def);
    bool RegisterWorkerProxy(ToolSpec spec, std::string worker_op_name);

    [[nodiscard]] const ToolDefinition* Find(std::string_view name) const noexcept;

    [[nodiscard]] std::string BuildToolsListResponse(std::string_view id_raw_json) const;

    [[nodiscard]] McpToolCallResult Execute(
        std::string_view tool_name,
        ToolExecutionSink& sink,
        const JsonValue& arguments) const;

private:
    std::vector<ToolDefinition> defs_;
    std::vector<ToolSpec> specs_;
};

} // namespace isodesk::core
