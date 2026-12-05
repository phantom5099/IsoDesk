#include "platform/mxc_ffi_loader.hpp"
#include "platform/win32_raii.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <cstdlib>

int WINAPI wWinMain(
    _In_ HINSTANCE /*instance*/,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR /*cmd_line*/,
    _In_ int /*cmd_show*/) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    DWORD parent_pid = 0;
    if (argv != nullptr) {
        if (argc >= 2) {
            parent_pid = static_cast<DWORD>(std::wcstoul(argv[1], nullptr, 10));
        }
        LocalFree(argv);
    }
    if (parent_pid == 0) {
        return 0;
    }

    peek::platform::UniqueHandle parent_proc(OpenProcess(SYNCHRONIZE, FALSE, parent_pid));
    if (parent_proc) {
        (void)WaitForSingleObject(parent_proc.get(), INFINITE);
    }

    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    peek::platform::MxcFfiRuntime::RecoverStaleAgentSeatOnStartup();
    CoUninitialize();
    return 0;
}
