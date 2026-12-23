add_library(wsm-compositor STATIC
    src/compositor.cpp
)

target_include_directories(wsm-compositor PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(wsm-compositor PUBLIC
    wsm-proto
    d3d11
    dxgi
    dcomp
    d3dcompiler
    user32
    ole32      # drag and drop (RegisterDragDrop, DoDragDrop)
    shell32    # CF_HDROP, SHCreateStdEnumFmtEtc
    imm32
)
