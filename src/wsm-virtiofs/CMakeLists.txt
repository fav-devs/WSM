# Experimental virtio-fs host side (docs/native-storage.md, design F).
add_library(wsm-virtiofs STATIC src/fuse_server.cpp)
target_include_directories(wsm-virtiofs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_executable(wsm-virtiofsd src/wsm_virtiofsd.cpp)
target_link_libraries(wsm-virtiofsd PRIVATE wsm-virtiofs ws2_32)
