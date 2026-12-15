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
    src/canvas_display.cpp
    src/multi_display.cpp
    src/desktop_window.cpp
    src/setup_assistant.cpp
    src/runtime_storage.cpp
    src/app_installer.cpp
    src/webdav_server.cpp
    src/updater.cpp
    src/guest_bundle.cpp
    src/companion_host.cpp
    src/mac_apps_taskbar.cpp
    src/clip_transfer.cpp
    src/drag_out.cpp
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
    dwmapi
    propsys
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

# `wsm dev` uploads its Mac helper (src/wsm-guest/dev/wsm-dev.mjs) at the start of each session: embedded at build time.
set(WSM_DEV_GUEST "${CMAKE_CURRENT_SOURCE_DIR}/../wsm-guest/dev/wsm-dev.mjs")
set(WSM_DEV_GUEST_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/wsm_dev_guest_script.inc")
add_custom_command(OUTPUT "${WSM_DEV_GUEST_INC}"
    COMMAND "${CMAKE_COMMAND}" "-DIN=${WSM_DEV_GUEST}" "-DOUT=${WSM_DEV_GUEST_INC}" -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_text.cmake"
    DEPENDS "${WSM_DEV_GUEST}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_text.cmake"
    COMMENT "Embedding the wsm dev Mac helper")
add_executable(wsm src/wsm_cli.cpp src/agent_cli.cpp "${WSM_DEV_GUEST_INC}")
target_include_directories(wsm PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(wsm PRIVATE
    ws2_32      # wsm dev: Metro's /status and a free port on Windows
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
    shell32
    ole32
    bcrypt      # wsm/api_auth.hpp (also #pragma comment for MSVC)
    advapi32
)

add_executable(wsmd src/wsmd.cpp src/runtime_password.cpp src/wsmfile_service.cpp src/app_library_service.cpp)
target_link_libraries(wsmd PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
    ws2_32
    bcrypt      # wsm/api_auth.hpp: the API token
    advapi32
)

# WsmManager.exe: the Manager's entry point. It starts the WinUI app in bin/winui and watches wsmd while it is open
# (src/wsm_manager_launcher.cpp). It has no UI of its own.
add_executable(WsmManager WIN32 src/wsm_manager_launcher.cpp)
target_include_directories(WsmManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(WsmManager PRIVATE
    wsm-core
    ws2_32
    shell32
    user32
)

# Native half of the WinUI Manager (src/wsm-manager-winui): the password calls that must not go over wsmd's HTTP API.
# Lands in bin/ next to WsmManager.exe; the WinUI app looks for it there and in its own folder.
add_library(wsm_manager_bridge SHARED src/wsm_manager_bridge.cpp src/runtime_password.cpp src/session_secret.cpp)
target_include_directories(wsm_manager_bridge PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsm_manager_bridge PRIVATE wsm-core ole32 ws2_32 shell32 advapi32 bcrypt crypt32)

# The WinUI 3 Manager is a .NET project, published self-contained (the .NET and Windows App SDK runtimes are in the
# folder, nothing to install on the target PC) to bin/winui. It is the only Manager, so it is part of the normal build.
# -DWSM_BUILD_WINUI_MANAGER=OFF skips it for a C++-only build (CI); scripts/build-manager-winui.ps1 then builds it alone.
option(WSM_BUILD_WINUI_MANAGER "Build the WinUI 3 Manager (needs the .NET 9 SDK)" ON)
if(WSM_BUILD_WINUI_MANAGER)
    find_program(WSM_DOTNET dotnet)
    if(NOT WSM_DOTNET)
        message(FATAL_ERROR "The WinUI Manager needs the .NET 9 SDK (x64): https://dotnet.microsoft.com/download/dotnet/9.0\n"
                            "Install it, or configure with -DWSM_BUILD_WINUI_MANAGER=OFF for a C++-only build.")
    endif()
    set(WSM_WINUI_PROJECT "${PROJECT_SOURCE_DIR}/src/wsm-manager-winui/WsmManager.csproj")
    add_custom_target(wsm_manager_winui ALL
        COMMAND "${WSM_DOTNET}" publish "${WSM_WINUI_PROJECT}" -c Release -p:Platform=x64 -r win-x64 --self-contained true
                -o "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/winui"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/src/wsm-manager-winui"
        COMMENT "Publishing the WinUI Manager to bin/winui"
        VERBATIM)
    add_dependencies(wsm_manager_winui wsm_manager_bridge)
endif()

# Target of every Mac app's Start menu / Desktop shortcut (GUI subsystem: no console flash).
add_executable(wsmlaunch WIN32 src/wsm_app_launcher.cpp)
target_link_libraries(wsmlaunch PRIVATE ws2_32 shell32 bcrypt advapi32)
target_include_directories(wsmlaunch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/src/wsm-core/include")   # paths.hpp (header only: the WSM root for the wsmd mutex)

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
add_library(wsm-devices STATIC src/devices/wasapi_audio.cpp src/devices/mf_camera.cpp src/devices/raw_input.cpp src/devices/wifi_status.cpp src/devices/device_host.cpp src/devices/bt_host.cpp src/devices/bt_winrt.cpp)
target_include_directories(wsm-devices PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsm-devices PUBLIC ole32 mfplat mf mfreadwrite mfuuid wlanapi windowsapp)   # windowsapp: WinRT Bluetooth (bt_winrt.cpp)
target_compile_definitions(wsm-devices PRIVATE UNICODE _UNICODE)
target_link_libraries(wsmd PRIVATE wsm-devices)   # DeviceHost: /api/settings/devices, QEMU args at each start
