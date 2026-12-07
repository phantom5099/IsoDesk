# Optional build of `isodesk-lwjgl-tap.jar` when a JDK 24+ `javac` & `jar` are available on the machine.
file(TO_CMAKE_PATH "$ENV{APPDATA}" _APPDATA_CMAKE)
file(TO_CMAKE_PATH "$ENV{USERPROFILE}" _USERPROFILE_CMAKE)
set(_MC_JAVAC_CANDIDATES "")
if(_APPDATA_CMAKE)
    list(APPEND _MC_JAVAC_CANDIDATES
        "${_APPDATA_CMAKE}/.minecraft/runtime/java-runtime-epsilon/windows-x64/java-runtime-epsilon/bin/javac.exe"
    )
endif()
if(_USERPROFILE_CMAKE)
    list(APPEND _MC_JAVAC_CANDIDATES
        "${_USERPROFILE_CMAKE}/AppData/Roaming/.minecraft/runtime/java-runtime-epsilon/windows-x64/java-runtime-epsilon/bin/javac.exe"
    )
    file(GLOB _USER_JAVAC_CANDIDATES
        "${_USERPROFILE_CMAKE}/.jdks/*-2[4-9].*/bin/javac.exe"
        "${_USERPROFILE_CMAKE}/.vscode/extensions/redhat.java-*/jre/2[4-9].*/bin/javac.exe"
        "${_USERPROFILE_CMAKE}/.vscode/extensions/georgewfraser.vscode-javac-*/dist/windows/bin/javac.exe"
    )
    list(APPEND _MC_JAVAC_CANDIDATES ${_USER_JAVAC_CANDIDATES})
endif()
file(GLOB _SYS_JAVAC_CANDIDATES
    "C:/Program Files/Java/jdk-2[4-9]*/bin/javac.exe"
    "C:/Program Files/Eclipse Adoptium/jdk-2[4-9]*/bin/javac.exe"
    "C:/Program Files/Microsoft/jdk-2[4-9]*/bin/javac.exe"
)
list(APPEND _MC_JAVAC_CANDIDATES ${_SYS_JAVAC_CANDIDATES})
if(ISODESK_JDK25_BIN)
    file(TO_CMAKE_PATH "${ISODESK_JDK25_BIN}" _EXPLICIT_JDK25_BIN)
    list(PREPEND _MC_JAVAC_CANDIDATES "${_EXPLICIT_JDK25_BIN}/javac.exe")
endif()

unset(ISODESK_JAVAC25_EXECUTABLE CACHE)
unset(ISODESK_JAR25_EXECUTABLE CACHE)
foreach(_CAND IN LISTS _MC_JAVAC_CANDIDATES)
    if(EXISTS "${_CAND}")
        get_filename_component(_CAND_BIN "${_CAND}" DIRECTORY)
        if(EXISTS "${_CAND_BIN}/jar.exe")
            execute_process(
                COMMAND "${_CAND}" -version
                OUTPUT_VARIABLE _JAVAC_VER_OUT
                ERROR_VARIABLE _JAVAC_VER_ERR
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_STRIP_TRAILING_WHITESPACE
            )
            set(_JAVAC_VER "${_JAVAC_VER_OUT} ${_JAVAC_VER_ERR}")
            if(_JAVAC_VER MATCHES "javac (2[5-9]|[3-9][0-9])([.+ -]|$)")
                set(ISODESK_JAVAC25_EXECUTABLE "${_CAND}")
                set(ISODESK_JAR25_EXECUTABLE "${_CAND_BIN}/jar.exe")
                break()
            endif()
        endif()
    endif()
endforeach()

if(ISODESK_JAVAC25_EXECUTABLE AND ISODESK_JAR25_EXECUTABLE)
    set(ISODESK_TAP_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/lwjgl_tap_classes")
    set(ISODESK_TAP_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/lwjgl_tap_manifest.mf")
    set(ISODESK_TAP_JAR_OUT "${CMAKE_CURRENT_BINARY_DIR}/isodesk-lwjgl-tap.jar")

    file(WRITE "${ISODESK_TAP_MANIFEST}"
        "Manifest-Version: 1.0\nPremain-Class: isodesk.tap.IsoDeskLwjglAgent\nCan-Redefine-Classes: false\nCan-Retransform-Classes: false\nCan-Set-Native-Method-Prefix: true\n"
    )

    add_custom_command(
        OUTPUT "${ISODESK_TAP_JAR_OUT}"
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${ISODESK_TAP_WORK_DIR}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${ISODESK_TAP_WORK_DIR}"
        COMMAND "${ISODESK_JAVAC25_EXECUTABLE}" --release 11 -encoding UTF-8
                -d "${ISODESK_TAP_WORK_DIR}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/java/IsoDeskLwjglAgent.java"
        COMMAND "${ISODESK_JAVAC25_EXECUTABLE}" --release 25 -encoding UTF-8
                -cp "${ISODESK_TAP_WORK_DIR}"
                -d "${ISODESK_TAP_WORK_DIR}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/java/IsoDeskGlBridge.java"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/java/IsoDeskLwjglWeave25.java"
        COMMAND "${ISODESK_JAR25_EXECUTABLE}" cfm "${ISODESK_TAP_JAR_OUT}" "${ISODESK_TAP_MANIFEST}"
                -C "${ISODESK_TAP_WORK_DIR}" .
        DEPENDS
            "${ISODESK_TAP_MANIFEST}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/java/IsoDeskLwjglAgent.java"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/java/IsoDeskGlBridge.java"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/java/IsoDeskLwjglWeave25.java"
        COMMENT "Building zero-overhead LWJGL/Minecraft OpenGL tap agent (isodesk-lwjgl-tap.jar)"
        VERBATIM
    )

    add_custom_target(IsoDeskLwjglTap ALL DEPENDS "${ISODESK_TAP_JAR_OUT}")
    message(STATUS "Found JDK 25+ javac (${ISODESK_JAVAC25_EXECUTABLE}); enabling isodesk-lwjgl-tap.jar")
else()
    message(STATUS "JDK 24+ javac not found; skipping optional isodesk-lwjgl-tap.jar build")
endif()
