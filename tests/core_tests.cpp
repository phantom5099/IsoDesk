#include "app/tool_catalog.hpp"
#include "core/agent_seat_model.hpp"
#include "core/error.hpp"
#include "core/mcp_protocol.hpp"
#include "core/spring.hpp"
#include "core/text_codec.hpp"
#include "core/tool_registry.hpp"
#include "core/types.hpp"
#include "host/host_tools.hpp"
#include "win32/frame_ring.hpp"
#include "win32/utf8.hpp"
#include "worker/capture/gl_shm_provider.hpp"
#include "worker/capture/screen_compositor.hpp"
#include "worker/display/display_viewport.hpp"
#include "worker/process/process_manager.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                     \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #cond << "\n"; \
            ++g_failures;                                                                     \
        }                                                                                     \
    } while (0)

void TestTypesDpiResolutionAndSpring() {
    using namespace isodesk::core;

    const DipSize card_dip{208.0f, 148.0f};
    const PxSize card_px = ToPx(card_dip, 1.5f);
    EXPECT_TRUE(card_px.width == 312 && card_px.height == 222);

    const auto r720 = ParseResolutionSpec(" 1280x720 ");
    EXPECT_TRUE(r720.has_value() && r720->width == 1280 && r720->height == 720);

    const auto r1080 = ParseResolutionSpec("1920X1080");
    EXPECT_TRUE(r1080.has_value() && r1080->width == 1920 && r1080->height == 1080);

    EXPECT_TRUE(!ParseResolutionSpec("").has_value());
    EXPECT_TRUE(!ParseResolutionSpec("320x240").has_value());
    EXPECT_TRUE(!ParseResolutionSpec("3840x2160").has_value());
    EXPECT_TRUE(!ParseResolutionSpec("1280x720px").has_value());
    EXPECT_TRUE(!ParseResolutionSpec("1280").has_value());

    Spring1D sp(0.88f, {420.0f, 30.0f});
    sp.SetTarget(1.0f);
    for (int i = 0; i < 90; ++i) {
        (void)sp.Step(1.0f / 60.0f);
    }
    EXPECT_TRUE(sp.IsSettled());
    EXPECT_TRUE(std::abs(sp.Value() - 1.0f) < 0.002f);
}

void TestMcpProtocolAndTextCodec() {
    using namespace isodesk::core;

    const std::string bom_line =
        "\xEF\xBB\xBF"
        R"({"jsonrpc":"2.0","id":42,"method":"tools/call","params":{"name":"desktop_request_human_help","arguments":{"reason":"\u8bf7\u626b\u7801\ud83d\ude80","timeout_sec":90,"mount_paths":["C:\\Work","D:\\Data"]}}})";
    const auto req = McpProtocol::ParseJsonRpcLine(bom_line);
    EXPECT_TRUE(req.has_value());
    EXPECT_TRUE(req->has_id);
    EXPECT_TRUE(req->id_raw_json == "42");
    EXPECT_TRUE(req->method == "tools/call");
    EXPECT_TRUE(req->params.GetString("name") == "desktop_request_human_help");
    const JsonValue* args = req->params.Find("arguments");
    EXPECT_TRUE(args != nullptr);
    EXPECT_TRUE(args->GetString("reason") == "请扫码🚀");
    EXPECT_TRUE(args->GetInt("timeout_sec") == 90);
    const auto mounts = args->GetStringArray("mount_paths");
    EXPECT_TRUE(mounts.size() == 2U && mounts[0] == "C:\\Work" && mounts[1] == "D:\\Data");

    const std::vector<std::uint8_t> raw_bytes = {0xFFU, 0xD8U, 0xFFU, 0xE0U, 0x00U, 0x10U, 0x4AU};
    const std::string b64 = EncodeBase64(raw_bytes);
    EXPECT_TRUE(DecodeBase64(b64) == raw_bytes);

    // Truncating mid-UTF-8 multi-byte character ("中文🚀" = 3 + 3 + 4 bytes) must back off to codepoint boundary.
    const std::string utf8_sample = "中文🚀";
    EXPECT_TRUE(TruncateUtf8Safe(utf8_sample, 5U) == "中");
    EXPECT_TRUE(TruncateUtf8Safe(utf8_sample, 9U) == "中文");
    EXPECT_TRUE(TruncateUtf8Safe(utf8_sample, 10U) == "中文🚀");

    McpToolCallResult call_res{};
    call_res.is_error = false;
    call_res.text_utf8 = "Line 1\nLine 2";
    call_res.image_base64 = b64;
    call_res.image_mime_type = "image/jpeg";
    const auto call_doc = McpProtocol::ParseJson(McpProtocol::BuildToolCallResponse("99", call_res));
    EXPECT_TRUE(call_doc.has_value() && call_doc->GetInt("id") == 99);
}

void TestSelfRegisteringToolRegistry() {
    using namespace isodesk::core;

    struct FakeSink final : ToolExecutionSink {
        std::string last_op;
        JsonValue last_req;

        Result<JsonValue> InvokeWorkerOp(std::string_view op_name, JsonValue req) override {
            last_op = std::string(op_name);
            last_req = req;
            return JsonValue::MakeObject({
                {"ok", JsonValue::MakeBool(true)},
                {"text", JsonValue::MakeString("worker-ok")},
                {"image_base64", JsonValue::MakeString("YWJj")},
                {"mime_type", JsonValue::MakeString("image/jpeg")},
            });
        }
    };

    struct FakeHostController final : isodesk::host::HostSeatController {
        std::string ensured_res;
        int release_calls{0};
        std::int64_t clamped_timeout{0};

        McpToolCallResult EnsureSeatTool(
            std::string_view,
            const std::vector<std::string>&,
            std::string_view resolution) override {
            ensured_res = std::string(resolution);
            return {.is_error = false, .text_utf8 = "ensured"};
        }
        McpToolCallResult ReleaseSeatTool() override {
            ++release_calls;
            return {.is_error = false, .text_utf8 = "released"};
        }
        McpToolCallResult RequestHumanHelpTool(std::string_view, std::int64_t timeout_sec) override {
            clamped_timeout = timeout_sec;
            return {.is_error = false, .text_utf8 = "helped"};
        }
    };

    ToolRegistry custom_reg;
    EXPECT_TRUE(custom_reg.RegisterWorkerProxy(
        ToolSpec{"custom_op", "desc", R"({"type":"object"})"}, "custom_worker_op"));
    // Duplicate tool names must be rejected.
    EXPECT_TRUE(!custom_reg.RegisterWorkerProxy(
        ToolSpec{"custom_op", "dup", R"({"type":"object"})"}, "other_op"));

    FakeSink sink;
    const auto unknown_res = custom_reg.Execute("nonexistent_tool", sink, JsonValue::MakeObject());
    EXPECT_TRUE(unknown_res.is_error);

    FakeHostController host_ctrl;
    const ToolRegistry prod_reg = isodesk::app::BuildDesktopToolRegistry(&host_ctrl);
    const auto list_doc = McpProtocol::ParseJson(prod_reg.BuildToolsListResponse("\"req-7\""));
    EXPECT_TRUE(list_doc.has_value());
    const JsonValue* result_obj = list_doc->Find("result");
    EXPECT_TRUE(result_obj != nullptr);
    const JsonValue* tools_arr = result_obj->Find("tools");
    EXPECT_TRUE(tools_arr != nullptr && tools_arr->IsArray() && tools_arr->arr_val.size() == 9U);

    std::set<std::string> seen_names;
    for (const auto& t : tools_arr->arr_val) {
        seen_names.insert(t.GetString("name"));
        const JsonValue* schema = t.Find("inputSchema");
        EXPECT_TRUE(schema != nullptr && schema->GetString("type") == "object");
    }
    EXPECT_TRUE(seen_names.size() == 9U);

    const auto ensure_res = prod_reg.Execute(
        "desktop_seat_ensure",
        sink,
        JsonValue::MakeObject({{"resolution", JsonValue::MakeString("1280x720")}}));
    EXPECT_TRUE(!ensure_res.is_error && host_ctrl.ensured_res == "1280x720");

    const auto help_res = prod_reg.Execute(
        "desktop_request_human_help",
        sink,
        JsonValue::MakeObject({{"reason", JsonValue::MakeString("2FA")}, {"timeout_sec", JsonValue::MakeInt(99999)}}));
    EXPECT_TRUE(!help_res.is_error && host_ctrl.clamped_timeout == 1800);

    const auto obs_res = prod_reg.Execute(
        "desktop_observe",
        sink,
        JsonValue::MakeObject({{"max_elements", JsonValue::MakeInt(50)}}));
    EXPECT_TRUE(!obs_res.is_error && sink.last_op == "observe" && sink.last_req.GetInt("max_elements") == 50);
    EXPECT_TRUE(obs_res.image_base64 == "YWJj");

    const auto rel_res = prod_reg.Execute("desktop_seat_release", sink, JsonValue::MakeObject());
    EXPECT_TRUE(!rel_res.is_error && host_ctrl.release_calls == 1);
}

void TestDisplayViewportGeometry() {
    using namespace isodesk::core;
    using isodesk::worker::DisplayViewport;

    const PxSize phys_1080{1920, 1080};
    const PxSize log_720{1280, 720};

    // Centered 1280x720 game client at (320, 180) inside 1920x1080 backing desktop locks viewport 1:1 to (320, 180).
    const std::vector<PxRect> game_clients = {{320, 180, 1280, 720}};
    const std::vector<PxRect> game_windows = {{312, 149, 1296, 759}};
    const PxPoint origin = DisplayViewport::ComputeViewportOrigin(phys_1080, log_720, game_clients, game_windows);
    EXPECT_TRUE(origin.x == 320 && origin.y == 180);

    const PxRect log_client = DisplayViewport::TranslateToLogicalRect(game_clients[0], origin);
    EXPECT_TRUE(log_client == (PxRect{0, 0, 1280, 720}));

    const PxPoint phys_center = DisplayViewport::TranslateToPhysicalPoint({640, 360}, origin, phys_1080);
    EXPECT_TRUE(phys_center.x == 960 && phys_center.y == 540);

    // Windows already inside [0, 0, 1280, 720] keep origin anchored at (0, 0).
    const std::vector<PxRect> small_clients = {{40, 60, 800, 500}};
    const std::vector<PxRect> small_windows = {{32, 30, 816, 538}};
    const PxPoint top_left_origin =
        DisplayViewport::ComputeViewportOrigin(phys_1080, log_720, small_clients, small_windows);
    EXPECT_TRUE(top_left_origin.x == 0 && top_left_origin.y == 0);
}

void TestUiaPruningAndIsolatedAppArgs() {
    using namespace isodesk::core;
    using isodesk::worker::ProcessManager;

    std::vector<RawUiaNode> raw_uia = {
        {10, 1, "Pane", "", "", "", {0, 0, 800, 600}, true, false, false},
        {11, 2, "Button", "HiddenBtn", "", "", {10, 10, 80, 30}, true, true, true},
        {12, 2, "Button", "Tiny", "", "", {10, 10, 1, 1}, true, false, true},
        {13, 2, "Button", "确定", "", "okBtn", {200, 300, 100, 40}, true, false, true},
        {14, 2, "Button", "确定", "", "okBtn2", {201, 300, 100, 40}, true, false, true},
        {15, 2, "Edit", "用户名", "alice", "userBox", {200, 180, 220, 32}, true, false, true},
    };
    const auto pruned = AgentSeatModel::PruneAndAnchorUiaTree(raw_uia, 50);
    EXPECT_TRUE(pruned.size() == 2U);
    EXPECT_TRUE(pruned[0].anchor_id == 1U && pruned[0].name_utf8 == "确定");
    EXPECT_TRUE(pruned[1].anchor_id == 2U && pruned[1].value_utf8 == "alice");

    const std::string edge_args = ProcessManager::BuildIsolatedAppArgs(
        "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
        "https://www.bilibili.com",
        "C:\\Iso\\Prof",
        true);
    EXPECT_TRUE(edge_args.find("--user-data-dir=\"C:\\Iso\\Prof\\browser_profile\"") != std::string::npos);
    EXPECT_TRUE(edge_args.find("--remote-debugging-port=0") != std::string::npos);
    EXPECT_TRUE(edge_args.find("--disable-direct-composition") != std::string::npos);
    EXPECT_TRUE(edge_args.find("https://www.bilibili.com") != std::string::npos);

    const std::string custom_udd_args = ProcessManager::BuildIsolatedAppArgs(
        "chrome.exe",
        "--user-data-dir=\"C:\\Custom\\Prof\" https://example.com",
        "C:\\Iso\\Prof",
        true);
    EXPECT_TRUE(custom_udd_args.find("--user-data-dir=\"C:\\Custom\\Prof\"") != std::string::npos);
    EXPECT_TRUE(custom_udd_args.find("browser_profile") == std::string::npos);
    EXPECT_TRUE(custom_udd_args.find("--disable-direct-composition") != std::string::npos);
    EXPECT_TRUE(custom_udd_args.find("--remote-debugging-port=0") != std::string::npos);

    // Stem match must not accidentally trigger VS Code flags on unrelated binaries containing "code".
    const std::string unrelated_args = ProcessManager::BuildIsolatedAppArgs(
        "C:\\Tools\\unicode_converter.exe",
        "--input a.txt",
        "C:\\Iso\\Prof",
        true);
    EXPECT_TRUE(unrelated_args == "--input a.txt");
}

void TestFrameRingPerSlotConsistency() {
    using namespace isodesk;
    namespace fs = std::filesystem;

    const fs::path ring_file = fs::temp_directory_path() /
        (L"isodesk_ring_test_" + std::to_wstring(GetCurrentProcessId()) + L".bin");
    std::error_code ec;
    fs::remove(ring_file, ec);

    {
        win32::FileBackedFrameRing writer;
        win32::FileBackedFrameRing reader;
        EXPECT_TRUE(writer.OpenOrCreate(ring_file.wstring(), true));
        EXPECT_TRUE(reader.OpenOrCreate(ring_file.wstring(), false));

        writer.SetSessionId(12U);
        reader.SetPipTargetFps(core::kPipFpsCompact);
        EXPECT_TRUE(writer.PipTargetFps() == 30U);
        reader.SetPipTargetFps(core::kPipFpsExpanded);
        EXPECT_TRUE(writer.PipTargetFps() == 60U);

        const std::vector<std::uint32_t> frame_a(640U * 480U, 0xFF112233U);
        writer.WriteFrameBgra(frame_a.data(), 640U, 480U, 640U * 4U, core::AgentSeatState::AgentActive, "f1");

        const std::vector<std::uint32_t> frame_b(1280U * 720U, 0xFF445566U);
        writer.WriteFrameBgra(frame_b.data(), 1280U, 720U, 1280U * 4U, core::AgentSeatState::AgentActive, "f2");
        writer.WriteActionMarker(320, 180);

        // Aborted direct write (returning false) must neither advance `frame_seq` nor flip away from `frame_b`.
        EXPECT_TRUE(!writer.WriteFrameDirect(
            800U, 600U, core::AgentSeatState::AgentActive, "aborted", [](std::uint8_t* dst, std::uint32_t) {
                dst[0] = 0x99U;
                return false;
            }));
        EXPECT_TRUE(writer.LatestFrameSeq() == 2ULL);

        std::uint64_t epoch = 0ULL;
        std::uint64_t seq = 0ULL;
        std::uint32_t w = 0U;
        std::uint32_t h = 0U;
        std::uint32_t sess = 0U;
        std::uint32_t sample_px = 0U;
        core::PxPoint act{-1, -1};
        std::uint64_t act_seq = 0ULL;

        EXPECT_TRUE(reader.ViewLatestFrameIfUpdated(
            epoch, seq, act, act_seq, [&](const core::FrameViewDescriptor& view) {
                w = view.width;
                h = view.height;
                sess = view.session_id;
                if (view.pixels_bgra != nullptr) {
                    sample_px = *reinterpret_cast<const std::uint32_t*>(view.pixels_bgra);
                }
            }));
        EXPECT_TRUE(epoch != 0ULL && seq == 2ULL && w == 1280U && h == 720U && sess == 12U);
        EXPECT_TRUE(sample_px == 0xFF445566U);
        EXPECT_TRUE(act.x == 320 && act.y == 180 && act_seq == 1ULL);
        EXPECT_TRUE(!reader.ViewLatestFrameIfUpdated(epoch, seq, act, act_seq, {}));

        const std::uint64_t first_epoch = epoch;
        reader.Close();
        writer.Close();

        // Re-creating the ring starts a fresh `seat_epoch_id`; reader holding old `(first_epoch, seq=2)` must
        // still accept frame #1 of the new seat instead of stalling on stale sequence numbers.
        win32::FileBackedFrameRing writer2;
        win32::FileBackedFrameRing reader2;
        EXPECT_TRUE(writer2.OpenOrCreate(ring_file.wstring(), true));
        EXPECT_TRUE(reader2.OpenOrCreate(ring_file.wstring(), false));
        writer2.SetSessionId(15U);
        writer2.WriteFrameBgra(frame_a.data(), 640U, 480U, 640U * 4U, core::AgentSeatState::AgentActive, "s2_f1");

        EXPECT_TRUE(reader2.ViewLatestFrameIfUpdated(
            epoch, seq, act, act_seq, [&](const core::FrameViewDescriptor& view) {
                w = view.width;
                h = view.height;
                sess = view.session_id;
                sample_px = *reinterpret_cast<const std::uint32_t*>(view.pixels_bgra);
            }));
        EXPECT_TRUE(epoch != first_epoch && seq == 1ULL && w == 640U && h == 480U && sess == 15U);
        EXPECT_TRUE(sample_px == 0xFF112233U);
    }

    fs::remove(ring_file, ec);
    EXPECT_TRUE(!fs::exists(ring_file, ec));
}

void TestGlShmPreGdiCaptureAndGdiBypass() {
    using namespace isodesk;
    namespace fs = std::filesystem;

    const fs::path temp_dir = fs::temp_directory_path() /
        (L"isodesk_gl_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::create_directories(temp_dir, ec);

    struct WindowGuard {
        HWND hwnd{nullptr};
        ~WindowGuard() {
            if (hwnd != nullptr) {
                DestroyWindow(hwnd);
            }
        }
    } wnd{CreateWindowExW(0, L"STATIC", L"gl_test", WS_POPUP, 4, 6, 16, 16, nullptr, nullptr, nullptr, nullptr)};
    EXPECT_TRUE(wnd.hwnd != nullptr);

    {
        worker::GlShmFrameProvider provider;
        const std::string gl_path = provider.Initialize(win32::WideToUtf8(temp_dir.wstring()));
        EXPECT_TRUE(!gl_path.empty());

        win32::UniqueHandle hf(CreateFileW(
            win32::Utf8ToWide(gl_path).c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        win32::UniqueHandle hm(CreateFileMappingW(hf.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
        win32::UniqueMappedView view(MapViewOfFile(hm.get(), FILE_MAP_ALL_ACCESS, 0, 0, core::kExternalFrameTotalBytes));
        EXPECT_TRUE(static_cast<bool>(view));

        const auto hwnd_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(wnd.hwnd));
        auto* hdr = static_cast<core::AgentExternalFrameHeader*>(view.get());
        provider.SetStreamTargetFps(core::kPipFpsCompact);
        EXPECT_TRUE(hdr->stream_target_fps == 30U);

        core::AgentWindowSummary gl_win{};
        gl_win.hwnd_id = hwnd_id;
        gl_win.pid = 4242U;
        gl_win.class_utf8 = "SDL_app";
        gl_win.bounds_px = {4, 6, 16, 16};

        core::AgentWindowSummary gdi_win = gl_win;
        gdi_win.pid = 7777U;
        gdi_win.hwnd_id = 0x7777ULL;
        gdi_win.class_utf8 = "Notepad";

        std::vector<std::uint32_t> canvas(32U * 32U, 0U);
        worker::WindowCaptureContext ctx{};
        ctx.hwnd = wnd.hwnd;
        ctx.window = &gdi_win;
        ctx.is_responsive = true;
        ctx.high_priority_capture = true;
        ctx.canvas_bgra = canvas.data();
        ctx.canvas_w = 32;
        ctx.canvas_h = 32;

        // Standard GDI windows must short-circuit `PreGdi` in 0ms without polling (`R-01`).
        const auto t0 = std::chrono::steady_clock::now();
        EXPECT_TRUE(!provider.ForbidsGdiPrint(ctx));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PreGdi));
        const auto gdi_pre_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        EXPECT_TRUE(gdi_pre_ms < 25);

        // Populate slot 1 as an OpenGL bottom-up frame: bottom GL row (y=0) = red, top GL row (y=15) = blue.
        auto* slot1_px = reinterpret_cast<std::uint32_t*>(
            static_cast<std::uint8_t*>(view.get()) +
            sizeof(core::AgentExternalFrameHeader) +
            core::kAgentFrameSlotBytes);
        std::fill_n(slot1_px, 16U * 16U, 0x002288EEU);
        std::fill_n(slot1_px, 16U, 0x00CC1122U);                 // GL row 0 -> screen bottom row (y = 15)
        std::fill_n(slot1_px + 15U * 16U, 16U, 0x001166FFU);     // GL row 15 -> screen top row (y = 0)
        hdr->pid = 4242U;
        hdr->hwnd_id = hwnd_id;
        hdr->slot_width[1] = 16U;
        hdr->slot_height[1] = 16U;
        hdr->slot_stride_bytes[1] = 64U;
        hdr->slot_flags[1] = core::kExtFrameFlagBottomUp;
        hdr->active_slot = 1U;
        hdr->captured_seq = 1ULL;
        MemoryBarrier();

        ctx.is_responsive = false;
        ctx.high_priority_capture = false;
        ctx.window = &gl_win;
        EXPECT_TRUE(provider.ForbidsGdiPrint(ctx));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PostGdi));

        // Custom-class C++ OpenGL apps with an explicit `hwnd_id` promote that specific HWND to `PreGdi`.
        core::AgentWindowSummary custom_gl_win = gl_win;
        custom_gl_win.class_utf8 = "CustomEngineWnd";
        ctx.window = &custom_gl_win;
        EXPECT_TRUE(provider.ForbidsGdiPrint(ctx));

        // Same-process Win32/AWT dialogs with a different `hwnd_id` (or when Java probe sets `hwnd_id == 0`)
        // must NOT be hijacked by the 3D OpenGL buffer (`F-01`).
        core::AgentWindowSummary same_pid_dialog = gl_win;
        same_pid_dialog.hwnd_id = 0x9999ULL;
        same_pid_dialog.class_utf8 = "#32770";
        ctx.window = &same_pid_dialog;
        EXPECT_TRUE(!provider.ForbidsGdiPrint(ctx));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PreGdi));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PostGdi));

        hdr->hwnd_id = 0ULL; // Java `-javaagent` probe mode
        MemoryBarrier();
        ctx.window = &gl_win;
        EXPECT_TRUE(provider.ForbidsGdiPrint(ctx));
        ctx.window = &same_pid_dialog;
        EXPECT_TRUE(!provider.ForbidsGdiPrint(ctx));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PreGdi));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PostGdi));
        hdr->hwnd_id = hwnd_id;
        MemoryBarrier();

        core::AgentWindowSummary wrong_owner = gdi_win;
        ctx.window = &wrong_owner;
        EXPECT_TRUE(!provider.ForbidsGdiPrint(ctx));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PreGdi));
        EXPECT_TRUE(!provider.TryCapture(ctx, worker::CaptureStage::PostGdi));

        // Verify direct-to-viewport `canvas_origin` offset + 1-pass Y-flip + 0xFF alpha stamp.
        std::vector<std::uint32_t> direct_slot(16U * 16U, 0U);
        ctx.window = &gl_win;
        ctx.canvas_bgra = direct_slot.data();
        ctx.canvas_w = 16;
        ctx.canvas_h = 16;
        ctx.canvas_origin = {4, 6};
        ctx.viewport_rect = {4, 6, 16, 16};
        ctx.allow_unchanged_skip = true;
        EXPECT_TRUE(provider.TryCapture(ctx, worker::CaptureStage::PreGdi));
        EXPECT_TRUE(ctx.content_captured && !ctx.unchanged_since_last_push);
        EXPECT_TRUE(direct_slot[0] == 0xFF1166FFU);
        EXPECT_TRUE(direct_slot[15U * 16U] == 0xFFCC1122U);

        // Next PiP tick with unchanged `captured_seq` must short-circuit without re-copying pixels.
        ctx.content_captured = false;
        ctx.unchanged_since_last_push = false;
        direct_slot[0] = 0U;
        EXPECT_TRUE(provider.TryCapture(ctx, worker::CaptureStage::PreGdi));
        EXPECT_TRUE(ctx.content_captured && ctx.unchanged_since_last_push);
        EXPECT_TRUE(direct_slot[0] == 0U);
    }

    fs::remove_all(temp_dir, ec);
    EXPECT_TRUE(!fs::exists(temp_dir, ec));
}

void TestWindowScopedFrameCachePolicy() {
    using isodesk::worker::ScreenCompositor;

    std::uint64_t cached_hwnd = 0ULL;
    int streak = 0;
    bool should_store = false;

    // Splash window `0x100` renders a valid loading frame.
    EXPECT_TRUE(!ScreenCompositor::EvaluateFrameCachePolicy(0x100ULL, true, cached_hwnd, streak, should_store));
    EXPECT_TRUE(should_store && cached_hwnd == 0x100ULL && streak == 0);

    // Transient black frames on the SAME window `0x100` hold the previous valid frame up to `kMaxBlackFallbackStreak`.
    for (int i = 0; i < ScreenCompositor::kMaxBlackFallbackStreak; ++i) {
        EXPECT_TRUE(ScreenCompositor::EvaluateFrameCachePolicy(0x100ULL, false, cached_hwnd, streak, should_store));
        EXPECT_TRUE(!should_store);
    }
    // Once TTL expires, fallback releases so intentional dark scenes are not frozen forever.
    EXPECT_TRUE(!ScreenCompositor::EvaluateFrameCachePolicy(0x100ULL, false, cached_hwnd, streak, should_store));

    // Re-prime splash window `0x100`, then switch to newly created main game window `0x200`:
    // splash screen cache MUST immediately invalidate rather than sticking onto `0x200`.
    EXPECT_TRUE(!ScreenCompositor::EvaluateFrameCachePolicy(0x100ULL, true, cached_hwnd, streak, should_store));
    EXPECT_TRUE(!ScreenCompositor::EvaluateFrameCachePolicy(0x200ULL, false, cached_hwnd, streak, should_store));
    EXPECT_TRUE(!should_store && cached_hwnd == 0ULL);
}

} // namespace

int main() {
    TestTypesDpiResolutionAndSpring();
    TestMcpProtocolAndTextCodec();
    TestSelfRegisteringToolRegistry();
    TestDisplayViewportGeometry();
    TestUiaPruningAndIsolatedAppArgs();
    TestFrameRingPerSlotConsistency();
    TestGlShmPreGdiCaptureAndGdiBypass();
    TestWindowScopedFrameCachePolicy();

    if (g_failures == 0) {
        std::cout << "[PASS] All iso_core unit tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " test assertions failed.\n";
    return 1;
}
