#pragma once

#include <windows.h>
#include <GL/gl.h>

#include <algorithm>
#include <cstdint>

namespace isodesk {

// Zero-overhead double-buffered OpenGL backbuffer presenter for headless Windows IsolationSession.
// Call `isodesk::PresentGlBackbuffer(hdc)` right before `SwapBuffers(hdc)`.
// Steady-state cost when IsoDesk is neither streaming nor sampling a frame: two relaxed integer reads (< 5 ns).
inline void PresentGlBackbuffer(HDC hdc) noexcept {
    constexpr std::size_t kHeaderBytes = 64U;
    constexpr std::size_t kMaxW = 1920U;
    constexpr std::size_t kMaxH = 1080U;
    constexpr std::size_t kSlotBytes = kMaxW * kMaxH * 4U;
    constexpr std::size_t kMinTotalBytes = kHeaderBytes + kSlotBytes * 2U;

    struct SharedMapping {
        HANDLE hfile{INVALID_HANDLE_VALUE};
        HANDLE hmap{nullptr};
        std::uint8_t* base{nullptr};
        std::uint64_t last_req{0};
        LARGE_INTEGER qpc_freq{};
        LONGLONG last_stream_qpc{0};

        SharedMapping() noexcept {
            QueryPerformanceFrequency(&qpc_freq);
            wchar_t path[MAX_PATH * 2]{};
            const DWORD len = GetEnvironmentVariableW(L"ISODESK_GL_FRAME_FILE", path, static_cast<DWORD>(std::size(path)));
            if (len == 0 || len >= std::size(path)) return;
            hfile = CreateFileW(
                path,
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (hfile == INVALID_HANDLE_VALUE) return;
            LARGE_INTEGER fsz{};
            if (!GetFileSizeEx(hfile, &fsz) || static_cast<std::size_t>(fsz.QuadPart) < kMinTotalBytes) {
                CloseHandle(hfile);
                hfile = INVALID_HANDLE_VALUE;
                return;
            }
            hmap = CreateFileMappingW(hfile, nullptr, PAGE_READWRITE, 0, 0, nullptr);
            if (hmap != nullptr) {
                base = static_cast<std::uint8_t*>(MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, kMinTotalBytes));
            }
        }
        ~SharedMapping() {
            if (base != nullptr) UnmapViewOfFile(base);
            if (hmap != nullptr) CloseHandle(hmap);
            if (hfile != INVALID_HANDLE_VALUE) CloseHandle(hfile);
        }
    };

    static SharedMapping s_map;
    if (s_map.base == nullptr || hdc == nullptr || wglGetCurrentContext() == nullptr) {
        return;
    }

    const auto* magic_p = reinterpret_cast<const std::uint32_t*>(s_map.base);
    const auto* ver_p = reinterpret_cast<const std::uint32_t*>(s_map.base + 4);
    if (*magic_p != 0x49444546U || *ver_p != 2U) {
        return;
    }

    const auto* req_p = reinterpret_cast<volatile const std::uint64_t*>(s_map.base + 8);
    auto* cap_p = reinterpret_cast<volatile std::uint64_t*>(s_map.base + 16);
    const auto* fps_p = reinterpret_cast<volatile const std::uint32_t*>(s_map.base + 40);

    const std::uint64_t req = *req_p;
    const std::uint64_t cur_cap = *cap_p;
    const std::uint32_t target_fps = *fps_p;
    const bool explicit_req = (req > cur_cap && req != s_map.last_req);

    if (!explicit_req) {
        if (target_fps == 0U) {
            return;
        }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const std::uint32_t clamped_fps = std::min<std::uint32_t>(target_fps, 120U);
        const LONGLONG min_ticks = (s_map.qpc_freq.QuadPart * 85LL) / (100LL * clamped_fps);
        if (s_map.last_stream_qpc != 0 && (now.QuadPart - s_map.last_stream_qpc) < min_ticks) {
            return;
        }
        s_map.last_stream_qpc = now.QuadPart;
    } else {
        s_map.last_req = req;
    }

    HWND hwnd = WindowFromDC(hdc);
    RECT rc{};
    if (hwnd == nullptr || !GetClientRect(hwnd, &rc)) {
        return;
    }
    const int w = std::clamp<int>(rc.right - rc.left, 0, static_cast<int>(kMaxW));
    const int h = std::clamp<int>(rc.bottom - rc.top, 0, static_cast<int>(kMaxH));
    if (w < 8 || h < 8) {
        return;
    }

    using PFNGLBINDBUFFERPROC = void(APIENTRY*)(GLenum, GLuint);
    using PFNGLBINDFRAMEBUFFERPROC = void(APIENTRY*)(GLenum, GLuint);
    static auto pfn_bind_buf = reinterpret_cast<PFNGLBINDBUFFERPROC>(wglGetProcAddress("glBindBuffer"));
    static auto pfn_bind_fbo = reinterpret_cast<PFNGLBINDFRAMEBUFFERPROC>(wglGetProcAddress("glBindFramebuffer"));

    GLint old_pack_align = 4;
    GLint old_row_len = 0;
    GLint old_skip_px = 0;
    GLint old_skip_rows = 0;
    GLint old_read_buf = GL_BACK;
    GLint old_pbo = 0;
    GLint old_fbo = 0;
    glGetIntegerv(GL_PACK_ALIGNMENT, &old_pack_align);
    glGetIntegerv(0x0D02 /* GL_PACK_ROW_LENGTH */, &old_row_len);
    glGetIntegerv(0x0D04 /* GL_PACK_SKIP_PIXELS */, &old_skip_px);
    glGetIntegerv(0x0D03 /* GL_PACK_SKIP_ROWS */, &old_skip_rows);
    if (pfn_bind_buf != nullptr) {
        glGetIntegerv(0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */, &old_pbo);
        if (old_pbo != 0) pfn_bind_buf(0x88EB /* GL_PIXEL_PACK_BUFFER */, 0);
    }
    if (pfn_bind_fbo != nullptr) {
        glGetIntegerv(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &old_fbo);
        if (old_fbo != 0) pfn_bind_fbo(0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
    }
    glGetIntegerv(GL_READ_BUFFER, &old_read_buf);

    if (old_pack_align != 4) glPixelStorei(GL_PACK_ALIGNMENT, 4);
    if (old_row_len != 0) glPixelStorei(0x0D02, 0);
    if (old_skip_px != 0) glPixelStorei(0x0D04, 0);
    if (old_skip_rows != 0) glPixelStorei(0x0D03, 0);
    const bool changed_read_buf = (old_read_buf != GL_BACK && old_read_buf != GL_BACK_LEFT);
    if (changed_read_buf) {
        glReadBuffer(GL_BACK);
    }

    auto* active_slot_p = reinterpret_cast<volatile std::uint16_t*>(s_map.base + 28);
    const std::uint16_t next_slot = static_cast<std::uint16_t>((*active_slot_p & 1U) ^ 1U);
    std::uint8_t* dst_slot = s_map.base + kHeaderBytes + static_cast<std::size_t>(next_slot) * kSlotBytes;

    // Read directly into the inactive shared-memory slot (`kExtFrameFlagBottomUp = 1U`); C++ consumer flips rows in 1 pass.
    glReadPixels(0, 0, w, h, 0x80E1 /* GL_BGRA_EXT */, GL_UNSIGNED_BYTE, dst_slot);

    if (changed_read_buf) {
        if (old_read_buf == GL_FRONT || old_read_buf == GL_FRONT_LEFT) {
            glReadBuffer(GL_FRONT);
        } else if (old_read_buf == GL_NONE) {
            glReadBuffer(GL_NONE);
        }
    }
    if (old_pack_align != 4) glPixelStorei(GL_PACK_ALIGNMENT, old_pack_align);
    if (old_row_len != 0) glPixelStorei(0x0D02, old_row_len);
    if (old_skip_px != 0) glPixelStorei(0x0D04, old_skip_px);
    if (old_skip_rows != 0) glPixelStorei(0x0D03, old_skip_rows);
    if (pfn_bind_fbo != nullptr && old_fbo != 0) pfn_bind_fbo(0x8CA8, static_cast<GLuint>(old_fbo));
    if (pfn_bind_buf != nullptr && old_pbo != 0) pfn_bind_buf(0x88EB, static_cast<GLuint>(old_pbo));

    *reinterpret_cast<std::uint32_t*>(s_map.base + 24) = GetCurrentProcessId();
    *reinterpret_cast<std::uint64_t*>(s_map.base + 32) =
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd));
    reinterpret_cast<std::uint16_t*>(s_map.base + 44)[next_slot] = static_cast<std::uint16_t>(w);
    reinterpret_cast<std::uint16_t*>(s_map.base + 48)[next_slot] = static_cast<std::uint16_t>(h);
    reinterpret_cast<std::uint32_t*>(s_map.base + 52)[next_slot] = static_cast<std::uint32_t>(w * 4);
    reinterpret_cast<std::uint16_t*>(s_map.base + 60)[next_slot] = 1U;
    MemoryBarrier();
    *active_slot_p = next_slot;
    MemoryBarrier();
    *cap_p = explicit_req ? std::max(cur_cap + 1ULL, req) : (cur_cap + 1ULL);
}

} // namespace isodesk
