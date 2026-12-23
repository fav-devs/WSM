add_library(wsm-core STATIC
    src/host_probe.cpp
    src/event_log.cpp
    src/vm_manager.cpp
    src/qmp_unix.cpp
)

target_include_directories(wsm-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(wsm-core PUBLIC
    wsm-proto
    dxgi
    ws2_32
)
