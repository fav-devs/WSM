# wsmfs: expose the macOS guest's files in Windows Explorer through SFTP over WSM's own SSH key and
# the Windows Cloud Files API. No driver, no administrator rights. See docs/mac-files.md.
add_library(wsmfs-core STATIC
    src/sftp.cpp
    src/name_map.cpp
    src/ssh_transport.cpp
)
target_include_directories(wsmfs-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsmfs-core PUBLIC Normaliz)

add_executable(wsmfs src/main.cpp src/provider.cpp src/sync_root.cpp)
target_include_directories(wsmfs PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
target_link_libraries(wsmfs PRIVATE wsmfs-core CldApi windowsapp ole32 shell32 advapi32 shlwapi)
add_custom_command(TARGET wsmfs POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PROJECT_SOURCE_DIR}/assets/brand/wsm.ico" "$<TARGET_FILE_DIR:wsmfs>/wsm.ico")
