#include "core/agent_seat_model.hpp"

#include "core/text_codec.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace isodesk::core {

std::string_view AgentSeatModel::StateLabelZh(AgentSeatState state) noexcept {
    switch (state) {
        case AgentSeatState::Stopped: return "已停止";
        case AgentSeatState::Starting: return "启动中";
        case AgentSeatState::Idle: return "AI 工位就绪";
        case AgentSeatState::AgentActive: return "AI 操作中";
        case AgentSeatState::AwaitingHuman: return "等待人工协助";
        case AgentSeatState::HumanTakeover: return "人工接管中";
        case AgentSeatState::Faulted: return "工位异常";
    }
    return "未知状态";
}

std::string_view AgentSeatModel::BackendName(AgentBackendKind backend) noexcept {
    switch (backend) {
        case AgentBackendKind::None: return "none";
        case AgentBackendKind::IsolationSession: return "isolation_session";
        case AgentBackendKind::HostWindow: return "host_window";
    }
    return "unknown";
}

std::vector<AnchoredUiaElement> AgentSeatModel::PruneAndAnchorUiaTree(
    std::span<const RawUiaNode> raw_nodes,
    std::size_t max_elements) {
    std::vector<AnchoredUiaElement> kept;
    kept.reserve(std::min(raw_nodes.size(), max_elements));

    for (const auto& n : raw_nodes) {
        if (n.is_offscreen || n.bounds_px.width < 2 || n.bounds_px.height < 2) {
            continue;
        }
        const bool has_meaningful_text = !n.name_utf8.empty() || !n.value_utf8.empty();
        if (!n.is_interactive && !has_meaningful_text) {
            continue;
        }
        if (!n.is_interactive &&
            (n.control_type == "Pane" || n.control_type == "Group" || n.control_type == "Custom")) {
            continue;
        }

        const std::string clean_name = SanitizeSingleLine(n.name_utf8, 80);
        const bool dup = std::any_of(kept.begin(), kept.end(), [&](const AnchoredUiaElement& prev) {
            return prev.control_type == n.control_type &&
                   prev.name_utf8 == clean_name &&
                   std::abs(prev.bounds_px.x - n.bounds_px.x) <= 2 &&
                   std::abs(prev.bounds_px.y - n.bounds_px.y) <= 2 &&
                   std::abs(prev.bounds_px.width - n.bounds_px.width) <= 2 &&
                   std::abs(prev.bounds_px.height - n.bounds_px.height) <= 2;
        });
        if (dup) {
            continue;
        }

        AnchoredUiaElement el{};
        el.runtime_handle = n.runtime_handle;
        el.depth = n.depth;
        el.control_type = n.control_type.empty() ? "Control" : n.control_type;
        el.name_utf8 = clean_name;
        el.value_utf8 = SanitizeSingleLine(n.value_utf8, 80);
        el.automation_id = SanitizeSingleLine(n.automation_id, 48);
        el.bounds_px = n.bounds_px;
        el.is_enabled = n.is_enabled;
        kept.push_back(std::move(el));

        if (kept.size() >= max_elements) {
            break;
        }
    }

    for (std::size_t i = 0; i < kept.size(); ++i) {
        kept[i].anchor_id = static_cast<std::uint32_t>(i + 1U);
    }
    return kept;
}

std::string AgentSeatModel::FormatObservationReport(const AgentObservation& obs) {
    std::string out;
    out.reserve(2048);
    out += std::format(
        "Seat: backend={} session={} screen={}x{} state={}\n",
        BackendName(obs.backend),
        obs.session_id,
        obs.screen_size.width,
        obs.screen_size.height,
        static_cast<int>(obs.state));

    out += std::format("Windows ({}):\n", obs.windows.size());
    if (obs.windows.empty()) {
        out += "  (no visible windows)\n";
    } else {
        for (const auto& w : obs.windows) {
            out += std::format(
                "  {}hwnd=0x{:X} pid={} \"{}\" [{}] ({},{},{}x{})\n",
                w.is_foreground ? "* " : "  ",
                w.hwnd_id,
                w.pid,
                SanitizeSingleLine(w.title_utf8, 72),
                w.class_utf8,
                w.bounds_px.x,
                w.bounds_px.y,
                w.bounds_px.width,
                w.bounds_px.height);
        }
    }

    out += std::format("Interactive Elements ({}):\n", obs.elements.size());
    for (const auto& e : obs.elements) {
        const int cx = e.bounds_px.x + e.bounds_px.width / 2;
        const int cy = e.bounds_px.y + e.bounds_px.height / 2;
        out += std::format("  [#{}] {}", e.anchor_id, e.control_type);
        if (!e.name_utf8.empty()) {
            out += std::format(" \"{}\"", e.name_utf8);
        }
        if (!e.value_utf8.empty()) {
            out += std::format(" val=\"{}\"", e.value_utf8);
        }
        if (!e.automation_id.empty()) {
            out += std::format(" id={}", e.automation_id);
        }
        if (!e.is_enabled) {
            out += " [disabled]";
        }
        out += std::format(
            " center=({},{}) rect=({},{},{}x{})\n",
            cx,
            cy,
            e.bounds_px.x,
            e.bounds_px.y,
            e.bounds_px.width,
            e.bounds_px.height);
    }
    return out;
}

} // namespace isodesk::core
