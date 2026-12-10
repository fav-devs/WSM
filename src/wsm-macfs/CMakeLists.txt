# wsm-macfs: the Windows side of "Mac files in Explorer" (docs/mac-in-windows.md).
#
# Two ways to build it:
#   * as part of WSM (Windows): the root CMakeLists adds this directory when WSM_BUILD_MACFS=ON (off by default);
#   * standalone, on Linux or macOS, for the tests (no Windows needed):
#       cmake -S src/wsm-macfs -B build-macfs && cmake --build build-macfs && ctest --test-dir build-macfs
#     The tests run the Mac daemon's server (src/wsm-macfs-daemon) against a temporary directory and the Windows client
#     stack against it through an in-memory reverse channel.
cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED PROJECT_NAME)
    project(wsm-macfs LANGUAGES C CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_C_STANDARD 11)
    enable_testing()
    set(WSM_MACFS_STANDALONE ON)
endif()

set(WSM_MACFS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
option(WSM_MACFS_SANITIZE "Build the tests with AddressSanitizer + UBSan (Linux/macOS)" OFF)

# Portable client library: names, the host end of the reverse channel, the path-based FUSE client.
add_library(wsm-macfs-client STATIC
    src/name_codec.cpp
    src/rev_client.cpp
    src/fuse_client.cpp
    src/fs_mapping.cpp
    src/service_config.cpp)
target_include_directories(wsm-macfs-client PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${WSM_MACFS_ROOT}/src/wsm-fs-kext"           # wsm_fs_proto.h (the shared protocol)
    "${WSM_MACFS_ROOT}/src/wsm-virtiofs/include") # wsm/fuse_abi.hpp
find_package(Threads REQUIRED)
target_link_libraries(wsm-macfs-client PUBLIC Threads::Threads)
if(MSVC)
    target_compile_options(wsm-macfs-client PRIVATE /W4)
    set_target_properties(wsm-macfs-client PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")   # same CRT as wsm-macfs.exe (static, nothing to install)
else()
    target_compile_options(wsm-macfs-client PRIVATE -Wall -Wextra)
endif()

if(WIN32)
    # Read-only diagnostics for the shared region (stage 2: check the QEMU device before the Mac daemon exists).
    add_executable(wsm-macfs-probe tools/macfs_probe.cpp)
    target_include_directories(wsm-macfs-probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${WSM_MACFS_ROOT}/src/wsm-fs-kext")

    # The service wsm-macfs.exe needs WinFsp's SDK (installed with WinFsp's "Developer" feature). Found through
    # WINFSP_DIR, else the registry; without it the service is skipped (the client library and probe still build).
    if(NOT WINFSP_DIR)
        get_filename_component(_winfsp "[HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\WinFsp;InstallDir]" ABSOLUTE)
        if(EXISTS "${_winfsp}/inc/winfsp/winfsp.h")
            set(WINFSP_DIR "${_winfsp}" CACHE PATH "WinFsp install folder (with inc/ and lib/)")
        endif()
    endif()
    if(WINFSP_DIR AND EXISTS "${WINFSP_DIR}/inc/winfsp/winfsp.h")
        add_executable(wsm-macfs
            src/service_main.cpp
            src/winfsp_fs.cpp
            src/win_host.cpp
            "${WSM_MACFS_ROOT}/src/wsm-virtiofs/src/fuse_server.cpp")   # loopback mode
        target_include_directories(wsm-macfs PRIVATE "${WINFSP_DIR}/inc" "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(wsm-macfs PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(wsm-macfs PRIVATE wsm-macfs-client "${WINFSP_DIR}/lib/winfsp-x64.lib" advapi32)
        if(MSVC)
            # winfsp-x64.dll lives in WinFsp's folder, not on PATH: delay-load it and FspLoad() it at start.
            target_link_libraries(wsm-macfs PRIVATE delayimp)
            target_link_options(wsm-macfs PRIVATE "/DELAYLOAD:winfsp-x64.dll")
            target_compile_options(wsm-macfs PRIVATE /W4 /utf-8)
            set_target_properties(wsm-macfs PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
        endif()
    else()
        message(STATUS "wsm-macfs: WinFsp SDK not found (set WINFSP_DIR); wsm-macfs.exe is not built")
    endif()
endif()

if(NOT WIN32)
    # The Mac daemon's portable core, built here for the tests (the daemon itself is built on the Mac: see
    # src/wsm-macfs-daemon/build.sh).
    set(DAEMON "${WSM_MACFS_ROOT}/src/wsm-macfs-daemon")
    add_library(wsm-macfs-server STATIC "${DAEMON}/macfs_server.c" "${DAEMON}/macfs_guest.c" "${DAEMON}/macfsd_core.c")
    target_include_directories(wsm-macfs-server PUBLIC "${DAEMON}" "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${WSM_MACFS_ROOT}/src/wsm-fs-kext" "${WSM_MACFS_ROOT}/src/wsm-fs-client")
    target_compile_definitions(wsm-macfs-server PRIVATE _DEFAULT_SOURCE)
    target_compile_options(wsm-macfs-server PRIVATE -Wall -Wextra)
    target_link_libraries(wsm-macfs-server PUBLIC Threads::Threads)

    set(TESTS test_ring test_name_codec test_mapping test_server test_loopback test_macfsd_core)
    foreach(t ${TESTS})
        add_executable(macfs_${t} tests/${t}.cpp)
        target_link_libraries(macfs_${t} PRIVATE wsm-macfs-client wsm-macfs-server)
        target_include_directories(macfs_${t} PRIVATE tests)
        add_test(NAME macfs_${t} COMMAND macfs_${t})
        set_tests_properties(macfs_${t} PROPERTIES TIMEOUT 300)
    endforeach()
    if(WSM_MACFS_SANITIZE)
        foreach(tgt wsm-macfs-client wsm-macfs-server macfs_test_ring macfs_test_name_codec macfs_test_mapping macfs_test_server macfs_test_loopback
                macfs_test_macfsd_core)
            target_compile_options(${tgt} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${tgt} PRIVATE -fsanitize=address,undefined)
        endforeach()
    endif()
endif()
