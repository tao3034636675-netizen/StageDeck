add_library(StageDeckCore STATIC
    common/AppSettings.cpp
    common/Logger.cpp
    common/PerfDiag.cpp
    common/Utf8.cpp
    core/DragController.cpp
    core/FlightController.cpp
    core/InstallerService.cpp
    core/LunarCalendar.cpp
    core/RightDockController.cpp
    core/StageModel.cpp
    core/StripController.cpp
    core/TopBarController.cpp
    core/DesktopDrawerController.cpp
    window/RecoveryJournal.cpp
    window/RescueService.cpp
    window/SafeCalls.cpp
    window/WindowMover.cpp
    window/WindowTracker.cpp
)

target_include_directories(StageDeckCore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(StageDeckCore PUBLIC
    dwmapi
    user32
    gdi32
    ole32
    oleaut32
    shell32
    propsys
    psapi
    advapi32
)

add_library(StageDeckVisual STATIC
    visual/CaptureService.cpp
    visual/DesktopDrawerOverlay.cpp
    visual/DesktopItemsBridge.cpp
    visual/FileTransferHelper.cpp
    visual/FlightOverlay.cpp
    visual/LiquidGlassSurface.cpp
    visual/RightDockOverlay.cpp
    visual/SettingsWindow.cpp
    visual/StripInputHook.cpp
    visual/StripOverlay.cpp
    visual/StripRenderer.cpp
    visual/TopBarOverlay.cpp
    visual/TopBarRenderer.cpp
    visual/TrayBridge.cpp
)

target_link_libraries(StageDeckVisual PUBLIC
    StageDeckCore
    comctl32
    comdlg32
    d2d1
    dwrite
    windowscodecs
    dxguid
    version
    d3d11
    dxgi
    dcomp
    d3dcompiler
    runtimeobject
    windowsapp
    shcore
    iphlpapi
    imm32
    oleaut32
)

set(STAGEDECK_APP_SOURCES app/main.cpp app/StageDeckApp.cpp)
set(STAGEDECK_WATCHDOG_SOURCES watchdog/watchdog_main.cpp)

add_executable(StageDeckWatchdog ${STAGEDECK_WATCHDOG_SOURCES})
add_executable(StageDeck ${STAGEDECK_APP_SOURCES})

# Same sources with the fault-injection switches and test messages; the release binaries do not contain them.
add_executable(StageDeckWatchdogTest ${STAGEDECK_WATCHDOG_SOURCES})
add_executable(StageDeckTest ${STAGEDECK_APP_SOURCES})
target_compile_definitions(StageDeckWatchdogTest PRIVATE STAGEDECK_TEST_HOOKS=1)
target_compile_definitions(StageDeckTest PRIVATE STAGEDECK_TEST_HOOKS=1)

# The main program starts the watchdog from its own directory, so all four must end up together.
# Use WIN32 (GUI) subsystem with wmainCRTStartup so launching via desktop/Startup shortcuts never pops a terminal window,
# while CLI flags, exit codes, and redirected stdout/stderr pipes in tests keep working identically.
set_target_properties(StageDeck StageDeckWatchdog StageDeckTest StageDeckWatchdogTest PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    WIN32_EXECUTABLE TRUE
)
if(MSVC)
    foreach(t StageDeck StageDeckWatchdog StageDeckTest StageDeckWatchdogTest)
        target_link_options(${t} PRIVATE /ENTRY:wmainCRTStartup)
    endforeach()
endif()
foreach(t StageDeckWatchdog StageDeckWatchdogTest)
    target_link_libraries(${t} PRIVATE StageDeckCore)
endforeach()
foreach(t StageDeck StageDeckTest)
    target_link_libraries(${t} PRIVATE StageDeckCore StageDeckVisual)
endforeach()

add_dependencies(StageDeck StageDeckWatchdog)
add_dependencies(StageDeckTest StageDeckWatchdogTest)
