# Fetches the official MIT-licensed @microsoft/mxc-sdk v1.1.0 native runtime (`mxc_ffi.dll`)
# into the build tree (`_deps/mxc`) so no large binary blobs pollute the Git repository.

set(ISODESK_MXC_VERSION "1.1.0")
set(ISODESK_MXC_CACHE_DIR "${CMAKE_BINARY_DIR}/_deps/mxc-${ISODESK_MXC_VERSION}")
set(ISODESK_MXC_TARBALL "${ISODESK_MXC_CACHE_DIR}/mxc-sdk-${ISODESK_MXC_VERSION}.tgz")

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
        set(ISODESK_MXC_ARCH_DIR "arm64")
    else()
        set(ISODESK_MXC_ARCH_DIR "x64")
    endif()
else()
    set(ISODESK_MXC_ARCH_DIR "x64")
endif()

set(ISODESK_MXC_FFI_DLL "${ISODESK_MXC_CACHE_DIR}/package/bin/${ISODESK_MXC_ARCH_DIR}/mxc_ffi.dll")

if(NOT EXISTS "${ISODESK_MXC_FFI_DLL}")
    file(MAKE_DIRECTORY "${ISODESK_MXC_CACHE_DIR}")
    message(STATUS "Downloading @microsoft/mxc-sdk v${ISODESK_MXC_VERSION} native C ABI runtime via system Schannel curl...")
    execute_process(
        COMMAND curl.exe -sSfL "https://registry.npmjs.org/@microsoft/mxc-sdk/-/mxc-sdk-${ISODESK_MXC_VERSION}.tgz" -o "${ISODESK_MXC_TARBALL}"
        RESULT_VARIABLE _mxc_dl_code
    )
    if(_mxc_dl_code EQUAL 0 AND EXISTS "${ISODESK_MXC_TARBALL}")
        file(ARCHIVE_EXTRACT
            INPUT "${ISODESK_MXC_TARBALL}"
            DESTINATION "${ISODESK_MXC_CACHE_DIR}"
        )
    else()
        message(WARNING "Could not download mxc-sdk-${ISODESK_MXC_VERSION}.tgz (exit code: ${_mxc_dl_code}); IsoDesk will fall back to HostWindow mode until mxc_ffi.dll is present.")
    endif()
endif()
