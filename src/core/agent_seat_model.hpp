#pragma once

#include "core/agent_seat_shared.hpp"
#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace peek::core {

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
    std::uint32_t anchor_id{0}; // 1-based [#1], [#2], ...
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

    // Filters decorative / offscreen / zero-area UIA nodes and assigns deterministic 1-based [#id] anchors.
    [[nodiscard]] static std::vector<AnchoredUiaElement> PruneAndAnchorUiaTree(
        std::span<const RawUiaNode> raw_nodes,
        std::size_t max_elements = 120);

    // Formats a compact, token-efficient textual observation for LLM consumption.
    [[nodiscard]] static std::string FormatObservationReport(const AgentObservation& obs);

    // Injects isolated `--user-data-dir` flags for Chromium/Electron/VS Code to prevent single-instance lock collisions.
    [[nodiscard]] static std::string BuildIsolatedAppArgs(
        std::string_view executable_utf8,
        std::string_view user_args_utf8,
        std::string_view isolated_profile_dir_utf8,
        bool isolate_profile);

    // Standard RFC 4648 Base64 codec for embedding WIC JPEG/PNG screenshots in MCP responses.
    [[nodiscard]] static std::string EncodeBase64(std::span<const std::uint8_t> data);
    [[nodiscard]] static std::vector<std::uint8_t> DecodeBase64(std::string_view base64);
};

} // namespace peek::core
