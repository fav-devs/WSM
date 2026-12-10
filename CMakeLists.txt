cmake_minimum_required(VERSION 3.25)
project(WSM VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /utf-8 /EHsc /MP)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

add_subdirectory(src/wsm-proto)
add_subdirectory(src/wsm-core)
add_subdirectory(src/wsm-compositor)
add_subdirectory(src/wsm-services)
add_subdirectory(src/wsm-runtime)
add_subdirectory(src/wsm-files)
add_subdirectory(src/wsm-virtiofs)

# Mac files in Explorer (docs/mac-in-windows.md): experimental, off by default.
option(WSM_BUILD_MACFS "Build wsm-macfs (the Mac's files as a Windows drive, needs WinFsp for the service)" OFF)
if(WSM_BUILD_MACFS)
    add_subdirectory(src/wsm-macfs)
endif()

enable_testing()
add_subdirectory(tests)
