#pragma once

#include "core/error.hpp"

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <wrl/client.h>

#include <memory>
#include <source_location>
#include <string>
#include <string_view>

namespace isodesk::win32 {

template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

struct HandleDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
};

struct HiconDeleter {
    void operator()(HICON h) const noexcept {
        if (h != nullptr) {
            DestroyIcon(h);
        }
    }
};

struct GdiObjectDeleter {
    void operator()(HGDIOBJ obj) const noexcept {
        if (obj != nullptr) {
            DeleteObject(obj);
        }
    }
};

struct CreatedDcDeleter {
    void operator()(HDC dc) const noexcept {
        if (dc != nullptr) {
            DeleteDC(dc);
        }
    }
};

struct HmenuDeleter {
    void operator()(HMENU h) const noexcept {
        if (h != nullptr) {
            DestroyMenu(h);
        }
    }
};

struct ModuleDeleter {
    void operator()(HMODULE m) const noexcept {
        if (m != nullptr) {
            FreeLibrary(m);
        }
    }
};

struct MappedViewDeleter {
    void operator()(void* p) const noexcept {
        if (p != nullptr) {
            UnmapViewOfFile(p);
        }
    }
};

struct BstrDeleter {
    void operator()(OLECHAR* b) const noexcept {
        if (b != nullptr) {
            SysFreeString(b);
        }
    }
};

template <typename T>
struct LocalMemDeleter {
    void operator()(T* p) const noexcept {
        if (p != nullptr) {
            LocalFree(p);
        }
    }
};

template <typename T>
struct CoTaskMemDeleter {
    void operator()(T* p) const noexcept {
        if (p != nullptr) {
            CoTaskMemFree(p);
        }
    }
};

struct FindChangeDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            FindCloseChangeNotification(h);
        }
    }
};

using UniqueHandle = std::unique_ptr<void, HandleDeleter>;
using UniqueChangeNotify = std::unique_ptr<void, FindChangeDeleter>;

[[nodiscard]] inline UniqueChangeNotify OpenDirectoryChangeNotify(
    const wchar_t* dir_path,
    BOOL watch_subtree,
    DWORD notify_filter) noexcept {
    if (dir_path == nullptr || dir_path[0] == L'\0') {
        return {};
    }
    HANDLE h = FindFirstChangeNotificationW(dir_path, watch_subtree, notify_filter);
    return UniqueChangeNotify(h == INVALID_HANDLE_VALUE ? nullptr : h);
}
using UniqueHicon = std::unique_ptr<HICON__, HiconDeleter>;
using UniqueHbitmap = std::unique_ptr<HBITMAP__, GdiObjectDeleter>;
using UniqueGdiObject = std::unique_ptr<void, GdiObjectDeleter>;
using UniqueCreatedDc = std::unique_ptr<HDC__, CreatedDcDeleter>;
using UniqueHmenu = std::unique_ptr<HMENU__, HmenuDeleter>;
using UniqueModule = std::unique_ptr<HINSTANCE__, ModuleDeleter>;
using UniqueMappedView = std::unique_ptr<void, MappedViewDeleter>;
using UniqueBstr = std::unique_ptr<OLECHAR, BstrDeleter>;
template <typename T>
using UniqueLocalMem = std::unique_ptr<T, LocalMemDeleter<T>>;
template <typename T>
using UniqueCoTaskMem = std::unique_ptr<T, CoTaskMemDeleter<T>>;

class ScopedWindowDc {
public:
    explicit ScopedWindowDc(HWND hwnd) noexcept : hwnd_(hwnd), dc_(GetDC(hwnd)) {}
    ~ScopedWindowDc() {
        if (dc_ != nullptr) {
            ReleaseDC(hwnd_, dc_);
        }
    }
    ScopedWindowDc(const ScopedWindowDc&) = delete;
    ScopedWindowDc& operator=(const ScopedWindowDc&) = delete;

    [[nodiscard]] HDC Get() const noexcept { return dc_; }
    [[nodiscard]] explicit operator bool() const noexcept { return dc_ != nullptr; }

private:
    HWND hwnd_{nullptr};
    HDC dc_{nullptr};
};

class ScopedSelectObject {
public:
    ScopedSelectObject(HDC dc, HGDIOBJ obj) noexcept
        : dc_(dc), prev_((dc != nullptr && obj != nullptr) ? SelectObject(dc, obj) : nullptr) {}
    ~ScopedSelectObject() {
        if (dc_ != nullptr && prev_ != nullptr) {
            SelectObject(dc_, prev_);
        }
    }
    ScopedSelectObject(const ScopedSelectObject&) = delete;
    ScopedSelectObject& operator=(const ScopedSelectObject&) = delete;

private:
    HDC dc_{nullptr};
    HGDIOBJ prev_{nullptr};
};

class ScopedCoInit {
public:
    explicit ScopedCoInit(DWORD coinit_flags = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept {
        initialized_ = SUCCEEDED(CoInitializeEx(nullptr, coinit_flags));
    }
    ~ScopedCoInit() {
        if (initialized_) {
            CoUninitialize();
        }
    }
    ScopedCoInit(const ScopedCoInit&) = delete;
    ScopedCoInit& operator=(const ScopedCoInit&) = delete;

private:
    bool initialized_{false};
};

[[nodiscard]] inline core::Error HrToError(
    HRESULT hr,
    core::ErrorDomain domain,
    std::string_view message,
    std::source_location loc = std::source_location::current()) {
    core::ErrorCode code = core::ErrorCode::SystemCallFailed;
    if (hr == E_INVALIDARG) {
        code = core::ErrorCode::InvalidArgument;
    } else if (hr == E_ACCESSDENIED) {
        code = core::ErrorCode::AccessDenied;
    } else if (hr == static_cast<HRESULT>(0x887A0005L) || // DXGI_ERROR_DEVICE_REMOVED
               hr == static_cast<HRESULT>(0x887A0007L) || // DXGI_ERROR_DEVICE_RESET
               hr == static_cast<HRESULT>(0x8899000CL)) { // D2DERR_RECREATE_TARGET
        code = core::ErrorCode::DeviceLost;
    }
    return core::Error::Make(domain, code, std::string(message), static_cast<std::int32_t>(hr), loc);
}

[[nodiscard]] inline core::Error LastWin32Error(
    std::string_view message,
    std::source_location loc = std::source_location::current()) {
    const DWORD err = GetLastError();
    return core::Error::Make(
        core::ErrorDomain::PlatformWin32,
        core::ErrorCode::SystemCallFailed,
        std::string(message),
        static_cast<std::int32_t>(err),
        loc);
}

} // namespace isodesk::win32
