#include "worker/rpc_engine.hpp"

#include "core/agent_seat_model.hpp"
#include "win32/window_probe.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>

namespace isodesk::worker {

bool WorkerRpcEngine::Initialize(
    std::string_view profile_dir_utf8,
    bool host_fallback_mode,
    std::optional<core::PxSize> initial_resolution) noexcept {
    host_fallback_mode_ = host_fallback_mode;

    viewport_.Initialize(host_fallback_mode, initial_resolution);

    std::string gl_frame_path;
    const bool comp_ok = compositor_.Initialize(profile_dir_utf8, host_fallback_mode, gl_frame_path);
    process_.Initialize(profile_dir_utf8, gl_frame_path, host_fallback_mode);
    const bool uia_ok = uia_.Initialize();
    return comp_ok && uia_ok;
}

core::JsonValue WorkerRpcEngine::ExecuteRpc(
    const core::JsonValue& req,
    win32::FileBackedFrameRing& frame_ring) {
    const std::string op = req.GetString("op");
    if (op == "hello") {
        return HandleHello(req);
    }
    if (op == "refresh_frame") {
        RefreshPipFrameOnly(frame_ring);
        return core::JsonValue::MakeObject({{"ok", core::JsonValue::MakeBool(true)}});
    }
    if (op == "launch_app") {
        return HandleLaunchApp(req, frame_ring);
    }
    if (op == "run_command") {
        return process_.RunCommand(req);
    }
    if (op == "manage_process") {
        const auto wins = uia_.EnumerateWindows({}, process_.TrackedPids(), host_fallback_mode_);
        return process_.ManageProcess(req, wins);
    }
    if (op == "observe") {
        return HandleObserve(req, frame_ring);
    }
    if (op == "act_element") {
        return HandleActElement(req, frame_ring);
    }
    if (op == "input") {
        return HandleInput(req, frame_ring);
    }
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(false)},
        {"text", core::JsonValue::MakeString("Unsupported worker operation: " + op)},
    });
}

void WorkerRpcEngine::RefreshPipFrameOnly(win32::FileBackedFrameRing& frame_ring) noexcept {
    if (!frame_ring.IsOpen()) return;
    try {
        const auto phys_wins = uia_.EnumerateWindows({}, process_.TrackedPids(), host_fallback_mode_);
        SyncForegroundFocusInIsolationSession(phys_wins);
        viewport_.SyncOriginFromWindows(phys_wins);
        const core::PxPoint org = viewport_.Origin();
        const core::PxSize log_sz = viewport_.LogicalSize();
        std::string unused_b64;
        (void)compositor_.CaptureAndEncode(
            viewport_.PhysicalSize(),
            {org.x, org.y, log_sz.width, log_sz.height},
            phys_wins,
            {},
            frame_ring,
            false,
            false,
            unused_b64);
    } catch (...) {
    }
}

void WorkerRpcEngine::SyncPipStreamTargetFps(std::uint32_t target_fps) noexcept {
    compositor_.SyncStreamTargetFps(target_fps);
}

void WorkerRpcEngine::SyncForegroundFocusInIsolationSession(
    std::span<const core::AgentWindowSummary> phys_wins) noexcept {
    // Strictly restricted to `IsolationSession` (`!host_fallback_mode_`) so host `Session 1` focus is never touched.
    if (host_fallback_mode_) {
        return;
    }
    std::uint64_t top_id = 0ULL;
    for (const auto& w : phys_wins) {
        HWND cand = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(w.hwnd_id));
        if (cand != nullptr && IsWindow(cand) && !IsIconic(cand)) {
            top_id = w.hwnd_id;
            break;
        }
    }
    if (top_id == 0ULL) {
        last_activated_hwnd_id_ = 0ULL;
        return;
    }
    if (top_id == last_activated_hwnd_id_) {
        return;
    }
    HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(top_id));
    if (!win32::IsWindowResponsive(hwnd, 40U)) {
        return;
    }
    last_activated_hwnd_id_ = top_id;
    input_.SetLastRootWindow(hwnd);
    if (GetForegroundWindow() != hwnd) {
        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);
    }
}

core::JsonValue WorkerRpcEngine::HandleHello(const core::JsonValue& req) {
    const std::string res_req = req.GetString("resolution");
    if (!res_req.empty()) {
        if (const auto parsed = core::ParseResolutionSpec(res_req); parsed.has_value()) {
            viewport_.ApplyRequestedResolution(parsed);
        }
    }
    DWORD sess_id = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sess_id);
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"session_id", core::JsonValue::MakeInt(static_cast<std::int64_t>(sess_id))},
        {"screen_mode", core::JsonValue::MakeString(viewport_.ScreenModeString())},
    });
}

core::JsonValue WorkerRpcEngine::HandleLaunchApp(
    const core::JsonValue& req,
    win32::FileBackedFrameRing& frame_ring) {
    auto res = process_.LaunchApp(
        req,
        [this]() { return uia_.EnumerateWindows({}, process_.TrackedPids(), host_fallback_mode_); },
        [this](HWND hwnd) { viewport_.AlignWindowToLogicalViewport(hwnd); });
    if (process_.LastLaunchedHwnd() != nullptr) {
        input_.SetLastRootWindow(process_.LastLaunchedHwnd());
    }
    RefreshPipFrameOnly(frame_ring);
    return res;
}

core::JsonValue WorkerRpcEngine::HandleObserve(
    const core::JsonValue& req,
    win32::FileBackedFrameRing& frame_ring) {
    const bool include_shot = req.GetBool("include_screenshot", true);
    const bool annotate_som = req.GetBool("annotate_som", false);
    const auto max_elems = static_cast<std::size_t>(std::clamp<std::int64_t>(req.GetInt("max_elements", 100), 1, 300));
    const std::string win_filter = req.GetString("window_filter");

    const auto all_phys_wins = uia_.EnumerateWindows({}, process_.TrackedPids(), host_fallback_mode_);
    SyncForegroundFocusInIsolationSession(all_phys_wins);
    viewport_.SyncOriginFromWindows(all_phys_wins);
    const auto filtered_phys_wins = win_filter.empty()
        ? all_phys_wins
        : uia_.EnumerateWindows(win_filter, process_.TrackedPids(), host_fallback_mode_);

    if (!filtered_phys_wins.empty()) {
        input_.SetLastRootWindow(
            reinterpret_cast<HWND>(static_cast<std::uintptr_t>(filtered_phys_wins.front().hwnd_id)));
    }

    const core::PxPoint org = viewport_.Origin();
    const core::PxSize log_sz = viewport_.LogicalSize();

    core::AgentObservation obs{};
    obs.backend = host_fallback_mode_ ? core::AgentBackendKind::HostWindow : core::AgentBackendKind::IsolationSession;
    obs.state = core::AgentSeatState::AgentActive;
    DWORD sess = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sess);
    obs.session_id = sess;
    obs.screen_size = log_sz;
    obs.windows.reserve(filtered_phys_wins.size());
    for (auto w : filtered_phys_wins) {
        w.bounds_px = viewport_.ToLogicalRect(w.bounds_px);
        obs.windows.push_back(std::move(w));
    }

    const core::PxRect vp_rect{org.x, org.y, log_sz.width, log_sz.height};
    obs.elements = uia_.CollectAndAnchor(filtered_phys_wins, vp_rect, max_elems);

    std::string jpg_b64;
    (void)compositor_.CaptureAndEncode(
        viewport_.PhysicalSize(),
        vp_rect,
        filtered_phys_wins,
        obs.elements,
        frame_ring,
        include_shot,
        annotate_som,
        jpg_b64);

    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(core::AgentSeatModel::FormatObservationReport(obs))},
        {"image_base64", core::JsonValue::MakeString(jpg_b64)},
        {"mime_type", core::JsonValue::MakeString("image/jpeg")},
    });
}

core::JsonValue WorkerRpcEngine::HandleActElement(
    const core::JsonValue& req,
    win32::FileBackedFrameRing& frame_ring) {
    const std::int64_t id = req.GetInt("element_id", 0);
    const std::string action = req.GetString("action", "click");
    const std::string val_utf8 = req.GetString("value");

    const UiaActOutcome outcome = uia_.TryActElement(id, action, val_utf8);
    if (!outcome.valid_id) {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString(outcome.summary_text)},
        });
    }

    frame_ring.WriteActionMarker(outcome.target_logical_center.x, outcome.target_logical_center.y);
    if (!outcome.handled_by_uia) {
        const auto phys_wins = uia_.EnumerateWindows({}, process_.TrackedPids(), host_fallback_mode_);
        viewport_.SyncOriginFromWindows(phys_wins);
        const core::PxPoint phys_pt = viewport_.ToPhysicalPoint(outcome.target_logical_center);
        input_.DispatchMousePoint(
            phys_pt,
            outcome.fallback_mouse_op,
            outcome.fallback_wheel_delta,
            host_fallback_mode_,
            phys_wins);
        if (outcome.fallback_type_value) {
            input_.DispatchTextTyping(outcome.fallback_text_utf8, host_fallback_mode_, phys_wins);
        }
    }

    Sleep(60);
    RefreshPipFrameOnly(frame_ring);
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(outcome.summary_text)},
    });
}

core::JsonValue WorkerRpcEngine::HandleInput(
    const core::JsonValue& req,
    win32::FileBackedFrameRing& frame_ring) {
    const std::string action = req.GetString("action", "click");
    int lx = static_cast<int>(req.GetInt("x", 0));
    int ly = static_cast<int>(req.GetInt("y", 0));

    const auto phys_wins = uia_.EnumerateWindows({}, process_.TrackedPids(), host_fallback_mode_);
    viewport_.SyncOriginFromWindows(phys_wins);

    const bool from_pip = req.GetBool("from_human_pip", false);
    const core::PxRect cdp_doc = compositor_.ActiveFullBleedDocRect();
    const core::PxSize log_sz = viewport_.LogicalSize();

    auto map_point = [&](int logical_x, int logical_y) noexcept -> core::PxPoint {
        if (from_pip && cdp_doc.width > 0 && cdp_doc.height > 0 && log_sz.width > 0 && log_sz.height > 0) {
            const double ux = static_cast<double>(logical_x) / static_cast<double>(log_sz.width);
            const double uy = static_cast<double>(logical_y) / static_cast<double>(log_sz.height);
            return {
                cdp_doc.x + static_cast<int>(std::round(ux * cdp_doc.width)),
                cdp_doc.y + static_cast<int>(std::round(uy * cdp_doc.height)),
            };
        }
        return viewport_.ToPhysicalPoint({logical_x, logical_y});
    };

    if (action == "click" || action == "double_click" || action == "right_click" || action == "move") {
        frame_ring.WriteActionMarker(lx, ly);
        input_.DispatchMousePoint(map_point(lx, ly), action, 0, host_fallback_mode_, phys_wins);
    } else if (action == "wheel") {
        const int dy = static_cast<int>(req.GetInt("delta_y", -120));
        frame_ring.WriteActionMarker(lx, ly);
        input_.DispatchMousePoint(map_point(lx, ly), "wheel", dy, host_fallback_mode_, phys_wins);
    } else if (action == "drag") {
        const int lex = static_cast<int>(req.GetInt("end_x", lx));
        const int ley = static_cast<int>(req.GetInt("end_y", ly));
        input_.DispatchDrag(map_point(lx, ly), map_point(lex, ley), host_fallback_mode_, phys_wins);
        frame_ring.WriteActionMarker(lex, ley);
    } else if (action == "type") {
        input_.DispatchTextTyping(req.GetString("text"), host_fallback_mode_, phys_wins);
    } else if (action == "key_chord") {
        input_.DispatchKeyChord(req.GetString("keys"), host_fallback_mode_, phys_wins);
    } else {
        return core::JsonValue::MakeObject({
            {"ok", core::JsonValue::MakeBool(false)},
            {"text", core::JsonValue::MakeString("Unknown input action: " + action)},
        });
    }

    Sleep(35);
    RefreshPipFrameOnly(frame_ring);
    return core::JsonValue::MakeObject({
        {"ok", core::JsonValue::MakeBool(true)},
        {"text", core::JsonValue::MakeString(std::format("Executed input '{}'.", action))},
    });
}

} // namespace isodesk::worker
