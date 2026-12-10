add_library(wsm-appman STATIC
    src/app_registry.cpp
    src/guest_bridge.cpp
    src/shell_integration.cpp
    src/icon_builder.cpp
    src/provisioner.cpp
    src/runtime_host.cpp
    src/network_service.cpp
    src/window_streamer.cpp
    src/winshot_client.cpp
    src/desktop_window.cpp
    src/setup_assistant.cpp
    src/runtime_storage.cpp
    src/app_installer.cpp
    src/webdav_server.cpp
    src/updater.cpp
    src/restore_manager.cpp
    src/session_secret.cpp
    src/guest_script.cpp
    src/windows_region.cpp
    src/full_session_ctl.cpp
    src/notify_os.cpp
    src/notify_service.cpp
)
target_include_directories(wsm-appman PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(wsm-appman PUBLIC
    iphlpapi
    wsm-core
    wsm-compositor
    wsm-services
    ws2_32
    d3d11
    dxgi
    d3dcompiler
    ole32
    shell32
    shlwapi
    windowscodecs
    advapi32
    psapi
    winhttp
    bcrypt
    crypt32
    windowsapp
)

add_executable(wsm_icon_regen src/wsm_icon_regen.cpp)
target_link_libraries(wsm_icon_regen PRIVATE wsm-appman)

# Optional LAN card for the Mac (Settings > Network > Bridged). Npcap is loaded at run time.
add_executable(wsm-netbridge src/wsm_netbridge.cpp)
target_include_directories(wsm-netbridge PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsm-netbridge PRIVATE ws2_32 iphlpapi)

add_executable(wsm src/wsm_cli.cpp)
target_link_libraries(wsm PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)

add_executable(wsmd src/wsmd.cpp src/runtime_password.cpp src/wsmfile_service.cpp src/app_library_service.cpp)
target_link_libraries(wsmd PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
    ws2_32
)

add_executable(WsmManager WIN32 src/wsm_manager_launcher.cpp src/runtime_password.cpp src/session_secret.cpp)
target_include_directories(WsmManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(WSM_WEBVIEW2_DIR "${PROJECT_SOURCE_DIR}/third_party/webview2" CACHE PATH "Extracted Microsoft.Web.WebView2 SDK")
target_include_directories(WsmManager PRIVATE
    "${WSM_WEBVIEW2_DIR}/build/native/include"
)
target_link_libraries(WsmManager PRIVATE
    wsm-core
    "${WSM_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    dwmapi
    ole32
    ws2_32
    shell32
    advapi32
    bcrypt
    crypt32
)

# Native half of the WinUI Manager (src/wsm-manager-winui): the password calls that must not go over wsmd's HTTP API.
# Lands in bin/ next to WsmManager.exe; the WinUI app looks for it there and in its own folder.
add_library(wsm_manager_bridge SHARED src/wsm_manager_bridge.cpp src/runtime_password.cpp src/session_secret.cpp)
target_include_directories(wsm_manager_bridge PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsm_manager_bridge PRIVATE wsm-core ole32 ws2_32 shell32 advapi32 bcrypt crypt32)

# The WinUI 3 Manager itself is a .NET project. Off by default so a C++-only build (and CI) doesn't need the .NET SDK;
# scripts/build-manager-winui.ps1 builds it on its own. With the option on, "cmake --build" also publishes it to bin/winui.
option(WSM_BUILD_WINUI_MANAGER "Build the WinUI 3 Manager (needs the .NET 9 SDK)" OFF)
if(WSM_BUILD_WINUI_MANAGER)
    find_program(WSM_DOTNET dotnet REQUIRED)
    set(WSM_WINUI_PROJECT "${PROJECT_SOURCE_DIR}/src/wsm-manager-winui/WsmManager.csproj")
    add_custom_target(wsm_manager_winui ALL
        COMMAND "${WSM_DOTNET}" publish "${WSM_WINUI_PROJECT}" -c Release -p:Platform=x64 -r win-x64 --self-contained true
                -o "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/winui"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/src/wsm-manager-winui"
        COMMENT "Building the WinUI Manager"
        VERBATIM)
    add_dependencies(wsm_manager_winui wsm_manager_bridge)
endif()

# Target of every Mac app's Start menu / Desktop shortcut (GUI subsystem: no console flash).
add_executable(wsmlaunch WIN32 src/wsm_app_launcher.cpp)
target_link_libraries(wsmlaunch PRIVATE ws2_32 shell32)
target_include_directories(wsmlaunch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")

# App icon: compiled with rc.exe directly (the Ninja RC rule passes "-I dir", which this rc rejects).
set(WSM_RES "${CMAKE_CURRENT_BINARY_DIR}/wsm.res")
add_custom_command(OUTPUT "${WSM_RES}"
    COMMAND "${CMAKE_RC_COMPILER}" /nologo /fo "${WSM_RES}" "${CMAKE_CURRENT_SOURCE_DIR}/wsm.rc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/wsm.rc" "${CMAKE_SOURCE_DIR}/assets/brand/wsm.ico"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
add_custom_target(wsm_icon_res DEPENDS "${WSM_RES}")
foreach(t wsm wsmd WsmManager wsmlaunch)
    add_dependencies(${t} wsm_icon_res)
    target_link_options(${t} PRIVATE "${WSM_RES}")
endforeach()

# Virtual devices for the Mac (docs/virtual-devices.md): WASAPI, Media Foundation, Raw Input/XInput, Wi-Fi status,
# and the DeviceHost that runs them on the WSM bus. The pure parts are header-only and tested in tests/bus.
add_library(wsm-devices STATIC src/devices/wasapi_audio.cpp src/devices/mf_camera.cpp src/devices/raw_input.cpp src/devices/wifi_status.cpp src/devices/device_host.cpp)
target_include_directories(wsm-devices PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsm-devices PUBLIC ole32 mfplat mf mfreadwrite mfuuid wlanapi)
target_compile_definitions(wsm-devices PRIVATE UNICODE _UNICODE)
target_link_libraries(wsmd PRIVATE wsm-devices)   # DeviceHost: /api/settings/devices, QEMU args at each start
