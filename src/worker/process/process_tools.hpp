#pragma once

#include "core/tool_registry.hpp"

namespace isodesk::worker {

inline void RegisterProcessTools(core::ToolRegistry& registry) {
    (void)registry.RegisterWorkerProxy(
        core::ToolSpec{
            .name = "desktop_launch_app",
            .description = "Launch a GUI application, game, browser, or dedicated console window inside the isolated desktop seat. Verifies cwd accessibility, isolates Chromium/Edge/VS Code user-data-dir by default, and returns resolved executable, command_line, effective_cwd, pid, and hwnd.",
            .input_schema_json = R"({"type":"object","properties":{"executable":{"type":"string","description":"Executable name or full path (e.g. notepad.exe, msedge.exe, java.exe, powershell.exe)."},"args":{"type":"string","description":"Optional command-line arguments."},"cwd":{"type":"string","description":"Optional working directory (must be accessible to the isolated seat; mount first via desktop_seat_ensure)."},"isolate_profile":{"type":"boolean","description":"Auto-inject isolated --user-data-dir for single-instance browsers/IDEs (default: true)."}},"required":["executable"],"additionalProperties":false})",
        },
        "launch_app");

    (void)registry.RegisterWorkerProxy(
        core::ToolSpec{
            .name = "desktop_run_command",
            .description = "Execute a CLI command or script synchronously inside the isolated desktop session with captured stdout, stderr, and exit_code (ideal for probes, file checks, builds, or headless launchers without screen-scraping a console).",
            .input_schema_json = R"({"type":"object","properties":{"command":{"type":"string","description":"Command line or script text to execute inside the isolated seat."},"shell":{"type":"string","enum":["powershell","cmd","raw"],"description":"Execution shell wrapper (default: 'powershell'). Use 'raw' to pass command directly to CreateProcessW."},"cwd":{"type":"string","description":"Optional working directory."},"timeout_ms":{"type":"integer","description":"Maximum wait time in milliseconds before terminating (default: 30000, max: 300000)."}},"required":["command"],"additionalProperties":false})",
        },
        "run_command");

    (void)registry.RegisterWorkerProxy(
        core::ToolSpec{
            .name = "desktop_manage_process",
            .description = "List running processes inside the isolated desktop session or terminate a specific leftover/hung child process tree by pid or process_name without tearing down the seat.",
            .input_schema_json = R"({"type":"object","properties":{"action":{"type":"string","enum":["list","kill"],"description":"'list' active session processes or 'kill' matching process(es)."},"pid":{"type":"integer","description":"Target process ID inside the isolated session when action is 'kill'."},"process_name":{"type":"string","description":"Optional executable name filter (e.g. 'java.exe') when action is 'kill' or 'list'."}},"required":["action"],"additionalProperties":false})",
        },
        "manage_process");
}

} // namespace isodesk::worker
