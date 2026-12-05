cmake_minimum_required(VERSION 3.25)
project(IsoDesk VERSION 0.2.0 LANGUAGES CXX)

option(ISODESK_BUILD_TESTS "Build offline unit tests for iso_core" ON)
option(PEEK_ENABLE_ASAN "Enable MSVC AddressSanitizer" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(FetchMxcRuntime)
include(BuildLwjglTapJar)

# ==============================================================================
# Layer 1: iso_core (Pure C++23 — ZERO Win32 / DirectX headers)
# ==============================================================================
add_library(iso_core STATIC
    src/core/log.cpp
    src/core/agent_seat_model.cpp
    src/core/mcp_protocol.cpp
)
target_include_directories(iso_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
peek_apply_compiler_settings(iso_core)

# ==============================================================================
# Layer 2: iso_platform (MXC IsolationSession + SDDL IPC + UIA + WGC + CDP)
# ==============================================================================
add_library(iso_platform STATIC
    src/platform/encoding.cpp
    src/platform/mxc_ffi_loader.cpp
    src/platform/agent_ipc.cpp
    src/platform/agent_seat_broker.cpp
    src/platform/seat_worker_ops.cpp
)
target_include_directories(iso_platform PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_platform
    PUBLIC iso_core
    PRIVATE
        user32
        advapi32
        gdi32
        shell32
        ole32
        oleaut32
        uiautomationcore
        windowscodecs
        windowsapp
        d3d11
        dxgi
        winhttp
)
peek_apply_compiler_settings(iso_platform)

# ==============================================================================
# Layer 3: iso_render (D3D11 + Direct2D + DirectWrite + WinRT Frosted Glass)
# ==============================================================================
add_library(iso_render STATIC
    src/render/graphics_device.cpp
    src/render/frosted_surface.cpp
)
target_include_directories(iso_render PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_render
    PUBLIC iso_core iso_platform
    PRIVATE
        d3d11
        dxgi
        dxguid
        d2d1
        dwrite
        dcomp
        dwmapi
        windowscodecs
        windowsapp
)
peek_apply_compiler_settings(iso_render)

# ==============================================================================
# Layer 4: iso_ui (Lightweight Liquid Glass AgentPipCard)
# ==============================================================================
add_library(iso_ui STATIC
    src/ui/agent_pip_card.cpp
)
target_include_directories(iso_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_ui
    PUBLIC iso_core iso_platform iso_render
    PRIVATE
        user32
        gdi32
        dwmapi
)
peek_apply_compiler_settings(iso_ui)

# ==============================================================================
# Layer 5: Executables (IsoDesk Tray+PiP, IsoDeskMcp, IsoDeskWorker, IsoDeskGuard)
# ==============================================================================
if(MSVC)
    set_property(SOURCE assets/IsoDesk.manifest PROPERTY HEADER_FILE_ONLY TRUE)
endif()

add_executable(IsoDesk WIN32
    src/app/host_main.cpp
    assets/IsoDesk.manifest
)
target_link_libraries(IsoDesk PRIVATE
    iso_ui
    iso_render
    iso_platform
    iso_core
    dwmapi
    ole32
    shell32
    user32
    wtsapi32
)
peek_apply_compiler_settings(IsoDesk)

if(MSVC)
    target_link_options(IsoDesk PRIVATE /MANIFEST:NO)
    add_custom_command(TARGET IsoDesk POST_BUILD
        COMMAND mt.exe -nologo -manifest "${CMAKE_CURRENT_SOURCE_DIR}/assets/IsoDesk.manifest" "-outputresource:$<TARGET_FILE:IsoDesk>;#1"
        COMMENT "Embedding PerMonitorV2 manifest into IsoDesk.exe"
    )
endif()

add_executable(IsoDeskGuard WIN32
    src/app/guard_main.cpp
    assets/IsoDesk.manifest
)
target_link_libraries(IsoDeskGuard PRIVATE
    iso_platform
    iso_core
    advapi32
    ole32
    shell32
    user32
)
peek_apply_compiler_settings(IsoDeskGuard)

if(MSVC)
    target_link_options(IsoDeskGuard PRIVATE /MANIFEST:NO)
    add_custom_command(TARGET IsoDeskGuard POST_BUILD
        COMMAND mt.exe -nologo -manifest "${CMAKE_CURRENT_SOURCE_DIR}/assets/IsoDesk.manifest" "-outputresource:$<TARGET_FILE:IsoDeskGuard>;#1"
        COMMENT "Embedding PerMonitorV2 manifest into IsoDeskGuard.exe"
    )
endif()

add_executable(IsoDeskWorker WIN32
    src/app/worker_main.cpp
    assets/IsoDesk.manifest
)
target_link_libraries(IsoDeskWorker PRIVATE
    iso_platform
    iso_core
    advapi32
    gdi32
    ole32
    oleaut32
    shell32
    uiautomationcore
    user32
    windowscodecs
)
peek_apply_compiler_settings(IsoDeskWorker)

if(MSVC)
    target_link_options(IsoDeskWorker PRIVATE /MANIFEST:NO)
    add_custom_command(TARGET IsoDeskWorker POST_BUILD
        COMMAND mt.exe -nologo -manifest "${CMAKE_CURRENT_SOURCE_DIR}/assets/IsoDesk.manifest" "-outputresource:$<TARGET_FILE:IsoDeskWorker>;#1"
        COMMENT "Embedding PerMonitorV2 manifest into IsoDeskWorker.exe"
    )
endif()

add_executable(IsoDeskMcp
    src/app/mcp_main.cpp
)
target_link_libraries(IsoDeskMcp PRIVATE
    iso_platform
    iso_core
    advapi32
    ole32
    oleaut32
    shell32
    user32
    uuid
)
peek_apply_compiler_settings(IsoDeskMcp)

if(EXISTS "${PEEK_MXC_FFI_DLL}")
    add_custom_command(TARGET IsoDeskMcp POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PEEK_MXC_FFI_DLL}" "$<TARGET_FILE_DIR:IsoDeskMcp>/mxc_ffi.dll"
        COMMENT "Staging mxc_ffi.dll alongside IsoDesk executables"
    )
endif()

# ==============================================================================
# Unit Tests
# ==============================================================================
if(ISODESK_BUILD_TESTS)
    enable_testing()
    add_executable(iso_core_tests tests/core_tests.cpp)
    target_link_libraries(iso_core_tests PRIVATE iso_core)
    peek_apply_compiler_settings(iso_core_tests)
    add_test(NAME iso_core_tests COMMAND iso_core_tests)
endif()
