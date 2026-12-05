#include "core/agent_seat_model.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace peek::core {

namespace {

std::string AsciiLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string TruncateUtf8Safe(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0U) == 0x80U) {
        --cut;
    }
    std::string out(s.substr(0, cut));
    out += "...";
    return out;
}

std::string SanitizeSingleLine(std::string_view s, std::size_t max_bytes) {
    std::string cleaned;
    cleaned.reserve(std::min(s.size(), max_bytes + 8));
    bool prev_space = false;
    for (char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!prev_space && !cleaned.empty()) {
                cleaned.push_back(' ');
                prev_space = true;
            }
        } else {
            cleaned.push_back(c);
            prev_space = (c == ' ');
        }
    }
    while (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    return TruncateUtf8Safe(cleaned, max_bytes);
}

} // namespace

std::string_view AgentSeatModel::StateLabelZh(AgentSeatState state) noexcept {
    switch (state) {
        case AgentSeatState::Stopped:
            return "已停止";
        case AgentSeatState::Starting:
            return "启动中";
        case AgentSeatState::Idle:
            return "AI 工位就绪";
        case AgentSeatState::AgentActive:
            return "AI 操作中";
        case AgentSeatState::AwaitingHuman:
            return "等待人工协助";
        case AgentSeatState::HumanTakeover:
            return "人工接管中";
        case AgentSeatState::Faulted:
            return "工位异常";
    }
    return "未知状态";
}

std::string_view AgentSeatModel::BackendName(AgentBackendKind backend) noexcept {
    switch (backend) {
        case AgentBackendKind::None:
            return "none";
        case AgentBackendKind::IsolationSession:
            return "isolation_session";
        case AgentBackendKind::HostWindow:
            return "host_window";
    }
    return "unknown";
}

std::vector<AnchoredUiaElement> AgentSeatModel::PruneAndAnchorUiaTree(
    std::span<const RawUiaNode> raw_nodes,
    std::size_t max_elements) {
    std::vector<AnchoredUiaElement> kept;
    kept.reserve(std::min(raw_nodes.size(), max_elements));

    for (const auto& n : raw_nodes) {
        if (n.is_offscreen) {
            continue;
        }
        if (n.bounds_px.width < 2 || n.bounds_px.height < 2) {
            continue;
        }
        const bool has_meaningful_text = !n.name_utf8.empty() || !n.value_utf8.empty();
        if (!n.is_interactive && !has_meaningful_text) {
            continue;
        }
        // Skip pure layout containers unless explicitly interactive
        if (!n.is_interactive &&
            (n.control_type == "Pane" || n.control_type == "Group" || n.control_type == "Custom")) {
            continue;
        }

        // Deduplicate exact overlapping sibling clones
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

std::string AgentSeatModel::BuildIsolatedAppArgs(
    std::string_view executable_utf8,
    std::string_view user_args_utf8,
    std::string_view isolated_profile_dir_utf8,
    bool isolate_profile) {
    if (!isolate_profile || isolated_profile_dir_utf8.empty()) {
        return std::string(user_args_utf8);
    }

    const std::string lower_exe = AsciiLower(executable_utf8);
    const std::string lower_args = AsciiLower(user_args_utf8);
    const bool has_custom_udd = (lower_args.find("--user-data-dir") != std::string::npos);
    const bool has_custom_rdp = (lower_args.find("--remote-debugging-port") != std::string::npos);

    const bool is_chromium =
        lower_exe.ends_with("chrome.exe") ||
        lower_exe.ends_with("msedge.exe") ||
        lower_exe.ends_with("brave.exe") ||
        lower_exe.ends_with("chromium.exe") ||
        lower_exe == "msedge" ||
        lower_exe == "chrome" ||
        lower_exe == "brave";
    const bool is_vscode = lower_exe.ends_with("code.exe") || lower_exe == "code";

    if (is_chromium) {
        std::string out;
        if (!has_custom_udd) {
            out += std::format("--user-data-dir=\"{}\\browser_profile\" ", isolated_profile_dir_utf8);
        }
        if (!has_custom_rdp) {
            out += "--remote-debugging-port=0 ";
        }
        out += "--no-first-run --no-default-browser-check --disable-fre --no-service-autorun "
               "--password-store=basic --no-sandbox --test-type --force-renderer-accessibility "
               "--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion "
               "--disable-backgrounding-occluded-windows --disable-renderer-backgrounding --start-maximized";
        if (!user_args_utf8.empty()) {
            out.push_back(' ');
            out.append(user_args_utf8);
        }
        return out;
    }
    if (is_vscode) {
        std::string out;
        if (!has_custom_udd) {
            out += std::format("--user-data-dir=\"{}\\vscode_profile\" ", isolated_profile_dir_utf8);
        }
        if (!has_custom_rdp) {
            out += "--remote-debugging-port=0 ";
        }
        out += "--disable-direct-composition --disable-features=DirectComposition,CalculateNativeWinOcclusion";
        if (!user_args_utf8.empty()) {
            out.push_back(' ');
            out.append(user_args_utf8);
        }
        return out;
    }
    return std::string(user_args_utf8);
}

std::string AgentSeatModel::EncodeBase64(std::span<const std::uint8_t> data) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2U) / 3U) * 4U);

    std::size_t i = 0;
    while (i + 3U <= data.size()) {
        const std::uint32_t triple =
            (static_cast<std::uint32_t>(data[i]) << 16U) |
            (static_cast<std::uint32_t>(data[i + 1U]) << 8U) |
            static_cast<std::uint32_t>(data[i + 2U]);
        out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 6U) & 0x3FU]);
        out.push_back(kAlphabet[triple & 0x3FU]);
        i += 3U;
    }

    const std::size_t rem = data.size() - i;
    if (rem == 1U) {
        const std::uint32_t triple = static_cast<std::uint32_t>(data[i]) << 16U;
        out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2U) {
        const std::uint32_t triple =
            (static_cast<std::uint32_t>(data[i]) << 16U) |
            (static_cast<std::uint32_t>(data[i + 1U]) << 8U);
        out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 6U) & 0x3FU]);
        out.push_back('=');
    }
    return out;
}

std::vector<std::uint8_t> AgentSeatModel::DecodeBase64(std::string_view base64) {
    static constexpr auto kDecodeTable = []() {
        std::array<std::int16_t, 256> tab{};
        tab.fill(-1);
        const char* alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) {
            tab[static_cast<unsigned char>(alpha[i])] = static_cast<std::int16_t>(i);
        }
        return tab;
    }();

    std::vector<std::uint8_t> out;
    out.reserve((base64.size() * 3U) / 4U);

    std::uint32_t val = 0;
    int valb = -8;
    for (char ch : base64) {
        if (ch == '=') break;
        const std::int16_t d = kDecodeTable[static_cast<unsigned char>(ch)];
        if (d < 0) continue;
        val = (val << 6U) + static_cast<std::uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<std::uint8_t>((val >> static_cast<unsigned>(valb)) & 0xFFU));
            valb -= 8;
        }
    }
    return out;
}

} // namespace peek::core
