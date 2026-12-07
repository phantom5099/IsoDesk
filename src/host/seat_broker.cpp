#include "host/seat_broker.hpp"

#include "core/types.hpp"
#include "host/acl_ledger.hpp"
#include "win32/sddl_pipe.hpp"
#include "win32/utf8.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>

namespace isodesk::host {

namespace {

std::string NormalizeResolutionFlag(std::string_view raw_resolution) {
    if (const auto parsed = core::ParseResolutionSpec(raw_resolution); parsed.has_value()) {
        return std::format("{}x{}", parsed->width, parsed->height);
    }
    return {};
}

void RecordUniqueNormalizedDir(std::vector<std::string>& dirs, std::string_view raw_dir) {
    if (raw_dir.empty()) return;
    const std::string norm = win32::WideToUtf8(
        std::filesystem::path(win32::Utf8ToWide(raw_dir)).lexically_normal().wstring());
    if (!norm.empty() && std::find(dirs.begin(), dirs.end(), norm) == dirs.end()) {
        dirs.push_back(norm);
    }
}

} // namespace

SeatBroker::SeatBroker(ToolRegistryBuilderFn registry_builder)
    : tool_registry_(registry_builder ? registry_builder(this) : core::ToolRegistry{}) {}

SeatBroker::~SeatBroker() {
    StopServer();
}

void SeatBroker::ReapFinishedTasksLocked() {
    auto it = bg_tasks_.begin();
    while (it != bg_tasks_.end()) {
        if ((*it)->done.load(std::memory_order_acquire)) {
            if ((*it)->worker.joinable() && (*it)->worker.get_id() != std::this_thread::get_id()) {
                (*it)->worker.join();
                it = bg_tasks_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

void SeatBroker::LaunchBackgroundTask(std::move_only_function<void()> fn) {
    std::scoped_lock lk(bg_tasks_mutex_);
    if (!accepting_tasks_.load(std::memory_order_acquire) || !fn) {
        return;
    }
    ReapFinishedTasksLocked();
    auto slot = std::make_unique<ManagedTask>();
    ManagedTask* raw_slot = slot.get();
    try {
        slot->worker = std::thread([raw_slot, task_fn = std::move(fn)]() mutable {
            try {
                task_fn();
            } catch (...) {
            }
            raw_slot->done.store(true, std::memory_order_release);
        });
        bg_tasks_.push_back(std::move(slot));
    } catch (...) {
    }
}

bool SeatBroker::StartServer(HWND notify_hwnd, UINT notify_msg) noexcept {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    accepting_tasks_.store(true, std::memory_order_release);
    notify_hwnd_ = notify_hwnd;
    notify_msg_ = notify_msg;
    broker_pipe_name_ = win32::SddlPipe::BuildDefaultBrokerPipeName();

    try {
        accept_thread_ = std::thread(&SeatBroker::AcceptLoop, this);
    } catch (...) {
        running_.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void SeatBroker::StopServer() noexcept {
    try {
        const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
        accepting_tasks_.store(false, std::memory_order_release);

        {
            std::scoped_lock hlk(human_mutex_);
            human_cancelled_ = true;
            awaiting_human_ = false;
            ai_paused_by_human_ = false;
        }
        human_cv_.notify_all();

        if (was_running && !broker_pipe_name_.empty()) {
            win32::UniqueHandle poke = win32::SddlPipe::ConnectPipeClient(broker_pipe_name_, 80);
            (void)poke;
        }

        if (accept_thread_.joinable() && accept_thread_.get_id() != std::this_thread::get_id()) {
            accept_thread_.join();
        }

        // Cancel blocking client pipe reads and join all background tasks BEFORE tearing down members (`F-03`).
        std::vector<std::unique_ptr<ManagedTask>> tasks_to_join;
        {
            std::scoped_lock tlk(bg_tasks_mutex_);
            for (HANDLE hp : active_client_pipes_) {
                CancelIoEx(hp, nullptr);
                DisconnectNamedPipe(hp);
            }
            tasks_to_join = std::move(bg_tasks_);
        }
        for (auto& t : tasks_to_join) {
            if (t && t->worker.joinable() && t->worker.get_id() != std::this_thread::get_id()) {
                t->worker.join();
            }
        }

        {
            std::scoped_lock lk(worker_rpc_mutex_);
            if (seat_live_ || mirror_mode_) {
                TeardownSeatLocked();
            }
        }
    } catch (...) {
    }
}

void SeatBroker::AcceptLoop() {
    while (running_.load(std::memory_order_acquire)) {
        win32::UniqueHandle pipe = win32::SddlPipe::CreateSecurePipeServer(
            broker_pipe_name_,
            win32::PipeRole::HostBroker);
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

        LaunchBackgroundTask([this, client_pipe = std::move(pipe)]() mutable {
            HandleClientPipe(std::move(client_pipe));
        });
    }
}

void SeatBroker::HandleClientPipe(win32::UniqueHandle client_pipe) {
    HANDLE raw_h = client_pipe.get();
    {
        std::scoped_lock tlk(bg_tasks_mutex_);
        active_client_pipes_.push_back(raw_h);
    }

    std::string req_str;
    while (running_.load(std::memory_order_acquire) &&
           win32::SddlPipe::RecvFramedMessage(raw_h, req_str)) {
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
        if (!win32::SddlPipe::SendFramedMessage(raw_h, core::McpProtocol::SerializeJson(reply))) {
            break;
        }
    }

    {
        std::scoped_lock tlk(bg_tasks_mutex_);
        std::erase(active_client_pipes_, raw_h);
    }
    FlushFileBuffers(raw_h);
    DisconnectNamedPipe(raw_h);
}

void SeatBroker::NotifyUi() const noexcept {
    if (notify_hwnd_ != nullptr && notify_msg_ != 0 && IsWindow(notify_hwnd_)) {
        PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
    }
}

core::AgentSeatStatusSnapshot SeatBroker::GetStatusSnapshot() const {
    std::scoped_lock lk(status_mutex_);
    return status_;
}

bool SeatBroker::IsWorkerProcessAliveLocked() const noexcept {
    if (!worker_pipe_) {
        return false;
    }
    // Check kernel pipe endpoint liveness directly; avoids MXC service lock contention during post-logon init.
    DWORD avail = 0;
    if (!PeekNamedPipe(worker_pipe_.get(), nullptr, 0, nullptr, &avail, nullptr)) {
        return false;
    }
    if (fallback_worker_proc_) {
        return WaitForSingleObject(fallback_worker_proc_.get(), 0) == WAIT_TIMEOUT;
    }
    return true;
}

core::Status SeatBroker::EnsureSeatLocked(
    std::string_view preferred_backend,
    const std::vector<std::string>& mount_paths,
    std::string_view resolution) {
    const std::string norm_res = NormalizeResolutionFlag(resolution);
    if (!resolution.empty() && norm_res.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::Core,
            core::ErrorCode::InvalidArgument,
            "Invalid resolution format; expected '<width>x<height>' within 640x480..1920x1080."));
    }

    auto persist_all_grants = [&](std::uint32_t sess_id) {
        AclLedger::PersistActiveSeatForFailSafe(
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
        mirror_owner_pid_.store(0U, std::memory_order_release);
        exchange_dir_utf8_.clear();
    }

    if (seat_live_ && worker_pipe_ && IsWorkerProcessAliveLocked()) {
        if (!prov_info_.agent_user_sid.empty() && !mount_paths.empty()) {
            const std::size_t before_count = granted_mount_dirs_.size();
            for (const auto& mp : mount_paths) {
                AclLedger::CollectMountAndAncestorTargets(mp, granted_mount_dirs_, granted_ancestor_dirs_);
            }
            persist_all_grants(GetStatusSnapshot().session_id);

            for (const auto& mp : mount_paths) {
                if (AclLedger::GrantDirectoryAccessToSid(
                        mp, prov_info_.agent_user_sid, true, &granted_mount_dirs_, &granted_ancestor_dirs_)) {
                    RecordUniqueNormalizedDir(user_mounted_dirs_, mp);
                }
            }
            if (granted_mount_dirs_.size() != before_count) {
                persist_all_grants(GetStatusSnapshot().session_id);
            }
        }
        if (!norm_res.empty()) {
            auto hello_res = CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("hello")},
                {"resolution", core::JsonValue::MakeString(norm_res)},
            }));
            if (hello_res) {
                screen_mode_utf8_ = hello_res->GetString("screen_mode", screen_mode_utf8_);
                return {};
            }
            // Worker pipe died mid-reconfigure; fall through to clean teardown and fresh seat creation.
        } else {
            return {};
        }
    }

    TeardownSeatLocked();

    {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Starting;
        status_.last_tool_utf8 = "正在初始化隔离桌面工位...";
    }
    NotifyUi();

    const std::filesystem::path worker_src = win32::ResolveSiblingPath(L"IsoDeskWorker.exe");
    std::error_code ec;
    if (!std::filesystem::exists(worker_src, ec)) {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Faulted;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "IsoDeskWorker.exe not found next to IsoDesk executable"));
    }

    // `C:\Users\Public\IsoDesk\Seats\seat_<pid>_<tick>` is guaranteed space-free so MXC's `cmd.exe /c` never strips quotes.
    const std::string seat_tag = std::format("seat_{}_{}", GetCurrentProcessId(), GetTickCount64() & 0xFFFFFU);
    const std::filesystem::path exchange_dir =
        std::filesystem::path(L"C:\\Users\\Public\\IsoDesk\\Seats") / win32::Utf8ToWide(seat_tag);
    std::filesystem::create_directories(exchange_dir, ec);
    exchange_dir_utf8_ = win32::WideToUtf8(exchange_dir.wstring());

    const std::filesystem::path staged_worker = exchange_dir / L"IsoDeskWorker.exe";
    const std::filesystem::path ring_path = exchange_dir / L"frame_ring.bin";
    const std::filesystem::path profile_dir = exchange_dir / L"profiles";
    std::filesystem::create_directories(profile_dir, ec);
    std::filesystem::copy_file(worker_src, staged_worker, std::filesystem::copy_options::overwrite_existing, ec);
    const std::filesystem::path tap_jar_src = win32::ResolveSiblingPath(L"isodesk-lwjgl-tap.jar");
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
    frame_ring_.SetPipTargetFps(desired_pip_fps_.load(std::memory_order_acquire));

    const bool want_iso = (preferred_backend != "host_window");
    const bool can_iso = want_iso && mxc_.IsIsolationSessionAvailable();
    if (preferred_backend == "isolation_session" && !can_iso) {
        frame_ring_.Close();
        AclLedger::RemoveExchangeDirectoryCleanly(exchange_dir_utf8_);
        exchange_dir_utf8_.clear();
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::Faulted;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "MXC IsolationSession is not available on this Windows host"));
    }

    const std::wstring worker_pipe_name = win32::Utf8ToWide(
        std::format("\\\\.\\pipe\\IsoDesk_Worker_{}", seat_tag));

    if (can_iso) {
        auto prov_res = mxc_.ProvisionIsolationSession();
        if (!prov_res) {
            frame_ring_.Close();
            AclLedger::RemoveExchangeDirectoryCleanly(exchange_dir_utf8_);
            exchange_dir_utf8_.clear();
            std::scoped_lock slk(status_mutex_);
            status_.state = core::AgentSeatState::Faulted;
            return std::unexpected(prov_res.error());
        }
        prov_info_ = std::move(*prov_res);

        // Pre-record BOTH `exchange_dir_utf8_` and `mount_paths` (with ancestors) BEFORE mutating any NTFS DACL (`F-01`).
        AclLedger::CollectMountAndAncestorTargets(exchange_dir_utf8_, granted_mount_dirs_, granted_ancestor_dirs_);
        for (const auto& mp : mount_paths) {
            AclLedger::CollectMountAndAncestorTargets(mp, granted_mount_dirs_, granted_ancestor_dirs_);
        }
        persist_all_grants(0);

        (void)AclLedger::GrantDirectoryAccessToSid(
            exchange_dir_utf8_, prov_info_.agent_user_sid, true, &granted_mount_dirs_, &granted_ancestor_dirs_);
        for (const auto& mp : mount_paths) {
            if (AclLedger::GrantDirectoryAccessToSid(
                    mp, prov_info_.agent_user_sid, true, &granted_mount_dirs_, &granted_ancestor_dirs_)) {
                RecordUniqueNormalizedDir(user_mounted_dirs_, mp);
            }
        }
        persist_all_grants(0);

        win32::UniqueHandle srv_pipe = win32::SddlPipe::CreateSecurePipeServer(
            worker_pipe_name,
            win32::PipeRole::SessionWorker,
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

        std::string cmd_line = std::format(
            "{} {} {} {}",
            win32::WideToUtf8(staged_worker.wstring()),
            win32::WideToUtf8(worker_pipe_name),
            win32::WideToUtf8(ring_path.wstring()),
            win32::WideToUtf8(profile_dir.wstring()));
        if (!norm_res.empty()) {
            cmd_line += " --resolution=" + norm_res;
        }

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
                "Timed out waiting for IsoDeskWorker inside IsolationSession"));
        }

        worker_pipe_ = std::move(srv_pipe);
        seat_live_ = true;

        auto ping_res = CallWorkerRpcLocked(core::JsonValue::MakeObject({
            {"op", core::JsonValue::MakeString("hello")},
            {"resolution", core::JsonValue::MakeString(norm_res)},
        }));
        if (!ping_res) {
            const core::Error err = ping_res.error();
            TeardownSeatLocked();
            return std::unexpected(err);
        }
        const auto worker_session_id = static_cast<std::uint32_t>(ping_res->GetInt("session_id", 0));
        screen_mode_utf8_ = ping_res->GetString("screen_mode", "unknown");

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

    win32::UniqueHandle srv_pipe = win32::SddlPipe::CreateSecurePipeServer(
        worker_pipe_name,
        win32::PipeRole::SessionWorker,
        {},
        1);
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
    if (!norm_res.empty()) {
        cmd_w += L" --resolution=" + win32::Utf8ToWide(norm_res);
    }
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
        win32::UniqueHandle th(pi.hThread);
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
            "Failed to start fallback IsoDeskWorker"));
    }

    worker_pipe_ = std::move(srv_pipe);
    seat_live_ = true;

    auto ping_res = CallWorkerRpcLocked(core::JsonValue::MakeObject({
        {"op", core::JsonValue::MakeString("hello")},
        {"resolution", core::JsonValue::MakeString(norm_res)},
    }));
    if (!ping_res) {
        const core::Error err = ping_res.error();
        TeardownSeatLocked();
        return std::unexpected(err);
    }
    screen_mode_utf8_ = ping_res->GetString("screen_mode", "unknown");

    DWORD cur_sess = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &cur_sess);
    for (const auto& mp : mount_paths) {
        RecordUniqueNormalizedDir(user_mounted_dirs_, mp);
    }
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

void SeatBroker::TeardownSeatLocked() noexcept {
    if (mirror_mode_) {
        frame_ring_.Close();
        mirror_mode_ = false;
        mirror_owner_pid_.store(0U, std::memory_order_release);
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
        if (win32::SddlPipe::SendFramedMessage(worker_pipe_.get(), core::McpProtocol::SerializeJson(bye))) {
            // Wait briefly for `IsoDeskWorker` to join `pip_streamer` and unmap `frame_ring.bin` before deleting `seat_*`.
            DWORD avail = 0;
            for (int i = 0; i < 20 && PeekNamedPipe(worker_pipe_.get(), nullptr, 0, nullptr, &avail, nullptr); ++i) {
                Sleep(20);
            }
        }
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
        AclLedger::RevokeDirectoryAccessForSid(mp, prov_info_.agent_user_sid);
    }
    for (const auto& ad : granted_ancestor_dirs_) {
        AclLedger::RevokeSingleFolderAccessForSid(ad, prov_info_.agent_user_sid);
    }
    granted_mount_dirs_.clear();
    granted_ancestor_dirs_.clear();
    user_mounted_dirs_.clear();
    screen_mode_utf8_ = "unknown";
    prov_info_ = {};

    if (!exchange_dir_utf8_.empty()) {
        AclLedger::RemoveExchangeDirectoryCleanly(exchange_dir_utf8_);
        exchange_dir_utf8_.clear();
    }
    AclLedger::ClearPersistedSeatFailSafe();

    {
        std::scoped_lock slk(status_mutex_);
        status_ = {};
    }
    NotifyUi();
}

core::Result<core::JsonValue> SeatBroker::CallWorkerRpcLocked(const core::JsonValue& req) {
    if (!worker_pipe_) {
        seat_live_ = false;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::InvalidArgument,
            "Worker pipe is not connected"));
    }
    const std::string payload = core::McpProtocol::SerializeJson(req);
    if (!win32::SddlPipe::SendFramedMessage(worker_pipe_.get(), payload)) {
        worker_pipe_.reset();
        seat_live_ = false;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Lost pipe connection to IsoDeskWorker"));
    }
    std::string reply_str;
    if (!win32::SddlPipe::RecvFramedMessage(worker_pipe_.get(), reply_str)) {
        worker_pipe_.reset();
        seat_live_ = false;
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed reading reply from IsoDeskWorker"));
    }
    auto parsed = core::McpProtocol::ParseJson(reply_str);
    if (!parsed || !parsed->IsObject()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::ParseFailed,
            "Malformed JSON reply from IsoDeskWorker"));
    }
    return std::move(*parsed);
}

core::McpToolCallResult SeatBroker::HandleToolCall(
    std::string_view tool_name,
    const core::JsonValue& arguments) {
    return tool_registry_.Execute(tool_name, *this, arguments);
}

core::Result<core::JsonValue> SeatBroker::InvokeWorkerOp(
    std::string_view op_name,
    core::JsonValue req) {
    {
        std::unique_lock hlk(human_mutex_);
        if (ai_paused_by_human_) {
            human_cv_.wait(hlk, [&]() {
                return !ai_paused_by_human_ || !running_.load(std::memory_order_acquire);
            });
        }
    }

    std::scoped_lock lk(worker_rpc_mutex_);
    if (auto st = EnsureSeatLocked("auto", {}); !st) {
        return std::unexpected(st.error());
    }

    {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::AgentActive;
        status_.last_tool_utf8 = std::string(op_name);
    }
    NotifyUi();

    if (!req.IsObject()) {
        req = core::JsonValue::MakeObject();
    }
    req.SetField("op", core::JsonValue::MakeString(op_name));
    auto rpc_res = CallWorkerRpcLocked(req);

    {
        std::scoped_lock slk(status_mutex_);
        if (status_.state == core::AgentSeatState::AgentActive) {
            status_.state = IsAiPausedByHuman() ? core::AgentSeatState::HumanTakeover : core::AgentSeatState::Idle;
        }
    }
    NotifyUi();
    return rpc_res;
}

core::McpToolCallResult SeatBroker::EnsureSeatTool(
    std::string_view preferred_backend,
    const std::vector<std::string>& mount_paths,
    std::string_view resolution) {
    core::McpToolCallResult out{};
    std::scoped_lock lk(worker_rpc_mutex_);
    auto st = EnsureSeatLocked(preferred_backend, mount_paths, resolution);
    if (!st) {
        out.is_error = true;
        out.text_utf8 = "Failed to ensure isolated desktop seat: " + st.error().Format();
        return out;
    }

    const auto snap = GetStatusSnapshot();
    out.text_utf8 = std::format(
        "Desktop seat ready.\n- backend: {}\n- session_id: {}\n- agent_user: {}\n- screen_mode: {}\n- mounted_paths: {}",
        core::AgentSeatModel::BackendName(snap.backend),
        snap.session_id,
        snap.agent_user_utf8,
        screen_mode_utf8_,
        user_mounted_dirs_.size());
    return out;
}

core::McpToolCallResult SeatBroker::ReleaseSeatTool() {
    core::McpToolCallResult out{};
    std::scoped_lock lk(worker_rpc_mutex_);
    TeardownSeatLocked();
    out.text_utf8 = "Isolated desktop seat stopped and deprovisioned cleanly.";
    return out;
}

core::McpToolCallResult SeatBroker::RequestHumanHelpTool(
    std::string_view reason,
    std::int64_t timeout_sec) {
    core::McpToolCallResult out{};
    {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (auto st = EnsureSeatLocked("auto", {}); !st) {
            out.is_error = true;
            out.text_utf8 = st.error().Format();
            return out;
        }
        (void)CallWorkerRpcLocked(core::JsonValue::MakeObject({
            {"op", core::JsonValue::MakeString("refresh_frame")},
        }));
    }

    {
        std::scoped_lock slk(status_mutex_);
        status_.state = core::AgentSeatState::AwaitingHuman;
        status_.active_reason_utf8 = std::string(reason);
        status_.last_tool_utf8 = "等待人工接管: " + std::string(reason);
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
        human_cv_.wait_for(hlk, std::chrono::seconds(timeout_sec), [&]() {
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

void SeatBroker::SetPipStreamingFps(std::uint32_t target_fps) noexcept {
    desired_pip_fps_.store(target_fps, std::memory_order_release);
    frame_ring_.SetPipTargetFps(target_fps);
}

bool SeatBroker::ViewLatestFrameIfUpdated(
    std::uint64_t& in_out_epoch,
    std::uint64_t& in_out_seq,
    core::PxPoint& out_last_action,
    std::uint64_t& out_last_action_seq,
    win32::FrameViewConsumerFn consumer) const {
    std::uint32_t observed_sess = 0U;
    const bool updated = frame_ring_.ViewLatestFrameIfUpdated(
        in_out_epoch,
        in_out_seq,
        out_last_action,
        out_last_action_seq,
        [&](const core::FrameViewDescriptor& view) {
            observed_sess = view.session_id;
            if (consumer) {
                consumer(view);
            }
        });
    if (updated && observed_sess != 0U) {
        std::scoped_lock slk(status_mutex_);
        if (status_.state != core::AgentSeatState::Stopped && status_.session_id != observed_sess) {
            const_cast<core::AgentSeatStatusSnapshot&>(status_).session_id = observed_sess;
        }
    }
    return updated;
}

void SeatBroker::SetAiPausedByHuman(bool paused) noexcept {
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

bool SeatBroker::IsAiPausedByHuman() const noexcept {
    std::scoped_lock hlk(human_mutex_);
    return ai_paused_by_human_;
}

bool SeatBroker::IsAwaitingHumanHelp() const noexcept {
    std::scoped_lock hlk(human_mutex_);
    return awaiting_human_;
}

void SeatBroker::CompleteHumanHelp(bool cancelled) noexcept {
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

void SeatBroker::ForwardHumanInputAsync(const core::JsonValue& input_cmd) {
    core::JsonValue copy = input_cmd;
    copy.SetField("op", core::JsonValue::MakeString("input"));
    copy.SetField("from_human_pip", core::JsonValue::MakeBool(true));
    copy.SetField("refresh_after", core::JsonValue::MakeBool(true));
    LaunchBackgroundTask([this, req = std::move(copy)]() {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (seat_live_ && worker_pipe_) {
            (void)CallWorkerRpcLocked(req);
        }
    });
}

void SeatBroker::RequestImmediateFrameRefreshAsync() {
    LaunchBackgroundTask([this]() {
        std::scoped_lock lk(worker_rpc_mutex_);
        if (seat_live_ && worker_pipe_) {
            (void)CallWorkerRpcLocked(core::JsonValue::MakeObject({
                {"op", core::JsonValue::MakeString("refresh_frame")},
            }));
        }
    });
}

void SeatBroker::ReleaseSeatAsync() {
    CompleteHumanHelp(true);
    LaunchBackgroundTask([this]() {
        std::scoped_lock lk(worker_rpc_mutex_);
        const std::uint32_t owner_pid = mirror_owner_pid_.load(std::memory_order_acquire);
        if (mirror_mode_ && owner_pid != 0U) {
            if (win32::UniqueHandle hp(OpenProcess(PROCESS_TERMINATE, FALSE, owner_pid)); hp) {
                TerminateProcess(hp.get(), 0);
            }
        }
        TeardownSeatLocked();
    });
}

void SeatBroker::PollExternalSeatMirror() noexcept {
    std::unique_lock lk(worker_rpc_mutex_, std::try_to_lock);
    if (!lk.owns_lock() || seat_live_) {
        return;
    }

    ExternalSeatMirrorInfo ext{};
    if (AclLedger::QueryLiveExternalSeat(ext)) {
        const std::uint32_t cur_owner = mirror_owner_pid_.load(std::memory_order_acquire);
        if (!mirror_mode_ || cur_owner != ext.owner_pid || exchange_dir_utf8_ != ext.exchange_dir_utf8) {
            const std::filesystem::path ring_path =
                std::filesystem::path(win32::Utf8ToWide(ext.exchange_dir_utf8)) / L"frame_ring.bin";
            std::error_code ec;
            if (std::filesystem::exists(ring_path, ec) && frame_ring_.OpenOrCreate(ring_path.wstring(), false)) {
                mirror_mode_ = true;
                mirror_owner_pid_.store(ext.owner_pid, std::memory_order_release);
                exchange_dir_utf8_ = ext.exchange_dir_utf8;
                frame_ring_.SetPipTargetFps(desired_pip_fps_.load(std::memory_order_acquire));
                const std::uint32_t ring_sess = frame_ring_.SessionId();
                const std::uint32_t resolved_sess = ring_sess != 0U ? ring_sess : ext.session_id;
                {
                    std::scoped_lock slk(status_mutex_);
                    status_.state = resolved_sess != 0U
                        ? core::AgentSeatState::AgentActive
                        : core::AgentSeatState::Starting;
                    status_.backend = ext.sandbox_id.empty()
                        ? core::AgentBackendKind::HostWindow
                        : core::AgentBackendKind::IsolationSession;
                    status_.session_id = resolved_sess;
                    status_.seat_id_utf8 = ext.sandbox_id;
                    status_.agent_user_utf8 = "mirror";
                    status_.last_tool_utf8 = "同步外部 AI 工位画面";
                }
                NotifyUi();
            }
        } else {
            const std::uint32_t ring_sess = frame_ring_.SessionId();
            const std::uint32_t resolved_sess = ring_sess != 0U ? ring_sess : ext.session_id;
            if (resolved_sess != 0U) {
                bool changed = false;
                {
                    std::scoped_lock slk(status_mutex_);
                    if (status_.session_id != resolved_sess || status_.state == core::AgentSeatState::Starting) {
                        status_.session_id = resolved_sess;
                        status_.state = core::AgentSeatState::AgentActive;
                        changed = true;
                    }
                }
                if (changed) {
                    NotifyUi();
                }
            }
        }
    } else if (mirror_mode_) {
        TeardownSeatLocked();
    }
}

} // namespace isodesk::host
