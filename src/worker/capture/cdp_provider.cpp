#include "worker/capture/cdp_provider.hpp"

#include "core/mcp_protocol.hpp"
#include "core/text_codec.hpp"
#include "win32/utf8.hpp"
#include "win32/wic_codec.hpp"

#include <winhttp.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <vector>

namespace isodesk::worker {

namespace {

struct WinHttpDeleter {
    void operator()(HINTERNET h) const noexcept {
        if (h != nullptr) {
            WinHttpCloseHandle(h);
        }
    }
};
using UniqueWinHttp = std::unique_ptr<void, WinHttpDeleter>;

bool ReadDevToolsPortFile(
    const std::filesystem::path& port_file,
    int& out_port,
    std::string& out_browser_ws_path) noexcept {
    out_port = 0;
    out_browser_ws_path.clear();
    std::error_code ec;
    if (!std::filesystem::exists(port_file, ec)) {
        return false;
    }
    std::ifstream in(port_file, std::ios::in);
    std::string port_line;
    if (!std::getline(in, port_line)) {
        return false;
    }
    const int p = std::atoi(port_line.c_str());
    if (p <= 0 || p > 65535) {
        return false;
    }
    out_port = p;
    std::string ws_line;
    if (std::getline(in, ws_line)) {
        while (!ws_line.empty() && (ws_line.back() == '\r' || ws_line.back() == '\n' || ws_line.back() == ' ')) {
            ws_line.pop_back();
        }
        if (ws_line.starts_with("/devtools/")) {
            out_browser_ws_path = std::move(ws_line);
        }
    }
    return true;
}

bool DiscoverChromiumDebugEndpoint(
    std::string_view profile_dir_utf8,
    int& out_port,
    std::string& out_browser_ws_path) noexcept {
    std::error_code ec;
    if (!profile_dir_utf8.empty()) {
        const std::filesystem::path base(win32::Utf8ToWide(profile_dir_utf8));
        if (ReadDevToolsPortFile(base / L"browser_profile" / L"DevToolsActivePort", out_port, out_browser_ws_path) ||
            ReadDevToolsPortFile(base / L"vscode_profile" / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
            return true;
        }
        for (const auto& entry : std::filesystem::directory_iterator(base, ec)) {
            if (entry.is_directory(ec) &&
                ReadDevToolsPortFile(entry.path() / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
                return true;
            }
        }
    }

    wchar_t tmp_buf[MAX_PATH * 2]{};
    const DWORD tmp_len = GetTempPathW(static_cast<DWORD>(std::size(tmp_buf)), tmp_buf);
    if (tmp_len > 0 && tmp_len < std::size(tmp_buf)) {
        for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(tmp_buf), ec)) {
            if (entry.is_directory(ec) &&
                ReadDevToolsPortFile(entry.path() / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
                return true;
            }
        }
    }

    wchar_t lad_buf[MAX_PATH * 2]{};
    const DWORD lad_len = GetEnvironmentVariableW(L"LOCALAPPDATA", lad_buf, static_cast<DWORD>(std::size(lad_buf)));
    if (lad_len > 0 && lad_len < std::size(lad_buf)) {
        const std::filesystem::path lad(lad_buf);
        if (ReadDevToolsPortFile(lad / L"Microsoft" / L"Edge" / L"User Data" / L"DevToolsActivePort", out_port, out_browser_ws_path) ||
            ReadDevToolsPortFile(lad / L"Google" / L"Chrome" / L"User Data" / L"DevToolsActivePort", out_port, out_browser_ws_path)) {
            return true;
        }
    }
    return false;
}

bool HttpGetLocalJson(HINTERNET conn, const wchar_t* path_w, std::string& out_json) {
    out_json.clear();
    UniqueWinHttp req(WinHttpOpenRequest(
        conn, L"GET", path_w, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
    if (!req) return false;
    if (!WinHttpSendRequest(req.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.get(), nullptr)) {
        return false;
    }
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.get(), &avail) || avail == 0) break;
        const std::size_t old_sz = out_json.size();
        out_json.resize(old_sz + avail);
        DWORD read_n = 0;
        if (!WinHttpReadData(req.get(), out_json.data() + old_sz, avail, &read_n) || read_n == 0) {
            out_json.resize(old_sz);
            break;
        }
        out_json.resize(old_sz + read_n);
    }
    return !out_json.empty();
}

} // namespace

// Non-exclusive browser-level CDP WebSocket (`Target.attachToTarget(flatten:true)`) so Playwright / DevTools stay attached.
struct CdpFrameProvider::ClientImpl {
    UniqueWinHttp session;
    UniqueWinHttp conn;
    UniqueWinHttp ws;
    int connected_port{0};
    std::string connected_path;
    std::string attached_target_id;
    std::string flat_session_id;
    int next_id{1};
    std::vector<char> rx_chunk;

    ClientImpl() : rx_chunk(64 * 1024) {}
    ~ClientImpl() { Reset(); }

    void Reset() noexcept {
        if (ws) {
            (void)WinHttpWebSocketClose(ws.get(), WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        }
        ws.reset();
        conn.reset();
        session.reset();
        connected_port = 0;
        connected_path.clear();
        attached_target_id.clear();
        flat_session_id.clear();
    }

    bool EnsureConnected(int port, const std::string& ws_path) noexcept {
        if (ws && connected_port == port && connected_path == ws_path) {
            return true;
        }
        Reset();
        if (port <= 0 || ws_path.empty()) {
            return false;
        }
        session.reset(WinHttpOpen(
            L"IsoDeskWorker/2.0",
            WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
        if (!session) return false;
        WinHttpSetTimeouts(session.get(), 120, 120, 400, 900);

        conn.reset(WinHttpConnect(session.get(), L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
        if (!conn) {
            Reset();
            return false;
        }

        const std::wstring wpath = win32::Utf8ToWide(ws_path);
        UniqueWinHttp up_req(WinHttpOpenRequest(
            conn.get(), L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
        if (!up_req ||
            !WinHttpSetOption(up_req.get(), WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(up_req.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(up_req.get(), nullptr)) {
            Reset();
            return false;
        }

        ws.reset(WinHttpWebSocketCompleteUpgrade(up_req.get(), 0));
        up_req.reset();
        if (!ws) {
            Reset();
            return false;
        }
        connected_port = port;
        connected_path = ws_path;
        return true;
    }

    std::optional<core::JsonValue> CallRpc(const std::string& req_json, int expected_id) {
        if (!ws) return std::nullopt;
        if (WinHttpWebSocketSend(
                ws.get(),
                WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                const_cast<char*>(req_json.data()),
                static_cast<DWORD>(req_json.size())) != NO_ERROR) {
            return std::nullopt;
        }

        for (int msg_idx = 0; msg_idx < 32; ++msg_idx) {
            std::string msg_buf;
            msg_buf.reserve(64 * 1024);
            for (int frag = 0; frag < 256; ++frag) {
                DWORD got = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE btype = WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
                if (WinHttpWebSocketReceive(
                        ws.get(),
                        rx_chunk.data(),
                        static_cast<DWORD>(rx_chunk.size()),
                        &got,
                        &btype) != NO_ERROR) {
                    return std::nullopt;
                }
                if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                    return std::nullopt;
                }
                if (got > 0) {
                    msg_buf.append(rx_chunk.data(), got);
                }
                if (btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                    break;
                }
            }
            const auto doc = core::McpProtocol::ParseJson(msg_buf);
            if (doc && doc->IsObject() && doc->GetInt("id", -1) == expected_id) {
                return doc;
            }
        }
        return std::nullopt;
    }

    bool CaptureViaBrowserWsOnce(int port, const std::string& browser_ws_path, std::vector<std::uint8_t>& out_jpg) {
        if (!EnsureConnected(port, browser_ws_path)) {
            return false;
        }

        const int id_targets = next_id++;
        const auto targets_doc = CallRpc(
            std::format(R"({{"id":{},"method":"Target.getTargets"}})", id_targets),
            id_targets);
        if (!targets_doc) return false;
        const core::JsonValue* t_res = targets_doc->Find("result");
        const core::JsonValue* t_arr = (t_res != nullptr) ? t_res->Find("targetInfos") : nullptr;
        if (t_arr == nullptr || !t_arr->IsArray()) return false;

        std::string chosen_tid;
        for (const auto& item : t_arr->arr_val) {
            if (item.GetString("type") == "page") {
                const std::string u = item.GetString("url");
                const std::string tid = item.GetString("targetId");
                if (tid.empty() || u.starts_with("devtools://")) continue;
                if (chosen_tid.empty() || !u.starts_with("about:blank")) {
                    chosen_tid = tid;
                    if (!u.starts_with("about:blank")) break;
                }
            }
        }
        if (chosen_tid.empty()) return false;

        if (chosen_tid != attached_target_id || flat_session_id.empty()) {
            const int id_att = next_id++;
            const auto att_doc = CallRpc(
                std::format(
                    R"({{"id":{},"method":"Target.attachToTarget","params":{{"targetId":"{}","flatten":true}}}})",
                    id_att,
                    core::McpProtocol::EscapeJsonString(chosen_tid)),
                id_att);
            if (!att_doc) return false;
            const core::JsonValue* a_res = att_doc->Find("result");
            if (a_res == nullptr) return false;
            flat_session_id = a_res->GetString("sessionId");
            if (flat_session_id.empty()) return false;
            attached_target_id = chosen_tid;
        }

        const int id_cap = next_id++;
        const auto cap_doc = CallRpc(
            std::format(
                R"({{"id":{},"sessionId":"{}","method":"Page.captureScreenshot","params":{{"format":"jpeg","quality":82}}}})",
                id_cap,
                core::McpProtocol::EscapeJsonString(flat_session_id)),
            id_cap);
        if (!cap_doc) {
            attached_target_id.clear();
            flat_session_id.clear();
            return false;
        }
        const core::JsonValue* c_res = cap_doc->Find("result");
        if (c_res == nullptr) {
            attached_target_id.clear();
            flat_session_id.clear();
            return false;
        }
        const std::string b64 = c_res->GetString("data");
        if (b64.empty()) return false;
        out_jpg = core::DecodeBase64(b64);
        return out_jpg.size() >= 64U;
    }

    bool CaptureActivePageJpeg(int port, std::string browser_ws_path, std::vector<std::uint8_t>& out_jpg) noexcept {
        try {
            out_jpg.clear();
            if (port <= 0) return false;

            if (browser_ws_path.empty()) {
                UniqueWinHttp s(WinHttpOpen(
                    L"IsoDeskWorker/2.0",
                    WINHTTP_ACCESS_TYPE_NO_PROXY,
                    WINHTTP_NO_PROXY_NAME,
                    WINHTTP_NO_PROXY_BYPASS,
                    0));
                if (s) {
                    WinHttpSetTimeouts(s.get(), 120, 120, 350, 700);
                    UniqueWinHttp c(WinHttpConnect(s.get(), L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
                    std::string ver_json;
                    if (c && HttpGetLocalJson(c.get(), L"/json/version", ver_json)) {
                        if (const auto vdoc = core::McpProtocol::ParseJson(ver_json); vdoc && vdoc->IsObject()) {
                            const std::string wsu = vdoc->GetString("webSocketDebuggerUrl");
                            if (const auto sp = wsu.find("/devtools/"); sp != std::string::npos) {
                                browser_ws_path = wsu.substr(sp);
                            }
                        }
                    }
                }
            }

            if (!browser_ws_path.empty()) {
                if (CaptureViaBrowserWsOnce(port, browser_ws_path, out_jpg)) return true;
                Reset();
                if (CaptureViaBrowserWsOnce(port, browser_ws_path, out_jpg)) return true;
                Reset();
            }

            UniqueWinHttp s(WinHttpOpen(
                L"IsoDeskWorker/2.0",
                WINHTTP_ACCESS_TYPE_NO_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0));
            if (!s) return false;
            WinHttpSetTimeouts(s.get(), 120, 120, 400, 900);
            UniqueWinHttp c(WinHttpConnect(s.get(), L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0));
            if (!c) return false;

            std::string list_json;
            if (!HttpGetLocalJson(c.get(), L"/json/list", list_json)) return false;
            const auto list_doc = core::McpProtocol::ParseJson(list_json);
            if (!list_doc || !list_doc->IsArray()) return false;

            std::string page_ws_path;
            for (const auto& entry : list_doc->arr_val) {
                if (entry.GetString("type") == "page") {
                    const std::string u = entry.GetString("url");
                    const std::string wsu = entry.GetString("webSocketDebuggerUrl");
                    if (!wsu.empty() && !u.starts_with("devtools://")) {
                        if (const auto sp = wsu.find("/devtools/"); sp != std::string::npos) {
                            page_ws_path = wsu.substr(sp);
                            if (!u.starts_with("about:blank")) break;
                        }
                    }
                }
            }
            if (page_ws_path.empty()) return false;

            if (!EnsureConnected(port, page_ws_path)) return false;
            const int id_cap = next_id++;
            const auto cap_doc = CallRpc(
                std::format(
                    R"({{"id":{},"method":"Page.captureScreenshot","params":{{"format":"jpeg","quality":82}}}})",
                    id_cap),
                id_cap);
            Reset();
            if (!cap_doc) return false;
            const core::JsonValue* res_obj = cap_doc->Find("result");
            if (res_obj == nullptr) return false;
            out_jpg = core::DecodeBase64(res_obj->GetString("data"));
            return out_jpg.size() >= 64U;
        } catch (...) {
            Reset();
            return false;
        }
    }
};

CdpFrameProvider::CdpFrameProvider(std::string_view profile_dir_utf8)
    : profile_dir_utf8_(profile_dir_utf8)
    , client_(std::make_unique<ClientImpl>()) {}

CdpFrameProvider::~CdpFrameProvider() = default;

bool CdpFrameProvider::SupportsDirectViewportCapture(const WindowCaptureContext& ctx) const noexcept {
    return ctx.total_windows == 1U &&
           !ctx.annotate_som &&
           ctx.window != nullptr &&
           ctx.window->class_utf8 == "Chrome_WidgetWin_1";
}

bool CdpFrameProvider::TryCapture(WindowCaptureContext& ctx, CaptureStage stage) noexcept {
    if (ctx.window == nullptr || ctx.window->class_utf8 != "Chrome_WidgetWin_1" || ctx.wic == nullptr) {
        return false;
    }

    const bool full_bleed_pip = (ctx.total_windows == 1U && !ctx.annotate_som);
    const CaptureStage expected_stage = full_bleed_pip ? CaptureStage::PreGdi : CaptureStage::PostGdi;
    if (stage != expected_stage || (ctx.content_captured && !full_bleed_pip)) {
        return false;
    }

    int cdp_port = 0;
    std::string browser_ws_path;
    if (!DiscoverChromiumDebugEndpoint(profile_dir_utf8_, cdp_port, browser_ws_path)) {
        return false;
    }

    std::vector<std::uint8_t> jpg_bytes;
    if (!client_->CaptureActivePageJpeg(cdp_port, browser_ws_path, jpg_bytes)) {
        return false;
    }

    core::PxRect doc_rc{
        ctx.viewport_rect.x,
        ctx.viewport_rect.y + 79,
        ctx.viewport_rect.width,
        std::max(16, ctx.viewport_rect.height - 79),
    };
    HWND rwh = FindWindowExW(ctx.hwnd, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr);
    RECT rrc{};
    if (rwh != nullptr && GetWindowRect(rwh, &rrc) &&
        (rrc.right - rrc.left) > 64 && (rrc.bottom - rrc.top) > 64) {
        doc_rc = {rrc.left, rrc.top, rrc.right - rrc.left, rrc.bottom - rrc.top};
    } else if (GetWindowRect(ctx.hwnd, &rrc) && (rrc.bottom - rrc.top) > 120) {
        doc_rc = {rrc.left, rrc.top + 79, rrc.right - rrc.left, rrc.bottom - (rrc.top + 79)};
    }

    const core::PxRect screen_dst = full_bleed_pip ? ctx.viewport_rect : doc_rc;
    const core::PxRect canvas_dst{
        screen_dst.x - ctx.canvas_origin.x,
        screen_dst.y - ctx.canvas_origin.y,
        screen_dst.width,
        screen_dst.height,
    };
    if (!win32::DecodeJpegIntoBgraRect(ctx.wic, jpg_bytes, ctx.canvas_bgra, ctx.canvas_w, ctx.canvas_h, canvas_dst)) {
        return false;
    }

    if (full_bleed_pip && ctx.out_full_bleed_doc_rect != nullptr) {
        *ctx.out_full_bleed_doc_rect = doc_rc;
    }
    ctx.content_captured = true;
    return true;
}

} // namespace isodesk::worker
