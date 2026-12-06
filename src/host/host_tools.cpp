#include "host/host_tools.hpp"

#include <algorithm>

namespace isodesk::host {

namespace {

core::McpToolCallResult MakeMissingControllerError() {
    return core::McpToolCallResult{
        .is_error = true,
        .text_utf8 = "Host seat controller is not bound to this ToolRegistry instance.",
    };
}

} // namespace

void RegisterSeatLifecycleTools(core::ToolRegistry& registry, HostSeatController* controller) {
    (void)registry.Register(core::ToolDefinition{
        .spec = core::ToolSpec{
            .name = "desktop_seat_ensure",
            .description = "Start or reuse IsoDesk's isolated background Windows desktop seat (<1s cold boot, zero focus stealing on host desktop). Grants full access on mount_paths plus non-inheriting ancestor traverse ACLs so Java Path.toRealPath() and WatchService work seamlessly.",
            .input_schema_json = R"({"type":"object","properties":{"backend":{"type":"string","enum":["auto","isolation_session","host_window"],"description":"Isolation backend (default: auto -> MXC IsolationSession)."},"mount_paths":{"type":"array","items":{"type":"string"},"description":"Host directory paths granted to the isolated agent seat."},"resolution":{"type":"string","description":"Optional virtual desktop resolution request (e.g. '1920x1080', '1280x720')."}},"additionalProperties":false})",
        },
        .handler = [controller](core::ToolExecutionSink&, const core::JsonValue& args) -> core::McpToolCallResult {
            if (controller == nullptr) return MakeMissingControllerError();
            return controller->EnsureSeatTool(
                args.GetString("backend", "auto"),
                args.GetStringArray("mount_paths"),
                args.GetString("resolution"));
        },
    });

    (void)registry.Register(core::ToolDefinition{
        .spec = core::ToolSpec{
            .name = "desktop_seat_release",
            .description = "Stop and deprovision the active isolated desktop seat, terminating all child apps and revoking temporary directory ACLs.",
            .input_schema_json = R"({"type":"object","properties":{},"additionalProperties":false})",
        },
        .handler = [controller](core::ToolExecutionSink&, const core::JsonValue&) -> core::McpToolCallResult {
            if (controller == nullptr) return MakeMissingControllerError();
            return controller->ReleaseSeatTool();
        },
    });
}

void RegisterHumanHelpTool(core::ToolRegistry& registry, HostSeatController* controller) {
    (void)registry.Register(core::ToolDefinition{
        .spec = core::ToolSpec{
            .name = "desktop_request_human_help",
            .description = "Alert the human user via IsoDesk's frameless Picture-in-Picture window (e.g. for QR login, 2FA, CAPTCHA, or confirmation) and wait until the human finishes and clicks Resume.",
            .input_schema_json = R"({"type":"object","properties":{"reason":{"type":"string","description":"Clear prompt shown to the human explaining what action is needed."},"timeout_sec":{"type":"integer","description":"Max seconds to wait for human completion (default: 180)."}},"required":["reason"],"additionalProperties":false})",
        },
        .handler = [controller](core::ToolExecutionSink&, const core::JsonValue& args) -> core::McpToolCallResult {
            if (controller == nullptr) return MakeMissingControllerError();
            const std::string reason = args.GetString("reason", "AI 请求人工协助完成当前界面操作");
            const std::int64_t timeout_s = std::clamp<std::int64_t>(args.GetInt("timeout_sec", 180), 5, 1800);
            return controller->RequestHumanHelpTool(reason, timeout_s);
        },
    });
}

} // namespace isodesk::host
