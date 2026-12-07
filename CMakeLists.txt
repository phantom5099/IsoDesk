cmake_minimum_required(VERSION 3.25)
project(IsoDesk VERSION 0.2.0 LANGUAGES CXX)

# Guard against double-UTF-8 mojibake in `msvc_deps_prefix` when configuring MSVC + Ninja across CP936 / CP65001 shells.
if(MSVC AND CMAKE_GENERATOR MATCHES "Ninja" AND CMAKE_CL_SHOWINCLUDES_PREFIX MATCHES "娉ㄦ剰")
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "注意: 包含文件:  " CACHE INTERNAL "MSVC showIncludes prefix" FORCE)
endif()

option(ISODESK_BUILD_TESTS "Build offline unit and architecture tests" ON)
option(ISODESK_ENABLE_ASAN "Enable MSVC AddressSanitizer" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(FetchMxcRuntime)
include(BuildLwjglTapJar)

# ==============================================================================
# Layer 1: iso_core (Pure C++23 — ZERO Win32 / DirectX headers)
# ==============================================================================
add_library(iso_core STATIC
    src/core/log.cpp
    src/core/text_codec.cpp
    src/core/agent_seat_model.cpp
    src/core/mcp_protocol.cpp
    src/core/tool_registry.cpp
)
target_include_directories(iso_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
isodesk_apply_compiler_settings(iso_core)

# ==============================================================================
# Layer 2: iso_win32 (Business-agnostic Win32 primitives: RAII, SDDL, FrameRing, WIC)
# ==============================================================================
add_library(iso_win32 STATIC
    src/win32/utf8.cpp
    src/win32/sddl_pipe.cpp
    src/win32/frame_ring.cpp
    src/win32/wic_codec.cpp
)
target_include_directories(iso_win32 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_win32
    PUBLIC iso_core
    PRIVATE
        advapi32
        ole32
        user32
        windowscodecs
)
isodesk_apply_compiler_settings(iso_win32)

# ==============================================================================
# Layer 3: iso_render (D3D11 + Direct2D + DirectWrite + WinRT Frosted Glass)
# ==============================================================================
add_library(iso_render STATIC
    src/render/graphics_device.cpp
    src/render/frosted_surface.cpp
)
target_include_directories(iso_render PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_render
    PUBLIC iso_core iso_win32
    PRIVATE
        d3d11
        dxgi
        dxguid
        d2d1
        dwrite
        dcomp
        dwmapi
        windowsapp
)
isodesk_apply_compiler_settings(iso_render)

# ==============================================================================
# Layer 4: iso_ui (Decoupled Picture-in-Picture UI via PipController)
# ==============================================================================
add_library(iso_ui STATIC
    src/ui/pip_painter.cpp
    src/ui/agent_pip_card.cpp
)
target_include_directories(iso_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_ui
    PUBLIC iso_core iso_win32 iso_render
    PRIVATE
        user32
        gdi32
        dwmapi
)
isodesk_apply_compiler_settings(iso_ui)

# ==============================================================================
# Layer 5a: iso_worker (Isolated session engine: Display, Process, UIA, Input, Capture)
# ==============================================================================
add_library(iso_worker STATIC
    src/worker/display/display_viewport.cpp
    src/worker/process/process_manager.cpp
    src/worker/uia/uia_inspector.cpp
    src/worker/input/input_injector.cpp
    src/worker/capture/gl_shm_provider.cpp
    src/worker/capture/cdp_provider.cpp
    src/worker/capture/wgc_provider.cpp
    src/worker/capture/screen_compositor.cpp
    src/worker/rpc_engine.cpp
)
target_include_directories(iso_worker PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_worker
    PUBLIC iso_core iso_win32
    PRIVATE
        advapi32
        d3d11
        dxgi
        gdi32
        ole32
        oleaut32
        psapi
        shell32
        uiautomationcore
        user32
        windowscodecs
        windowsapp
        winhttp
)
isodesk_apply_compiler_settings(iso_worker)

# ==============================================================================
# Layer 5b: iso_host (Host coordination: MXC runtime, ACL ledger, Tool catalog, SeatBroker)
# ==============================================================================
add_library(iso_host STATIC
    src/host/mxc_runtime.cpp
    src/host/acl_ledger.cpp
    src/host/host_tools.cpp
    src/host/seat_broker.cpp
)
target_include_directories(iso_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(iso_host
    PUBLIC iso_core iso_win32
    PRIVATE
        advapi32
        ole32
        shell32
        user32
)
isodesk_apply_compiler_settings(iso_host)

# ==============================================================================
# Layer 6: Executables (IsoDesk, IsoDeskGuard, IsoDeskWorker, IsoDeskMcp)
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
    iso_host
    iso_win32
    iso_core
    dwmapi
    ole32
    shell32
    user32
    wtsapi32
)
isodesk_apply_compiler_settings(IsoDesk)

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
    iso_host
    iso_win32
    iso_core
    advapi32
    ole32
    shell32
    user32
)
isodesk_apply_compiler_settings(IsoDeskGuard)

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
    iso_worker
    iso_win32
    iso_core
    ole32
    shell32
    user32
)
isodesk_apply_compiler_settings(IsoDeskWorker)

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
    iso_host
    iso_win32
    iso_core
    advapi32
    ole32
    oleaut32
    shell32
    user32
    uuid
)
isodesk_apply_compiler_settings(IsoDeskMcp)

if(EXISTS "${ISODESK_MXC_FFI_DLL}")
    add_custom_command(TARGET IsoDeskMcp POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${ISODESK_MXC_FFI_DLL}" "$<TARGET_FILE_DIR:IsoDeskMcp>/mxc_ffi.dll"
        COMMENT "Staging mxc_ffi.dll alongside IsoDesk executables"
    )
endif()

# ==============================================================================
# Offline Unit Tests & Static Architecture Guard
# ==============================================================================
if(ISODESK_BUILD_TESTS)
    enable_testing()

    add_executable(iso_core_tests tests/core_tests.cpp)
    target_link_libraries(iso_core_tests PRIVATE iso_host iso_worker iso_win32 iso_core)
    isodesk_apply_compiler_settings(iso_core_tests)
    add_test(NAME iso_core_tests COMMAND iso_core_tests)

    add_executable(iso_arch_tests tests/arch_tests.cpp)
    target_compile_definitions(iso_arch_tests PRIVATE
        ISODESK_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    isodesk_apply_compiler_settings(iso_arch_tests)
    add_test(NAME iso_arch_tests COMMAND iso_arch_tests)
endif()
