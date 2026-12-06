#include "core/tool_registry.hpp"

#include <format>

namespace isodesk::core {

bool ToolRegistry::Register(ToolDefinition def) {
    if (def.spec.name.empty() || !def.handler) {
        return false;
    }
    if (Find(def.spec.name) != nullptr) {
        return false;
    }
    specs_.push_back(def.spec);
    defs_.push_back(std::move(def));
    return true;
}

bool ToolRegistry::RegisterWorkerProxy(ToolSpec spec, std::string worker_op_name) {
    if (worker_op_name.empty()) {
        return false;
    }
    ToolHandlerFn fn = [op = std::move(worker_op_name)](ToolExecutionSink& sink, const JsonValue& arguments) {
        McpToolCallResult out{};
        auto rpc_res = sink.InvokeWorkerOp(op, arguments);
        if (!rpc_res) {
            out.is_error = true;
            out.text_utf8 = rpc_res.error().Format();
            return out;
        }
        out.is_error = !rpc_res->GetBool("ok", false);
        out.text_utf8 = rpc_res->GetString("text");
        out.image_base64 = rpc_res->GetString("image_base64");
        out.image_mime_type = rpc_res->GetString("mime_type", "image/jpeg");
        return out;
    };
    return Register(ToolDefinition{std::move(spec), std::move(fn)});
}

const ToolDefinition* ToolRegistry::Find(std::string_view name) const noexcept {
    for (const auto& d : defs_) {
        if (d.spec.name == name) {
            return &d;
        }
    }
    return nullptr;
}

std::string ToolRegistry::BuildToolsListResponse(std::string_view id_raw_json) const {
    return McpProtocol::BuildToolsListResponse(id_raw_json, specs_);
}

McpToolCallResult ToolRegistry::Execute(
    std::string_view tool_name,
    ToolExecutionSink& sink,
    const JsonValue& arguments) const {
    const ToolDefinition* def = Find(tool_name);
    if (def == nullptr) {
        McpToolCallResult err{};
        err.is_error = true;
        err.text_utf8 = std::format("Unknown MCP tool '{}'", tool_name);
        return err;
    }
    return def->handler(sink, arguments);
}

} // namespace isodesk::core
