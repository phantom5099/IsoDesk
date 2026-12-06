#pragma once

#include "core/agent_seat_model.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>
#include <uiautomation.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace isodesk::worker {

struct UiaActOutcome {
    bool valid_id{false};
    bool handled_by_uia{false};
    bool fallback_type_value{false};
    int fallback_wheel_delta{0};
    std::string fallback_mouse_op;
    std::string fallback_text_utf8;
    core::PxPoint target_logical_center{0, 0};
    std::string summary_text;
};

class UiaInspector {
public:
    [[nodiscard]] bool Initialize() noexcept;

    [[nodiscard]] std::vector<core::AgentWindowSummary> EnumerateWindows(
        std::string_view title_filter_utf8,
        const std::unordered_set<DWORD>& tracked_pids,
        bool host_fallback_mode) const;

    [[nodiscard]] std::vector<core::AnchoredUiaElement> CollectAndAnchor(
        std::span<const core::AgentWindowSummary> physical_windows,
        core::PxRect logical_viewport,
        std::size_t max_elements);

    [[nodiscard]] UiaActOutcome TryActElement(
        std::int64_t element_id,
        std::string_view action,
        std::string_view value_utf8);

    [[nodiscard]] static bool IsPureCanvasWindowClass(std::string_view class_utf8) noexcept;

private:
    void CollectNodesForWindow(
        HWND hwnd,
        std::string_view class_utf8,
        core::PxRect logical_viewport,
        std::vector<core::RawUiaNode>& out_raw,
        std::vector<win32::ComPtr<IUIAutomationElement>>& out_elements) const;

    win32::ComPtr<IUIAutomation> uia_;
    std::vector<core::AnchoredUiaElement> last_anchors_;
    std::vector<win32::ComPtr<IUIAutomationElement>> last_anchor_elements_;
};

} // namespace isodesk::worker
