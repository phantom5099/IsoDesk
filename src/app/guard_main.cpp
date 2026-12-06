#include "host/acl_ledger.hpp"
#include "win32/win32_raii.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <cwchar>

int WINAPI wWinMain(
    _In_ HINSTANCE /*instance*/,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR /*cmd_line*/,
    _In_ int /*cmd_show*/) {
    int argc = 0;
    isodesk::win32::UniqueLocalMem<LPWSTR> argv_guard(CommandLineToArgvW(GetCommandLineW(), &argc));
    DWORD parent_pid = 0;
    if (argv_guard && argc >= 2) {
        parent_pid = static_cast<DWORD>(std::wcstoul(argv_guard.get()[1], nullptr, 10));
    }
    argv_guard.reset();
    if (parent_pid == 0) {
        return 0;
    }

    isodesk::win32::UniqueHandle parent_proc(OpenProcess(SYNCHRONIZE, FALSE, parent_pid));
    if (parent_proc) {
        (void)WaitForSingleObject(parent_proc.get(), INFINITE);
    }

    isodesk::win32::ScopedCoInit coinit(COINIT_MULTITHREADED);
    isodesk::host::AclLedger::RecoverStaleAgentSeatOnStartup();
    return 0;
}
