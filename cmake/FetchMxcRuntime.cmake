# Fetches the official MIT-licensed @microsoft/mxc-sdk v1.1.0 native runtime (`mxc_ffi.dll`)
# into the build tree (`_deps/mxc`) so no large binary blobs pollute the Git repository.

set(PEEK_MXC_VERSION "1.1.0")
set(PEEK_MXC_CACHE_DIR "${CMAKE_BINARY_DIR}/_deps/mxc-${PEEK_MXC_VERSION}")
set(PEEK_MXC_TARBALL "${PEEK_MXC_CACHE_DIR}/mxc-sdk-${PEEK_MXC_VERSION}.tgz")

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
        set(PEEK_MXC_ARCH_DIR "arm64")
    else()
        set(PEEK_MXC_ARCH_DIR "x64")
    endif()
else()
    set(PEEK_MXC_ARCH_DIR "x64")
endif()

set(PEEK_MXC_FFI_DLL "${PEEK_MXC_CACHE_DIR}/package/bin/${PEEK_MXC_ARCH_DIR}/mxc_ffi.dll")

if(NOT EXISTS "${PEEK_MXC_FFI_DLL}")
    file(MAKE_DIRECTORY "${PEEK_MXC_CACHE_DIR}")
    message(STATUS "Downloading @microsoft/mxc-sdk v${PEEK_MXC_VERSION} native C ABI runtime via system Schannel curl...")
    execute_process(
        COMMAND curl.exe -sSfL "https://registry.npmjs.org/@microsoft/mxc-sdk/-/mxc-sdk-${PEEK_MXC_VERSION}.tgz" -o "${PEEK_MXC_TARBALL}"
        RESULT_VARIABLE _mxc_dl_code
    )
    if(_mxc_dl_code EQUAL 0 AND EXISTS "${PEEK_MXC_TARBALL}")
        file(ARCHIVE_EXTRACT
            INPUT "${PEEK_MXC_TARBALL}"
            DESTINATION "${PEEK_MXC_CACHE_DIR}"
        )
    else()
        message(WARNING "Could not download mxc-sdk-${PEEK_MXC_VERSION}.tgz (exit code: ${_mxc_dl_code}); PeekDeck will fall back to HostWindowBackend until mxc_ffi.dll is present.")
    endif()
endif()
