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

#include <atomic>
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

        isodesk::worker::WorkerRpcEngine engine;
        (void)engine.Initialize(profile_dir_utf8, host_mode, initial_resolution);
        engine.RefreshPipFrameOnly(frame_ring);

        std::mutex engine_mutex;
        std::atomic<bool> alive{true};

        // Use `std::try_to_lock` (`S-W04`) so background 8fps PiP refreshes never block synchronous MCP RPCs.
        std::thread pip_streamer([&]() {
            isodesk::win32::ScopedCoInit thread_coinit(COINIT_MULTITHREADED);
            while (alive.load(std::memory_order_acquire)) {
                if (frame_ring.IsPipStreamingRequested()) {
                    {
                        std::unique_lock lk(engine_mutex, std::try_to_lock);
                        if (lk.owns_lock()) {
                            engine.RefreshPipFrameOnly(frame_ring);
                        }
                    }
                    Sleep(125);
                } else {
                    Sleep(250);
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
        if (pip_streamer.joinable()) {
            pip_streamer.join();
        }

        frame_ring.Close();
    }

    pipe.reset();
    return 0;
}
