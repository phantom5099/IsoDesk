#pragma once

#include <windows.h>
#include <GL/gl.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace isodesk {

// Zero-overhead on-demand OpenGL backbuffer presenter for headless Windows IsolationSession.
// Call `isodesk::PresentGlBackbuffer(hdc)` right before `SwapBuffers(hdc)`.
// Steady-state cost when IsoDesk is not sampling a frame: a single relaxed uint64 compare (< 5 ns).
inline void PresentGlBackbuffer(HDC hdc) noexcept {
    struct SharedMapping {
        HANDLE hfile{INVALID_HANDLE_VALUE};
        HANDLE hmap{nullptr};
        std::uint8_t* base{nullptr};
        std::uint64_t last_seq{0};
        std::vector<std::uint32_t> scratch;

        SharedMapping() noexcept {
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
            hmap = CreateFileMappingW(hfile, nullptr, PAGE_READWRITE, 0, 0, nullptr);
            if (hmap != nullptr) {
                base = static_cast<std::uint8_t*>(MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, 0));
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
    if (*magic_p != 0x49444546U) {
        return;
    }
    const auto* req_p = reinterpret_cast<volatile const std::uint64_t*>(s_map.base + 8);
    const auto* cap_p = reinterpret_cast<volatile const std::uint64_t*>(s_map.base + 16);
    const std::uint64_t req = *req_p;
    if (req == 0 || req == *cap_p || req == s_map.last_seq) {
        return;
    }
    s_map.last_seq = req;

    HWND hwnd = WindowFromDC(hdc);
    RECT rc{};
    if (hwnd == nullptr || !GetClientRect(hwnd, &rc)) {
        return;
    }
    const int w = std::clamp<int>(rc.right - rc.left, 0, 1920);
    const int h = std::clamp<int>(rc.bottom - rc.top, 0, 1080);
    if (w < 8 || h < 8) {
        return;
    }

    using PFNGLBINDBUFFERPROC = void(APIENTRY*)(GLenum, GLuint);
    using PFNGLBINDFRAMEBUFFERPROC = void(APIENTRY*)(GLenum, GLuint);
    static auto pfn_bind_buf = reinterpret_cast<PFNGLBINDBUFFERPROC>(wglGetProcAddress("glBindBuffer"));
    static auto pfn_bind_fbo = reinterpret_cast<PFNGLBINDFRAMEBUFFERPROC>(wglGetProcAddress("glBindFramebuffer"));

    GLint old_pack_align = 4;
    GLint old_read_buf = GL_BACK;
    GLint old_pbo = 0;
    GLint old_fbo = 0;
    glGetIntegerv(GL_PACK_ALIGNMENT, &old_pack_align);
    glGetIntegerv(GL_READ_BUFFER, &old_read_buf);
    if (pfn_bind_buf != nullptr) {
        glGetIntegerv(0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */, &old_pbo);
        if (old_pbo != 0) pfn_bind_buf(0x88EB /* GL_PIXEL_PACK_BUFFER */, 0);
    }
    if (pfn_bind_fbo != nullptr) {
        glGetIntegerv(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &old_fbo);
        if (old_fbo != 0) pfn_bind_fbo(0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
    }

    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadBuffer(GL_BACK);

    const std::size_t px_count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    s_map.scratch.resize(px_count);
    glReadPixels(0, 0, w, h, 0x80E1 /* GL_BGRA_EXT */, GL_UNSIGNED_BYTE, s_map.scratch.data());

    glPixelStorei(GL_PACK_ALIGNMENT, old_pack_align);
    glReadBuffer(static_cast<GLenum>(old_read_buf));
    if (pfn_bind_buf != nullptr && old_pbo != 0) pfn_bind_buf(0x88EB, static_cast<GLuint>(old_pbo));
    if (pfn_bind_fbo != nullptr && old_fbo != 0) pfn_bind_fbo(0x8CA8, static_cast<GLuint>(old_fbo));

    auto* dst_px = reinterpret_cast<std::uint32_t*>(s_map.base + 64);
    for (int y = 0; y < h; ++y) {
        const std::uint32_t* srow = s_map.scratch.data() + static_cast<std::size_t>(h - 1 - y) * w;
        std::uint32_t* drow = dst_px + static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            drow[x] = srow[x] | 0xFF000000U;
        }
    }

    *reinterpret_cast<std::uint32_t*>(s_map.base + 24) = GetCurrentProcessId();
    *reinterpret_cast<std::uint32_t*>(s_map.base + 28) = static_cast<std::uint32_t>(w);
    *reinterpret_cast<std::uint32_t*>(s_map.base + 32) = static_cast<std::uint32_t>(h);
    *reinterpret_cast<std::uint32_t*>(s_map.base + 36) = static_cast<std::uint32_t>(w * 4);
    *reinterpret_cast<std::uint64_t*>(s_map.base + 40) =
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd));
    MemoryBarrier();
    *reinterpret_cast<volatile std::uint64_t*>(s_map.base + 16) = req;
}

} // namespace isodesk
