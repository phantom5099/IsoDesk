#pragma once

#include "core/agent_seat_shared.hpp"
#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace isodesk::core {

struct RawUiaNode {
    std::uint64_t runtime_handle{0};
    int depth{0};
    std::string control_type;
    std::string name_utf8;
    std::string value_utf8;
    std::string automation_id;
    PxRect bounds_px{};
    bool is_enabled{true};
    bool is_offscreen{false};
    bool is_interactive{false};
};

struct AnchoredUiaElement {
    std::uint32_t anchor_id{0};
    std::uint64_t runtime_handle{0};
    int depth{0};
    std::string control_type;
    std::string name_utf8;
    std::string value_utf8;
    std::string automation_id;
    PxRect bounds_px{};
    bool is_enabled{true};
};

struct AgentWindowSummary {
    std::uint64_t hwnd_id{0};
    std::uint32_t pid{0};
    std::string title_utf8;
    std::string class_utf8;
    PxRect bounds_px{};
    bool is_foreground{false};
};

struct AgentObservation {
    AgentBackendKind backend{AgentBackendKind::None};
    AgentSeatState state{AgentSeatState::Idle};
    std::uint32_t session_id{0};
    PxSize screen_size{1024, 768};
    std::vector<AgentWindowSummary> windows;
    std::vector<AnchoredUiaElement> elements;
    std::string image_base64;
    std::string image_mime_type{"image/jpeg"};
};

struct AgentSeatStatusSnapshot {
    AgentSeatState state{AgentSeatState::Stopped};
    AgentBackendKind backend{AgentBackendKind::None};
    std::uint32_t session_id{0};
    std::string seat_id_utf8;
    std::string agent_user_utf8;
    std::string active_reason_utf8;
    std::string last_tool_utf8;
    PxPoint last_action_px{-1, -1};
};

class AgentSeatModel {
public:
    [[nodiscard]] static std::string_view StateLabelZh(AgentSeatState state) noexcept;
    [[nodiscard]] static std::string_view BackendName(AgentBackendKind backend) noexcept;

    [[nodiscard]] static std::vector<AnchoredUiaElement> PruneAndAnchorUiaTree(
        std::span<const RawUiaNode> raw_nodes,
        std::size_t max_elements = 120);

    [[nodiscard]] static std::string FormatObservationReport(const AgentObservation& obs);
};

} // namespace isodesk::core
