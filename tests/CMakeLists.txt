add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)

add_executable(wsm_app_sync_tests wsm_app_sync_tests.cpp ../src/wsm-runtime/src/runtime_password.cpp)
target_link_libraries(wsm_app_sync_tests PRIVATE wsm-appman)
target_compile_definitions(wsm_app_sync_tests PRIVATE WSM_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/setup_assistant")
add_test(NAME wsm_app_sync_tests COMMAND wsm_app_sync_tests)

add_executable(wsm_qmp_input_tests wsm_qmp_input_tests.cpp)
add_executable(wsm_child_process_tests wsm_child_process_tests.cpp)
target_link_libraries(wsm_child_process_tests PRIVATE wsm-appman)
add_test(NAME wsm_child_process_tests COMMAND wsm_child_process_tests)
target_link_libraries(wsm_qmp_input_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_input_tests COMMAND wsm_qmp_input_tests)

add_executable(wsm_fullscreen_tests wsm_fullscreen_tests.cpp)
target_link_libraries(wsm_fullscreen_tests PRIVATE wsm-compositor)
add_test(NAME wsm_fullscreen_tests COMMAND wsm_fullscreen_tests)

add_executable(wsm_qmp_inheritance_tests wsm_qmp_inheritance_tests.cpp)
target_link_libraries(wsm_qmp_inheritance_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_inheritance_tests COMMAND wsm_qmp_inheritance_tests)

add_executable(wsm_runtime_storage_tests wsm_runtime_storage_tests.cpp)
target_link_libraries(wsm_runtime_storage_tests PRIVATE wsm-appman)
add_test(NAME wsm_runtime_storage_tests COMMAND wsm_runtime_storage_tests)

add_executable(wsm_macos27_tests wsm_macos27_tests.cpp)
target_include_directories(wsm_macos27_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_macos27_tests COMMAND wsm_macos27_tests)

find_program(WSM_TEST_BASH NAMES bash PATHS "${PROJECT_SOURCE_DIR}/toolchains/msys64/usr/bin" NO_DEFAULT_PATH)
if(WSM_TEST_BASH)
    add_executable(wsm_recovery_script_tests wsm_recovery_script_tests.cpp)
    target_link_libraries(wsm_recovery_script_tests PRIVATE wsm-appman)
    add_test(NAME wsm_recovery_script_tests COMMAND wsm_recovery_script_tests "${WSM_TEST_BASH}")
    add_test(NAME wsm_stage_installer_tests COMMAND "${WSM_TEST_BASH}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wsm-stage-installer-tests.sh"
        "${PROJECT_SOURCE_DIR}/src/wsm-guest/provision/wsm-stage-installer.sh")
endif()

add_executable(wsm_winshot_protocol_tests wsm_winshot_protocol_tests.cpp)
target_include_directories(wsm_winshot_protocol_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include" "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME wsm_winshot_protocol_tests COMMAND wsm_winshot_protocol_tests)

add_executable(wsm_winshot_client_tests wsm_winshot_client_tests.cpp)
target_link_libraries(wsm_winshot_client_tests PRIVATE wsm-appman ws2_32)
add_test(NAME wsm_winshot_client_tests COMMAND wsm_winshot_client_tests)

add_executable(wsm_text_input_tests wsm_text_input_tests.cpp)
target_include_directories(wsm_text_input_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_text_input_tests COMMAND wsm_text_input_tests)

add_executable(wsm_desktop_tests wsm_desktop_tests.cpp)
target_include_directories(wsm_desktop_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_desktop_tests COMMAND wsm_desktop_tests)

add_executable(wsm_desktop_render_tests wsm_desktop_render_tests.cpp)
target_link_libraries(wsm_desktop_render_tests PRIVATE wsm-appman)
add_test(NAME wsm_desktop_render_tests COMMAND wsm_desktop_render_tests)

add_executable(wsm_desktop_shot wsm_desktop_shot.cpp)       # manual: evidence screenshots of the renderer on a real monitor
target_link_libraries(wsm_desktop_shot PRIVATE wsm-appman)
add_executable(wsm_desktop_bench wsm_desktop_bench.cpp)      # manual: measures renderer CPU on this PC
target_link_libraries(wsm_desktop_bench PRIVATE wsm-appman)
add_executable(wsmfs_sftp_tests wsmfs_sftp_tests.cpp)
target_link_libraries(wsmfs_sftp_tests PRIVATE wsmfs-core)
add_test(NAME wsmfs_sftp_tests COMMAND wsmfs_sftp_tests)

add_executable(wsmfs_name_tests wsmfs_name_tests.cpp)
target_link_libraries(wsmfs_name_tests PRIVATE wsmfs-core)
add_test(NAME wsmfs_name_tests COMMAND wsmfs_name_tests)

add_executable(wsm_resource_profiles_tests wsm_resource_profiles_tests.cpp)
target_include_directories(wsm_resource_profiles_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_resource_profiles_tests COMMAND wsm_resource_profiles_tests)

add_executable(wsm_restore_points_tests wsm_restore_points_tests.cpp)
target_include_directories(wsm_restore_points_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_restore_points_tests COMMAND wsm_restore_points_tests)

add_executable(wsm_restore_manager_tests wsm_restore_manager_tests.cpp)
target_link_libraries(wsm_restore_manager_tests PRIVATE wsm-appman)
add_test(NAME wsm_restore_manager_tests COMMAND wsm_restore_manager_tests)

add_executable(wsm_handle_inheritance_tests wsm_handle_inheritance_tests.cpp)
target_link_libraries(wsm_handle_inheritance_tests PRIVATE wsm-appman ws2_32)
add_test(NAME wsm_handle_inheritance_tests COMMAND wsm_handle_inheritance_tests)
add_executable(wsm_icon_builder_tests wsm_icon_builder_tests.cpp)
target_link_libraries(wsm_icon_builder_tests PRIVATE wsm-appman)
add_test(NAME wsm_icon_builder_tests COMMAND wsm_icon_builder_tests)
add_executable(wsm_window_sync_tests wsm_window_sync_tests.cpp)
target_link_libraries(wsm_window_sync_tests PRIVATE wsm-compositor)
add_test(NAME wsm_window_sync_tests COMMAND wsm_window_sync_tests)
add_executable(wsm_window_resize_tests wsm_window_resize_tests.cpp)
target_include_directories(wsm_window_resize_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-compositor/include")
add_test(NAME wsm_window_resize_tests COMMAND wsm_window_resize_tests)
add_executable(wsm_guest_display_tests wsm_guest_display_tests.cpp)
target_include_directories(wsm_guest_display_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_guest_display_tests COMMAND wsm_guest_display_tests)

add_executable(wsm_gpu_select_tests wsm_gpu_select_tests.cpp)
target_include_directories(wsm_gpu_select_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_gpu_select_tests COMMAND wsm_gpu_select_tests)

add_executable(wsm_full_session_tests wsm_full_session_tests.cpp)
target_link_libraries(wsm_full_session_tests PRIVATE wsm-appman)
add_test(NAME wsm_full_session_tests COMMAND wsm_full_session_tests)
add_executable(wsm_net_tests wsm_net_tests.cpp)
target_include_directories(wsm_net_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_net_tests COMMAND wsm_net_tests)

add_executable(wsm_vk_probe_tests wsm_vk_probe_tests.cpp)
target_link_libraries(wsm_vk_probe_tests PRIVATE wsm-core)
add_test(NAME wsm_vk_probe_tests COMMAND wsm_vk_probe_tests)
add_executable(wsm_storage_disk_tests wsm_storage_disk_tests.cpp)
target_include_directories(wsm_storage_disk_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_storage_disk_tests COMMAND wsm_storage_disk_tests)

foreach(t tray_menu hotkeys host_resources thumbnail shell_frame guest_drop audio_input dev_tools)
    add_executable(wsm_${t}_tests wsm_${t}_tests.cpp)
    target_include_directories(wsm_${t}_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include" "${PROJECT_SOURCE_DIR}/src/wsm-compositor/include")
    add_test(NAME wsm_${t}_tests COMMAND wsm_${t}_tests)
endforeach()

add_executable(wsm_hotkey_manager_tests wsm_hotkey_manager_tests.cpp)
target_include_directories(wsm_hotkey_manager_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
target_link_libraries(wsm_hotkey_manager_tests PRIVATE dwmapi user32)
add_test(NAME wsm_hotkey_manager_tests COMMAND wsm_hotkey_manager_tests)

add_executable(wsm_host_governor_tests wsm_host_governor_tests.cpp)
target_include_directories(wsm_host_governor_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_host_governor_tests COMMAND wsm_host_governor_tests)

add_executable(wsm_dwm_thumbnail_probe wsm_dwm_thumbnail_probe.cpp)
target_link_libraries(wsm_dwm_thumbnail_probe PRIVATE wsm-compositor dwmapi gdi32 user32)
add_test(NAME wsm_dwm_thumbnail_probe COMMAND wsm_dwm_thumbnail_probe)
target_link_libraries(wsm_shell_frame_tests PRIVATE dwmapi user32 advapi32)

add_executable(wsm_dpi_probe wsm_dpi_probe.cpp)
target_link_libraries(wsm_dpi_probe PRIVATE wsm-compositor gdi32 user32)
add_test(NAME wsm_dpi_probe COMMAND wsm_dpi_probe)

add_executable(wsm_drop_target_tests wsm_drop_target_tests.cpp)
target_link_libraries(wsm_drop_target_tests PRIVATE wsm-compositor ole32 shell32 user32)
add_test(NAME wsm_drop_target_tests COMMAND wsm_drop_target_tests)

foreach(t mac_apps companion guest_integration clip drag progress mac_shell agent_policy mcp_server full_session_model window_owner window_offsets api_auth qmp_locate dev_loop)
    add_executable(wsm_${t}_tests wsm_${t}_tests.cpp)
    target_include_directories(wsm_${t}_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
    add_test(NAME wsm_${t}_tests COMMAND wsm_${t}_tests)
endforeach()

# wsm build (docs/wsm-build.md): the pure half on fixture logs; the guest driver end to end needs python3 (POSIX only).
add_executable(wsm_mac_build_tests wsm_mac_build_tests.cpp)
target_include_directories(wsm_mac_build_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_mac_build_tests COMMAND wsm_mac_build_tests "${PROJECT_SOURCE_DIR}")
add_executable(wsm_busy_leases_tests wsm_busy_leases_tests.cpp)
target_include_directories(wsm_busy_leases_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_busy_leases_tests COMMAND wsm_busy_leases_tests)

# Guest payload updater (pure parts; the end-to-end leg needs /bin/sh, python3 and unzip, so not on Windows).
add_executable(wsm_guest_bundle_tests wsm_guest_bundle_tests.cpp ../src/wsm-runtime/src/guest_bundle.cpp)
target_include_directories(wsm_guest_bundle_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_guest_bundle_tests COMMAND wsm_guest_bundle_tests "${PROJECT_SOURCE_DIR}")

# `wsm sim` (iOS Simulator for agents): arguments, the Mac command, fps from the desktop counters.
add_executable(wsm_sim_cli_tests wsm_sim_cli_tests.cpp)
target_include_directories(wsm_sim_cli_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_sim_cli_tests COMMAND wsm_sim_cli_tests)

# Host calls to guest scripts: wsmg first, the copied script as fallback (the shell leg is POSIX only).
add_executable(wsm_guest_tool_tests wsm_guest_tool_tests.cpp)
target_include_directories(wsm_guest_tool_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_guest_tool_tests COMMAND wsm_guest_tool_tests "${PROJECT_SOURCE_DIR}")

add_executable(wsm_notify_tests wsm_notify_tests.cpp)
target_include_directories(wsm_notify_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_notify_tests COMMAND wsm_notify_tests)

add_executable(wsm_second_display_tests wsm_second_display_tests.cpp)
target_include_directories(wsm_second_display_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_second_display_tests COMMAND wsm_second_display_tests)
add_executable(wsm_canvas_tests wsm_canvas_tests.cpp)
target_include_directories(wsm_canvas_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_canvas_tests COMMAND wsm_canvas_tests)

add_executable(wsm_backup_export_tests wsm_backup_export_tests.cpp)
target_include_directories(wsm_backup_export_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_backup_export_tests COMMAND wsm_backup_export_tests)

add_executable(wsm_wsmfile_tests wsm_wsmfile_tests.cpp)
target_include_directories(wsm_wsmfile_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_wsmfile_tests COMMAND wsm_wsmfile_tests "${PROJECT_SOURCE_DIR}")

add_executable(wsm_app_library_tests wsm_app_library_tests.cpp)
target_include_directories(wsm_app_library_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_app_library_tests COMMAND wsm_app_library_tests)
add_executable(wsm_virtiofs_tests wsm_virtiofs_tests.cpp)
target_link_libraries(wsm_virtiofs_tests PRIVATE wsm-virtiofs)
add_test(NAME wsm_virtiofs_tests COMMAND wsm_virtiofs_tests)

add_executable(wsm_virtiofs_bench wsm_virtiofs_bench.cpp)
target_link_libraries(wsm_virtiofs_bench PRIVATE wsm-virtiofs)

# WSM bus and virtual devices (docs/wsm-bus.md, docs/virtual-devices.md): pure host parts. tests/bus/run.sh also runs these
# on Linux, together with the guest C core.
foreach(t bus audio_dsp camera input usb_dedicated status device_settings meminfo memory_cli bus_connect bt sip_settings glass_settings)
    add_executable(wsm_${t}_tests bus/wsm_${t}_tests.cpp)
    target_include_directories(wsm_${t}_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
    add_test(NAME wsm_${t}_tests COMMAND wsm_${t}_tests)
endforeach()

add_executable(wsm_traffic_lights_tests wsm_traffic_lights_tests.cpp)
target_include_directories(wsm_traffic_lights_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-compositor/include" "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_traffic_lights_tests COMMAND wsm_traffic_lights_tests)
add_executable(wsm_graphics_fallback_tests wsm_graphics_fallback_tests.cpp)
target_include_directories(wsm_graphics_fallback_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_graphics_fallback_tests COMMAND wsm_graphics_fallback_tests)

add_executable(wsm_host_timezone_tests wsm_host_timezone_tests.cpp)
target_include_directories(wsm_host_timezone_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_host_timezone_tests COMMAND wsm_host_timezone_tests)

add_executable(wsm_service_port_tests wsm_service_port_tests.cpp)
target_include_directories(wsm_service_port_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_service_port_tests COMMAND wsm_service_port_tests)

add_executable(wsm_webdav_tests wsm_webdav_tests.cpp)
target_link_libraries(wsm_webdav_tests PRIVATE wsm-appman ws2_32)
add_test(NAME wsm_webdav_tests COMMAND wsm_webdav_tests)

add_executable(wsm_event_log_tests wsm_event_log_tests.cpp)
target_link_libraries(wsm_event_log_tests PRIVATE wsm-core)
add_test(NAME wsm_event_log_tests COMMAND wsm_event_log_tests)
