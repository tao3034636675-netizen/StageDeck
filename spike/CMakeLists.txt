add_executable(StageDeckSpike
    spike_main.cpp
    spike_capture.cpp
    spike_hide.cpp
    spike_drag.cpp
    spike_handoff.cpp
)

target_include_directories(StageDeckSpike PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(StageDeckSpike PRIVATE
    d3d11
    dxgi
    dcomp
    dwmapi
    user32
    gdi32
    ole32
    shell32
    runtimeobject
    windowsapp
    psapi
    d3dcompiler
    pdh
    winmm
)
