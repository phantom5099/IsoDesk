#include "core/mcp_protocol.hpp"
#include "platform/agent_ipc.hpp"
#include "platform/encoding.hpp"
#include "platform/seat_worker_ops.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

int WINAPI wWinMain(
    _In_ HINSTANCE /*instance*/,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR /*cmd_line*/,
    _In_ int /*cmd_show*/) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr || argc < 4) {
        if (argv != nullptr) LocalFree(argv);
        CoUninitialize();
        return 1;
    }

    const std::wstring pipe_name = argv[1];
    const std::wstring ring_path = argv[2];
    const std::string profile_dir_utf8 = peek::platform::WideToUtf8(argv[3]);
    bool host_mode = false;
    for (int i = 4; i < argc; ++i) {
        if (std::wstring_view(argv[i]) == L"--host-mode") {
            host_mode = true;
        }
    }
    LocalFree(argv);

    peek::platform::UniqueHandle pipe = peek::platform::AgentIpc::ConnectPipeClient(pipe_name, 5000);
    if (!pipe) {
        CoUninitialize();
        return 2;
    }

    {
        peek::platform::FileBackedFrameRing frame_ring;
        if (!frame_ring.OpenOrCreate(ring_path, false)) {
            // Retry briefly in case NTFS DACL propagation just completed
            for (int r = 0; r < 10 && !frame_ring.OpenOrCreate(ring_path, false); ++r) {
                Sleep(25);
            }
        }

        peek::platform::SeatWorkerEngine engine;
        (void)engine.Initialize(profile_dir_utf8, host_mode);
        engine.RefreshPipFrameOnly(frame_ring);

        std::mutex engine_mutex;
        std::atomic<bool> alive{true};

        // Demand-driven PiP frame refresher: 0 fps / 0% CPU when PiP card is closed; ~8 fps when open.
        std::thread pip_streamer([&]() {
            (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            while (alive.load(std::memory_order_acquire)) {
                if (frame_ring.IsPipStreamingRequested()) {
                    {
                        std::scoped_lock lk(engine_mutex);
                        engine.RefreshPipFrameOnly(frame_ring);
                    }
                    Sleep(125);
                } else {
                    Sleep(250);
                }
            }
            CoUninitialize();
        });

        std::string req_raw;
        while (peek::platform::AgentIpc::RecvFramedMessage(pipe.get(), req_raw)) {
            const auto req_doc = peek::core::McpProtocol::ParseJson(req_raw);
            if (!req_doc || !req_doc->IsObject()) {
                break;
            }
            if (req_doc->GetString("op") == "shutdown") {
                break;
            }

            peek::core::JsonValue reply;
            {
                std::scoped_lock lk(engine_mutex);
                reply = engine.ExecuteRpc(*req_doc, frame_ring);
            }
            if (!peek::platform::AgentIpc::SendFramedMessage(
                    pipe.get(),
                    peek::core::McpProtocol::SerializeJson(reply))) {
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
    CoUninitialize();
    return 0;
}
