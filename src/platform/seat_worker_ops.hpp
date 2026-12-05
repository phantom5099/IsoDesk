#pragma once

#include "core/agent_seat_model.hpp"
#include "core/mcp_protocol.hpp"
#include "platform/agent_ipc.hpp"
#include "platform/win32_raii.hpp"

#include <windows.h>
#include <uiautomation.h>
#include <wincodec.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace peek::platform {

class SeatWorkerEngine {
public:
    SeatWorkerEngine();
    ~SeatWorkerEngine();

    SeatWorkerEngine(const SeatWorkerEngine&) = delete;
    SeatWorkerEngine& operator=(const SeatWorkerEngine&) = delete;

    [[nodiscard]] bool Initialize(std::string_view profile_dir_utf8, bool host_fallback_mode) noexcept;

    [[nodiscard]] core::JsonValue ExecuteRpc(
        const core::JsonValue& req,
        FileBackedFrameRing& frame_ring);

    void RefreshPipFrameOnly(FileBackedFrameRing& frame_ring) noexcept;

private:
    [[nodiscard]] core::JsonValue HandleLaunchApp(
        const core::JsonValue& req,
        FileBackedFrameRing& frame_ring);
    [[nodiscard]] core::JsonValue HandleRunCommand(
        const core::JsonValue& req);
    [[nodiscard]] core::JsonValue HandleManageProcess(
        const core::JsonValue& req);
    [[nodiscard]] core::JsonValue HandleObserve(
        const core::JsonValue& req,
        FileBackedFrameRing& frame_ring);
    [[nodiscard]] core::JsonValue HandleActElement(
        const core::JsonValue& req,
        FileBackedFrameRing& frame_ring);
    [[nodiscard]] core::JsonValue HandleInput(
        const core::JsonValue& req,
        FileBackedFrameRing& frame_ring);

    [[nodiscard]] std::vector<core::AgentWindowSummary> EnumerateSeatWindows(
        std::string_view title_filter_utf8) const;
    void CollectUiaNodesForWindow(
        HWND hwnd,
        std::vector<core::RawUiaNode>& out_raw,
        std::vector<ComPtr<IUIAutomationElement>>& out_elements) const;

    [[nodiscard]] bool CaptureScreenAndEncode(
        const std::vector<core::AgentWindowSummary>& windows,
        const std::vector<core::AnchoredUiaElement>& anchors,
        FileBackedFrameRing& frame_ring,
        bool encode_jpeg,
        bool annotate_som,
        std::string& out_jpeg_base64);

    void DispatchClientMousePoint(
        int screen_x,
        int screen_y,
        std::string_view mouse_op,
        int wheel_delta,
        FileBackedFrameRing& frame_ring) noexcept;
    void DispatchClientDrag(
        int start_x,
        int start_y,
        int end_x,
        int end_y,
        FileBackedFrameRing& frame_ring) noexcept;
    void DispatchTextTyping(std::string_view text_utf8) noexcept;
    void DispatchKeyChord(std::string_view chord_utf8) noexcept;

    [[nodiscard]] HWND ResolveTargetLeafWindow(int screen_x, int screen_y, HWND& out_root) const noexcept;
    [[nodiscard]] HWND FindActiveSeatRootWindow() const noexcept;

    bool host_fallback_mode_{false};
    std::string profile_dir_utf8_;
    UniqueHandle job_handle_;
    UniqueHandle ext_frame_file_;
    UniqueHandle ext_frame_map_;
    std::uint8_t* ext_frame_view_{nullptr};
    mutable std::unordered_set<DWORD> tracked_pids_;
    HWND last_seat_root_hwnd_{nullptr};
    RECT active_cdp_doc_rect_{0, 0, 0, 0};
    int wgc_fail_streak_{0};
    std::vector<std::uint32_t> last_valid_frame_bgra_;
    int last_valid_w_{0};
    int last_valid_h_{0};

    struct CdpPersistentClient;
    std::unique_ptr<CdpPersistentClient> cdp_client_;

    ComPtr<IUIAutomation> uia_;
    ComPtr<IWICImagingFactory> wic_;
    std::vector<core::AnchoredUiaElement> last_anchors_;
    std::vector<ComPtr<IUIAutomationElement>> last_anchor_elements_;
};

} // namespace peek::platform
