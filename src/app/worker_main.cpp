#include "core/mcp_protocol.hpp"
#include "core/types.hpp"
#include "win32/frame_ring.hpp"
#include "win32/sddl_pipe.hpp"
#include "win32/utf8.hpp"
#include "win32/win32_raii.hpp"
#include "worker/rpc_engine.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

int WINAPI wWinMain(
    _In_ HINSTANCE /*instance*/,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR /*cmd_line*/,
    _In_ int /*cmd_show*/) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    isodesk::win32::ScopedCoInit coinit(COINIT_MULTITHREADED);

    int argc = 0;
    isodesk::win32::UniqueLocalMem<LPWSTR> argv_guard(CommandLineToArgvW(GetCommandLineW(), &argc));
    LPWSTR* argv = argv_guard.get();
    if (argv == nullptr || argc < 4) {
        return 1;
    }

    const std::wstring pipe_name = argv[1];
    const std::wstring ring_path = argv[2];
    const std::string profile_dir_utf8 = isodesk::win32::WideToUtf8(argv[3]);
    bool host_mode = false;
    std::optional<isodesk::core::PxSize> initial_resolution;
    for (int i = 4; i < argc; ++i) {
        const std::wstring_view arg_w(argv[i]);
        if (arg_w == L"--host-mode") {
            host_mode = true;
        } else if (arg_w.starts_with(L"--resolution=")) {
            const std::string res_utf8 = isodesk::win32::WideToUtf8(arg_w.substr(13U));
            initial_resolution = isodesk::core::ParseResolutionSpec(res_utf8);
        }
    }
    argv_guard.reset();

    isodesk::win32::UniqueHandle pipe = isodesk::win32::SddlPipe::ConnectPipeClient(pipe_name, 5000);
    if (!pipe) {
        return 2;
    }

    {
        isodesk::win32::FileBackedFrameRing frame_ring;
        if (!frame_ring.OpenOrCreate(ring_path, false)) {
            for (int r = 0; r < 10 && !frame_ring.OpenOrCreate(ring_path, false); ++r) {
                Sleep(25);
            }
        }
        if (!frame_ring.IsOpen()) {
            return 3;
        }

        DWORD worker_session_id = 0;
        if (ProcessIdToSessionId(GetCurrentProcessId(), &worker_session_id)) {
            frame_ring.SetSessionId(worker_session_id);
        }

        isodesk::worker::WorkerRpcEngine engine;
        (void)engine.Initialize(profile_dir_utf8, host_mode, initial_resolution);
        engine.RefreshPipFrameOnly(frame_ring);

        std::mutex engine_mutex;
        std::atomic<bool> alive{true};
        isodesk::win32::UniqueHandle stop_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));

        // High-resolution deadline-paced streamer (30 FPS compact / 60 FPS expanded / 0% idle when hidden)
        // using `std::try_to_lock` (`S-W04`) so background refreshes never delay synchronous MCP RPCs.
        std::thread pip_streamer([&]() {
            isodesk::win32::ScopedCoInit thread_coinit(COINIT_MULTITHREADED);
            isodesk::win32::UniqueHandle hi_timer(CreateWaitableTimerExW(
                nullptr,
                nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_ALL_ACCESS));
            if (!hi_timer) {
                hi_timer.reset(CreateWaitableTimerW(nullptr, FALSE, nullptr));
            }

            auto next_deadline = std::chrono::steady_clock::now();
            std::uint32_t prev_fps = 0U;

            while (alive.load(std::memory_order_acquire)) {
                const std::uint32_t target_fps = std::clamp(frame_ring.PipTargetFps(), 0U, 120U);
                if (target_fps == 0U) {
                    if (prev_fps != 0U) {
                        std::unique_lock lk(engine_mutex, std::try_to_lock);
                        if (lk.owns_lock()) {
                            engine.SyncPipStreamTargetFps(0U);
                            prev_fps = 0U;
                        }
                    }
                    if (stop_event && WaitForSingleObject(stop_event.get(), 120) == WAIT_OBJECT_0) {
                        break;
                    }
                    if (!stop_event) {
                        Sleep(120);
                    }
                    next_deadline = std::chrono::steady_clock::now();
                    continue;
                }

                const auto period = std::chrono::nanoseconds(1'000'000'000LL / target_fps);
                if (target_fps != prev_fps) {
                    prev_fps = target_fps;
                    next_deadline = std::chrono::steady_clock::now();
                }

                {
                    std::unique_lock lk(engine_mutex, std::try_to_lock);
                    if (lk.owns_lock()) {
                        engine.RefreshPipFrameOnly(frame_ring);
                    }
                }

                next_deadline += period;
                const auto now = std::chrono::steady_clock::now();
                if (next_deadline <= now) {
                    next_deadline = now + std::chrono::milliseconds(1);
                }
                const auto wait_100ns = std::max<LONGLONG>(
                    5000LL,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(next_deadline - now).count() / 100LL);

                if (hi_timer && stop_event) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -wait_100ns;
                    SetWaitableTimer(hi_timer.get(), &due, 0, nullptr, nullptr, FALSE);
                    HANDLE waits[2] = {stop_event.get(), hi_timer.get()};
                    if (WaitForMultipleObjects(2, waits, FALSE, 100) == WAIT_OBJECT_0) {
                        break;
                    }
                } else {
                    const DWORD wait_ms = std::max<DWORD>(1U, static_cast<DWORD>(wait_100ns / 10000LL));
                    if (stop_event && WaitForSingleObject(stop_event.get(), wait_ms) == WAIT_OBJECT_0) {
                        break;
                    }
                    if (!stop_event) {
                        Sleep(wait_ms);
                    }
                }
            }
        });

        std::string req_raw;
        while (isodesk::win32::SddlPipe::RecvFramedMessage(pipe.get(), req_raw)) {
            const auto req_doc = isodesk::core::McpProtocol::ParseJson(req_raw);
            if (!req_doc || !req_doc->IsObject()) {
                break;
            }
            if (req_doc->GetString("op") == "shutdown") {
                break;
            }

            isodesk::core::JsonValue reply;
            {
                std::scoped_lock lk(engine_mutex);
                reply = engine.ExecuteRpc(*req_doc, frame_ring);
            }
            if (!isodesk::win32::SddlPipe::SendFramedMessage(
                    pipe.get(),
                    isodesk::core::McpProtocol::SerializeJson(reply))) {
                break;
            }
        }

        alive.store(false, std::memory_order_release);
        if (stop_event) {
            SetEvent(stop_event.get());
        }
        if (pip_streamer.joinable()) {
            pip_streamer.join();
        }

        engine.SyncPipStreamTargetFps(0U);
        frame_ring.Close();
    }

    pipe.reset();
    return 0;
}
