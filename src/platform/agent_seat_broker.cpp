#include "platform/agent_seat_broker.hpp"

#include "core/log.hpp"
#include "platform/encoding.hpp"

#include <chrono>
#include <filesystem>
#include <format>

namespace peek::platform {

namespace {

std::atomic<AgentSeatBroker*> g_active_broker{nullptr};

std::filesystem::path ResolveSiblingExecutable(const wchar_t* exe_name) {
    wchar_t self_buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_buf, static_cast<DWORD>(std::size(self_buf)));
    if (len == 0 || len >= std::size(self_buf)) {
        return exe_name;
    }
    return std::filesystem::path(self_buf).parent_path() / exe_name;
}

} // namespace

AgentSeatBroker::~AgentSeatBroker() {
    StopServer();
}

void AgentSeatBroker::ShutdownGlobalFailSafe() noexcept {
    if (AgentSeatBroker* b = g_active_broker.exchange(nullptr, std::memory_order_acq_rel); b != nullptr) {
        b->StopServer();
    }
    MxcFfiRuntime::RecoverStaleAgentSeatOnStartup();
}

bool AgentSeatBroker::StartServer(HWND notify_hwnd, UINT notify_msg) noexcept {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    notify_hwnd_ = notify_hwnd;
    notify_msg_ = notify_msg;
    broker_pipe_name_ = AgentIpc::BuildDefaultBrokerPipeName();
    g_active_broker.store(this, std::memory_order_release);

    try {
        accept_thread_ = std::thread(&AgentSeatBroker::AcceptLoop, this);
    } catch (...) {
        running_.store(false, std::memory_order_release);
        g_active_broker.store(nullptr, std::memory_order_release);
        return false;
    }
    return true;
}

void AgentSeatBroker::StopServer() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (seat_live_) {
            TeardownSeatLocked();
        }
        return;
    }

    AgentSeatBroker* expected = this;
    (void)g_active_broker.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    {
        std::scoped_lock hlk(human_mutex_);
        human_cancelled_ = true;
        awaiting_human_ = false;
        ai_paused_by_human_ = false;
    }
    human_cv_.notify_all();

    // Unblock blocking ConnectNamedPipeW by briefly poking our own pipe endpoint
    if (!broker_pipe_name_.empty()) {
        UniqueHandle poke = AgentIpc::ConnectPipeClient(broker_pipe_name_, 80);
        (void)poke;
    }

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }

    {
        std::scoped_lock lk(worker_rpc_mutex_);
        TeardownSeatLocked();
    }
}

void AgentSeatBroker::AcceptLoop() {
    while (running_.load(std::memory_order_acquire)) {
        UniqueHandle pipe = AgentIpc::CreateSecurePipeServer(broker_pipe_name_);
        if (!pipe) {
            Sleep(100);
            continue;
        }

        const BOOL connected = ConnectNamedPipe(pipe.get(), nullptr)
            ? TRUE
            : (GetLastError() == ERROR_PIPE_CONNECTED ? TRUE : FALSE);
        if (!connected || !running_.load(std::memory_order_acquire)) {
            break;
        }

        try {
            std::thread(&AgentSeatBroker::HandleClientPipe, this, std::move(pipe)).detach();
        } catch (...) {
        }
    }
}

void AgentSeatBroker::HandleClientPipe(UniqueHandle client_pipe) {
    std::string req_str;
    while (running_.load(std::memory_order_acquire) &&
           AgentIpc::RecvFramedMessage(client_pipe.get(), req_str)) {
        const auto doc = core::McpProtocol::ParseJson(req_str);
        if (!doc || !doc->IsObject()) {
            break;
        }
        const std::string tool_name = doc->GetString("tool");
        const core::JsonValue* args_ptr = doc->Find("arguments");
        const core::JsonValue empty_args = core::JsonValue::MakeObject();

        const core::McpToolCallResult res = HandleToolCall(
            tool_name,
            args_ptr != nullptr ? *args_ptr : empty_args);

        core::JsonValue reply = core::JsonValue::MakeObject({
            {"is_error", core::JsonValue::MakeBool(res.is_error)},
            {"text", core::JsonValue::MakeString(res.text_utf8)},
            {"image_base64", core::JsonValue::MakeString(res.image_base64)},
            {"mime_type", core::JsonValue::MakeString(res.image_mime_type)},
        });
        if (!AgentIpc::SendFramedMessage(client_pipe.get(), core::McpProtocol::SerializeJson(reply))) {
            break;
        }
    }
    FlushFileBuffers(client_pipe.get());
    DisconnectNamedPipe(client_pipe.get());
}

void AgentSeatBroker::NotifyUi() const noexcept {
    if (notify_hwnd_ != nullptr && notify_msg_ != 0 && IsWindow(notify_hwnd_)) {
        PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
    }
}

core::AgentSeatStatusSnapshot AgentSeatBroker::GetStatusSnapshot() const {
    std::scoped_lock lk(status_mutex_);
    return status_;
}

core::Status AgentSeatBroker::EnsureSeatLocked(
    std::string_view preferred_backend,
    const std::vector<std::string>& mount_paths,
    std::string_view resolution) {
    auto persist_all_grants = [&](std::uint32_t sess_id) {
        MxcFfiRuntime::PersistActiveSeatForFailSafe(
            prov_info_.sandbox_id,
            prov_info_.agent_user_sid,
            exchange_dir_utf8_,
            granted_mount_dirs_,
            granted_ancestor_dirs_,
            sess_id);
    };

    if (mirror_mode_) {
        frame_ring_.Close();
        mirror_mode_ = false;
        mirror_owner_pid_ = 0;
        exchange_dir_utf8_.clear();
    }

    if (seat_live_ && worker_pipe_) {
        // Grant any newly requested mount_paths dynamically (including non-inheriting ancestor traverse ACEs)
        if (!prov_info_.agent_user_sid.empty()) {
            for (const auto& mp : mount_paths) {
                if (std::find(granted_mount_dirs_.begin(), granted_mount_dirs_.end(), mp) ==
                    granted_mount_dirs_.end()) {
                    if (MxcFfiRuntime::GrantDirectoryAccessToSid(
                            mp, prov_info_.agent_user_sid, true, &granted_ancestor_dirs_)) {
                        granted_mount_dirs_.push_back(mp);
                    }
                }
            }
            persist_all_grants(GetStatusSnapshot().session_id);
        }
        if (!resolution.empty()) {
            (void)CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("hello")},
                {"resolution", core::JsonValue::MakeString(resolution)},
            }));
        }
        return {};
    }

    TeardownSeatLocked();

    {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Starting;
        status_.last_tool_utf8 = "正在初始化隔离桌面工位...";
    }
    NotifyUi();

    const std::filesystem::path worker_src = ResolveSiblingExecutable(L"IsoDeskWorker.exe");
    std::error_code ec;
    if (!std::filesystem::exists(worker_src, ec)) {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Faulted;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "IsoDeskWorker.exe not found next to IsoDesk executable"));
    }

    // Create space-free shared exchange folder under C:\Users\Public\IsoDesk\Seats\seat_<pid>_<tick>
    const std::string seat_tag = std::format("seat_{}_{}", GetCurrentProcessId(), GetTickCount64() & 0xFFFFFU);
    const std::filesystem::path exchange_dir =
        std::filesystem::path(L"C:\\Users\\Public\\IsoDesk\\Seats") / Utf8ToWide(seat_tag);
    std::filesystem::create_directories(exchange_dir, ec);
    exchange_dir_utf8_ = WideToUtf8(exchange_dir.wstring());

    const std::filesystem::path staged_worker = exchange_dir / L"IsoDeskWorker.exe";
    const std::filesystem::path ring_path = exchange_dir / L"frame_ring.bin";
    const std::filesystem::path profile_dir = exchange_dir / L"profiles";
    std::filesystem::create_directories(profile_dir, ec);
    std::filesystem::copy_file(worker_src, staged_worker, std::filesystem::copy_options::overwrite_existing, ec);
    const std::filesystem::path tap_jar_src = ResolveSiblingExecutable(L"isodesk-lwjgl-tap.jar");
    if (std::filesystem::exists(tap_jar_src, ec)) {
        std::filesystem::copy_file(
            tap_jar_src,
            exchange_dir / L"isodesk-lwjgl-tap.jar",
            std::filesystem::copy_options::overwrite_existing,
            ec);
    }

    if (!frame_ring_.OpenOrCreate(ring_path.wstring(), true)) {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Faulted;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed to initialize file-backed shared frame ring"));
    }

    const bool want_iso = (preferred_backend != "host_window");
    const bool can_iso = want_iso && mxc_.IsIsolationSessionAvailable();
    if (preferred_backend == "isolation_session" && !can_iso) {
        frame_ring_.Close();
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Faulted;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "MXC IsolationSession is not available on this Windows host"));
    }

    const std::wstring worker_pipe_name = Utf8ToWide(
        std::format("\\\\.\\pipe\\IsoDesk_Worker_{}", seat_tag));

    if (can_iso) {
        auto prov_res = mxc_.ProvisionIsolationSession();
        if (!prov_res) {
            frame_ring_.Close();
            std::filesystem::remove_all(exchange_dir, ec);
            std::scoped_lock slk(status_mutex_);
            status_.state = core::AgentSeatState::Faulted;
            return std::unexpected(prov_res.error());
        }
        prov_info_ = std::move(*prov_res);

        // Grant dynamically created Agent SID access to exchange_dir, frame_ring.bin, and explicit mount_paths
        (void)MxcFfiRuntime::GrantDirectoryAccessToSid(exchange_dir_utf8_, prov_info_.agent_user_sid, true);
        (void)MxcFfiRuntime::GrantDirectoryAccessToSid(WideToUtf8(ring_path.wstring()), prov_info_.agent_user_sid, true);
        for (const auto& mp : mount_paths) {
            if (MxcFfiRuntime::GrantDirectoryAccessToSid(
                    mp, prov_info_.agent_user_sid, true, &granted_ancestor_dirs_)) {
                granted_mount_dirs_.push_back(mp);
            }
        }
        persist_all_grants(0);

        UniqueHandle srv_pipe = AgentIpc::CreateSecurePipeServer(
            worker_pipe_name,
            prov_info_.agent_user_sid,
            1);
        if (!srv_pipe) {
            TeardownSeatLocked();
            return std::unexpected(core::Error::Make(
                core::ErrorDomain::PlatformWin32,
                core::ErrorCode::SystemCallFailed,
                "Failed to create SDDL worker pipe"));
        }

        auto start_st = mxc_.StartSession(prov_info_.sandbox_id);
        if (!start_st) {
            TeardownSeatLocked();
            return start_st;
        }

        // Note: all 3 paths are guaranteed space-free (`C:\Users\Public\PeekDeck\Seats\seat_...`),
        // avoiding cmd.exe /c outer-quote stripping inside MXC IsolationSession!
        const std::string cmd_line = std::format(
            "{} {} {} {}",
            WideToUtf8(staged_worker.wstring()),
            WideToUtf8(worker_pipe_name),
            WideToUtf8(ring_path.wstring()),
            WideToUtf8(profile_dir.wstring()));

        std::atomic<bool> pipe_connected{false};
        std::thread connect_waiter([&]() {
            if (ConnectNamedPipe(srv_pipe.get(), nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                pipe_connected.store(true, std::memory_order_release);
            }
        });

        auto spawn_res = mxc_.SpawnWorkerInSession(prov_info_.sandbox_id, cmd_line);
        if (!spawn_res) {
            CancelIoEx(srv_pipe.get(), nullptr);
            if (connect_waiter.joinable()) connect_waiter.join();
            TeardownSeatLocked();
            return std::unexpected(spawn_res.error());
        }
        mxc_worker_proc_ = std::move(*spawn_res);

        // Wait up to 6s for Worker inside Session N to connect back
        for (int i = 0; i < 120 && !pipe_connected.load(std::memory_order_acquire); ++i) {
            Sleep(50);
        }
        if (!pipe_connected.load(std::memory_order_acquire)) {
            CancelIoEx(srv_pipe.get(), nullptr);
        }
        if (connect_waiter.joinable()) {
            connect_waiter.join();
        }
        if (!pipe_connected.load(std::memory_order_acquire)) {
            TeardownSeatLocked();
            return std::unexpected(core::Error::Make(
                core::ErrorDomain::PlatformWin32,
                core::ErrorCode::SystemCallFailed,
                "Timed out waiting for PeekDeckWorker inside IsolationSession"));
        }

        worker_pipe_ = std::move(srv_pipe);
        seat_live_ = true;

        std::uint32_t worker_session_id = 0;
        if (auto ping_res = CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("hello")},
                {"resolution", core::JsonValue::MakeString(resolution)},
            }));
            ping_res) {
            worker_session_id = static_cast<std::uint32_t>(ping_res->GetInt("session_id", 0));
        }

        {
            std::scoped_lock slk(status_mutex_);
            status_.state = core::AgentSeatState::Idle;
            status_.backend = core::AgentBackendKind::IsolationSession;
            status_.session_id = worker_session_id;
            status_.seat_id_utf8 = prov_info_.sandbox_id;
            status_.agent_user_utf8 = prov_info_.agent_user_name;
            status_.last_tool_utf8 = "隔离工位已就绪";
        }
        persist_all_grants(worker_session_id);
        NotifyUi();
        return {};
    }

    // Fallback: HostWindowBackend (non-stealing background worker in current session)
    UniqueHandle srv_pipe = AgentIpc::CreateSecurePipeServer(worker_pipe_name, {}, 1);
    if (!srv_pipe) {
        TeardownSeatLocked();
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed to create fallback worker pipe"));
    }

    std::atomic<bool> pipe_connected{false};
    std::thread connect_waiter([&]() {
        if (ConnectNamedPipe(srv_pipe.get(), nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            pipe_connected.store(true, std::memory_order_release);
        }
    });

    std::wstring cmd_w = std::format(
        L"\"{}\" \"{}\" \"{}\" \"{}\" --host-mode",
        staged_worker.wstring(),
        worker_pipe_name,
        ring_path.wstring(),
        profile_dir.wstring());
    std::vector<wchar_t> cmd_mut(cmd_w.begin(), cmd_w.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{.cb = sizeof(si)};
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        staged_worker.c_str(),
        cmd_mut.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (ok) {
        if (pi.hThread != nullptr) CloseHandle(pi.hThread);
        fallback_worker_proc_.reset(pi.hProcess);
    }

    for (int i = 0; i < 80 && !pipe_connected.load(std::memory_order_acquire); ++i) {
        Sleep(40);
    }
    if (!pipe_connected.load(std::memory_order_acquire)) {
        CancelIoEx(srv_pipe.get(), nullptr);
    }
    if (connect_waiter.joinable()) {
        connect_waiter.join();
    }
    if (!ok || !pipe_connected.load(std::memory_order_acquire)) {
        TeardownSeatLocked();
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed to start fallback PeekDeckWorker"));
    }

    worker_pipe_ = std::move(srv_pipe);
    seat_live_ = true;

    DWORD cur_sess = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &cur_sess);
    {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Idle;
        status_.backend = core::AgentBackendKind::HostWindow;
        status_.session_id = cur_sess;
        status_.seat_id_utf8 = seat_tag;
        status_.agent_user_utf8 = "host-window";
        status_.last_tool_utf8 = "同会话窗口工位已就绪";
    }
    persist_all_grants(cur_sess);
    NotifyUi();
    return {};
}

void AgentSeatBroker::TeardownSeatLocked() noexcept {
    if (mirror_mode_) {
        frame_ring_.Close();
        mirror_mode_ = false;
        mirror_owner_pid_ = 0;
        exchange_dir_utf8_.clear();
        {
            std::scoped_lock slk(status_mutex_);
            status_ = {};
        }
        NotifyUi();
        return;
    }

    seat_live_ = false;
    if (worker_pipe_) {
        const auto bye = core::JsonValue::MakeObject({{"op", core::JsonValue::MakeString("shutdown")}});
        (void)AgentIpc::SendFramedMessage(worker_pipe_.get(), core::McpProtocol::SerializeJson(bye));
        DisconnectNamedPipe(worker_pipe_.get());
        worker_pipe_.reset();
    }

    mxc_worker_proc_.Reset();
    if (fallback_worker_proc_) {
        (void)WaitForSingleObject(fallback_worker_proc_.get(), 300);
        TerminateProcess(fallback_worker_proc_.get(), 0);
        fallback_worker_proc_.reset();
    }

    frame_ring_.Close();

    if (!prov_info_.sandbox_id.empty()) {
        mxc_.StopAndDeprovisionSession(prov_info_.sandbox_id);
    }
    for (const auto& mp : granted_mount_dirs_) {
        MxcFfiRuntime::RevokeDirectoryAccessForSid(mp, prov_info_.agent_user_sid);
    }
    for (const auto& ad : granted_ancestor_dirs_) {
        MxcFfiRuntime::RevokeSingleFolderAccessForSid(ad, prov_info_.agent_user_sid);
    }
    granted_mount_dirs_.clear();
    granted_ancestor_dirs_.clear();
    prov_info_ = {};

    if (!exchange_dir_utf8_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(Utf8ToWide(exchange_dir_utf8_), ec);
        exchange_dir_utf8_.clear();
    }
    MxcFfiRuntime::ClearPersistedSeatFailSafe();

    {
        std::scoped_lock slk(status_mutex_);
        status_ = {};
    }
    NotifyUi();
}

core::Result<core::JsonValue> AgentSeatBroker::CallWorkerRpcLocked(const core::JsonValue& req) {
    if (!worker_pipe_) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::InvalidArgument,
            "Worker pipe is not connected"));
    }
    const std::string payload = core::McpProtocol::SerializeJson(req);
    if (!AgentIpc::SendFramedMessage(worker_pipe_.get(), payload)) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Lost pipe connection to PeekDeckWorker"));
    }
    std::string reply_str;
    if (!AgentIpc::RecvFramedMessage(worker_pipe_.get(), reply_str)) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed reading reply from PeekDeckWorker"));
    }
    auto parsed = core::McpProtocol::ParseJson(reply_str);
    if (!parsed || !parsed->IsObject()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::ParseFailed,
            "Malformed JSON reply from PeekDeckWorker"));
    }
    return std::move(*parsed);
}

core::McpToolCallResult AgentSeatBroker::HandleToolCall(
    std::string_view tool_name,
    const core::JsonValue& arguments) {
    core::McpToolCallResult out{};

    if (tool_name == "desktop_seat_release") {
        std::scoped_lock lk(worker_rpc_mutex_);
        TeardownSeatLocked();
        out.text_utf8 = "Isolated desktop seat stopped and deprovisioned cleanly.";
        return out;
    }

    if (tool_name == "desktop_seat_ensure") {
        const std::string backend = arguments.GetString("backend", "auto");
        const auto mounts = arguments.GetStringArray("mount_paths");
        const std::string resolution = arguments.GetString("resolution");
        std::scoped_lock lk(worker_rpc_mutex_);
        auto st = EnsureSeatLocked(backend, mounts, resolution);
        if (!st) {
            out.is_error = true;
            out.text_utf8 = "Failed to ensure isolated desktop seat: " + st.error().Format();
            return out;
        }
        std::string screen_mode = "unknown";
        if (auto hello_res = CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("hello")},
            }));
            hello_res) {
            screen_mode = hello_res->GetString("screen_mode", "unknown");
        }
        const auto snap = GetStatusSnapshot();
        out.text_utf8 = std::format(
            "Desktop seat ready.\n- backend: {}\n- session_id: {}\n- agent_user: {}\n- screen_mode: {}\n- mounted_paths: {}",
            core::AgentSeatModel::BackendName(snap.backend),
            snap.session_id,
            snap.agent_user_utf8,
            screen_mode,
            granted_mount_dirs_.size());
        return out;
    }

    if (tool_name == "desktop_request_human_help") {
        const std::string reason = arguments.GetString("reason", "AI 请求人工协助完成当前界面操作");
        const std::int64_t timeout_s = std::clamp<std::int64_t>(arguments.GetInt("timeout_sec", 180), 5, 1800);

        {
            std::scoped_lock lk(worker_rpc_mutex_);
            if (auto st = EnsureSeatLocked("auto", {}); !st) {
                out.is_error = true;
                out.text_utf8 = st.error().Format();
                return out;
            }
            frame_ring_.SetPipStreamingRequested(true);
            (void)CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("refresh_frame")},
            }));
        }

        {
            std::scoped_lock slk(status_mutex_);
            status_.state = core::AgentSeatState::AwaitingHuman;
            status_.active_reason_utf8 = reason;
            status_.last_tool_utf8 = "等待人工接管: " + reason;
        }
        {
            std::scoped_lock hlk(human_mutex_);
            awaiting_human_ = true;
            human_completed_ = false;
            human_cancelled_ = false;
        }
        NotifyUi();

        bool completed = false;
        bool cancelled = false;
        {
            std::unique_lock hlk(human_mutex_);
            human_cv_.wait_for(hlk, std::chrono::seconds(timeout_s), [&]() {
                return human_completed_ || human_cancelled_ || !running_.load(std::memory_order_acquire);
            });
            completed = human_completed_;
            cancelled = human_cancelled_;
            awaiting_human_ = false;
        }

        {
            std::scoped_lock slk(status_mutex_);
            status_.state = core::AgentSeatState::Idle;
            status_.active_reason_utf8.clear();
            status_.last_tool_utf8 = completed ? "人工协助已完成" : "人工协助超时/取消";
        }
        NotifyUi();

        // Capture fresh observation right after human finishes!
        std::scoped_lock lk(worker_rpc_mutex_);
        if (seat_live_ && worker_pipe_) {
            auto obs_res = CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("observe")},
                {"include_screenshot", core::JsonValue::MakeBool(true)},
                {"annotate_som", core::JsonValue::MakeBool(false)},
                {"max_elements", core::JsonValue::MakeInt(100)},
            }));
            if (obs_res && obs_res->GetBool("ok", false)) {
                const std::string prefix = completed
                    ? "Human completed requested action and returned control to AI.\n\n"
                    : (cancelled ? "Human dismissed takeover.\n\n" : "Timed out waiting for human help.\n\n");
                out.text_utf8 = prefix + obs_res->GetString("text");
                out.image_base64 = obs_res->GetString("image_base64");
                out.image_mime_type = obs_res->GetString("mime_type", "image/jpeg");
                return out;
            }
        }
        out.text_utf8 = completed ? "Human completed requested action." : "Human help timed out.";
        return out;
    }

    // If human clicked "Pause AI" on the PiP window, genuinely block AI tool execution until resumed!
    {
        std::unique_lock hlk(human_mutex_);
        if (ai_paused_by_human_) {
            human_cv_.wait(hlk, [&]() {
                return !ai_paused_by_human_ || !running_.load(std::memory_order_acquire);
            });
        }
    }

    // Forward standard tools (`desktop_launch_app`, `desktop_observe`, `desktop_act_element`, `desktop_input`)
    std::scoped_lock lk(worker_rpc_mutex_);
    if (auto st = EnsureSeatLocked("auto", {}); !st) {
        out.is_error = true;
        out.text_utf8 = "Failed to initialize desktop seat: " + st.error().Format();
        return out;
    }

    {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::AgentActive;
        status_.last_tool_utf8 = std::string(tool_name);
    }
    NotifyUi();

    core::JsonValue wreq = arguments;
    if (!wreq.IsObject()) {
        wreq = core::JsonValue::MakeObject();
    }
    if (tool_name == "desktop_launch_app") {
        wreq.SetField("op", core::JsonValue::MakeString("launch_app"));
    } else if (tool_name == "desktop_run_command") {
        wreq.SetField("op", core::JsonValue::MakeString("run_command"));
    } else if (tool_name == "desktop_manage_process") {
        wreq.SetField("op", core::JsonValue::MakeString("manage_process"));
    } else if (tool_name == "desktop_observe") {
        wreq.SetField("op", core::JsonValue::MakeString("observe"));
    } else if (tool_name == "desktop_act_element") {
        wreq.SetField("op", core::JsonValue::MakeString("act_element"));
    } else if (tool_name == "desktop_input") {
        wreq.SetField("op", core::JsonValue::MakeString("input"));
    } else {
        out.is_error = true;
        out.text_utf8 = std::format("Unknown MCP tool '{}'", tool_name);
        return out;
    }

    auto rpc_res = CallWorkerRpcLocked(wreq);
    {
        std::scoped_lock slk(status_mutex_);
        if (status_.state == core::AgentSeatState::AgentActive) {
            status_.state = IsAiPausedByHuman() ? core::AgentSeatState::HumanTakeover : core::AgentSeatState::Idle;
        }
    }
    NotifyUi();

    if (!rpc_res) {
        out.is_error = true;
        out.text_utf8 = rpc_res.error().Format();
        return out;
    }

    out.is_error = !rpc_res->GetBool("ok", false);
    out.text_utf8 = rpc_res->GetString("text");
    out.image_base64 = rpc_res->GetString("image_base64");
    out.image_mime_type = rpc_res->GetString("mime_type", "image/jpeg");
    return out;
}

void AgentSeatBroker::SetPipStreamingActive(bool active) noexcept {
    frame_ring_.SetPipStreamingRequested(active);
}

void AgentSeatBroker::SetAiPausedByHuman(bool paused) noexcept {
    {
        std::scoped_lock hlk(human_mutex_);
        ai_paused_by_human_ = paused;
    }
    human_cv_.notify_all();
    {
        std::scoped_lock slk(status_mutex_);
        if (status_.state != core::AgentSeatState::Stopped &&
            status_.state != core::AgentSeatState::AwaitingHuman) {
            status_.state = paused ? core::AgentSeatState::HumanTakeover : core::AgentSeatState::Idle;
        }
    }
    NotifyUi();
}

bool AgentSeatBroker::IsAiPausedByHuman() const noexcept {
    std::scoped_lock hlk(human_mutex_);
    return ai_paused_by_human_;
}

bool AgentSeatBroker::IsAwaitingHumanHelp() const noexcept {
    std::scoped_lock hlk(human_mutex_);
    return awaiting_human_;
}

void AgentSeatBroker::CompleteHumanHelp(bool cancelled) noexcept {
    {
        std::scoped_lock hlk(human_mutex_);
        if (cancelled) {
            human_cancelled_ = true;
        } else {
            human_completed_ = true;
        }
        awaiting_human_ = false;
        ai_paused_by_human_ = false;
    }
    human_cv_.notify_all();
    {
        std::scoped_lock slk(status_mutex_);
        if (status_.state == core::AgentSeatState::AwaitingHuman ||
            status_.state == core::AgentSeatState::HumanTakeover) {
            status_.state = core::AgentSeatState::Idle;
            status_.active_reason_utf8.clear();
        }
    }
    NotifyUi();
}

void AgentSeatBroker::ForwardHumanInputAsync(const core::JsonValue& input_cmd) {
    core::JsonValue copy = input_cmd;
    copy.SetField("op", core::JsonValue::MakeString("input"));
    copy.SetField("from_human_pip", core::JsonValue::MakeBool(true));
    copy.SetField("refresh_after", core::JsonValue::MakeBool(true));
    std::thread([this, req = std::move(copy)]() {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (seat_live_ && worker_pipe_) {
            (void)CallWorkerRpcLocked(req);
        }
    }).detach();
}

void AgentSeatBroker::RequestImmediateFrameRefreshAsync() {
    std::thread([this]() {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (seat_live_ && worker_pipe_) {
            (void)CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("refresh_frame")},
            }));
        }
    }).detach();
}

void AgentSeatBroker::ReleaseSeatAsync() {
    CompleteHumanHelp(true);
    std::thread([this]() {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (mirror_mode_ && mirror_owner_pid_ != 0) {
            if (HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, mirror_owner_pid_); hp != nullptr) {
                TerminateProcess(hp, 0);
                CloseHandle(hp);
            }
        }
        TeardownSeatLocked();
    }).detach();
}

void AgentSeatBroker::PollExternalSeatMirror() noexcept {
    std::unique_lock lk(worker_rpc_mutex_, std::try_to_lock);
    if (!lk.owns_lock() || seat_live_) {
        return;
    }

    ExternalSeatMirrorInfo ext{};
    if (MxcFfiRuntime::QueryLiveExternalSeat(ext)) {
        if (!mirror_mode_ || mirror_owner_pid_ != ext.owner_pid || exchange_dir_utf8_ != ext.exchange_dir_utf8) {
            const std::filesystem::path ring_path =
                std::filesystem::path(Utf8ToWide(ext.exchange_dir_utf8)) / L"frame_ring.bin";
            std::error_code ec;
            if (std::filesystem::exists(ring_path, ec) && frame_ring_.OpenOrCreate(ring_path.wstring(), false)) {
                mirror_mode_ = true;
                mirror_owner_pid_ = ext.owner_pid;
                exchange_dir_utf8_ = ext.exchange_dir_utf8;
                frame_ring_.SetPipStreamingRequested(true);
                {
                    std::scoped_lock slk(status_mutex_);
                    status_.state = core::AgentSeatState::AgentActive;
                    status_.backend = ext.sandbox_id.empty()
                        ? core::AgentBackendKind::HostWindow
                        : core::AgentBackendKind::IsolationSession;
                    status_.session_id = ext.session_id != 0 ? ext.session_id : 1U;
                    status_.seat_id_utf8 = ext.sandbox_id;
                    status_.agent_user_utf8 = "mirror";
                    status_.last_tool_utf8 = "同步外部 AI 工位画面";
                }
                NotifyUi();
            }
        }
    } else if (mirror_mode_) {
        TeardownSeatLocked();
    }
}

} // namespace peek::platform
