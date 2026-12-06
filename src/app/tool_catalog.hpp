#pragma once

#include "core/tool_registry.hpp"
#include "host/host_tools.hpp"
#include "worker/capture/observe_tools.hpp"
#include "worker/input/input_tools.hpp"
#include "worker/process/process_tools.hpp"
#include "worker/uia/uia_tools.hpp"

namespace isodesk::app {

// Composition-root tool catalog (`S-A03`): wires host and worker capability tools in one place without
// introducing any `host <-> worker` cross-layer dependency.
[[nodiscard]] inline core::ToolRegistry BuildDesktopToolRegistry(host::HostSeatController* controller) {
    core::ToolRegistry registry;
    host::RegisterSeatLifecycleTools(registry, controller);
    worker::RegisterProcessTools(registry);
    worker::RegisterObserveTools(registry);
    worker::RegisterUiaTools(registry);
    worker::RegisterInputTools(registry);
    host::RegisterHumanHelpTool(registry, controller);
    return registry;
}

} // namespace isodesk::app
