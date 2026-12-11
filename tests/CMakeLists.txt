add_executable(StageDeckUnitTests
    phase1_unit_tests.cpp
    unit_recovery.cpp
)
target_link_libraries(StageDeckUnitTests PRIVATE StageDeckCore)

# Finds the product executables through its own path (build/tests -> build/src).
add_executable(StageDeckPhase1Verify
    phase1_desktop_tests.cpp
)
target_link_libraries(StageDeckPhase1Verify PRIVATE StageDeckCore)
add_dependencies(StageDeckPhase1Verify StageDeck StageDeckWatchdog StageDeckTest StageDeckWatchdogTest)

add_executable(StageDeckPhase2LayoutTests
    phase2_layout_tests.cpp
)
target_link_libraries(StageDeckPhase2LayoutTests PRIVATE StageDeckCore)

add_executable(StageDeckPhase2PixelUnitTests
    phase2_pixel_unit_tests.cpp
    phase2_pixels.cpp
)
target_link_libraries(StageDeckPhase2PixelUnitTests PRIVATE StageDeckCore StageDeckVisual)

add_executable(StageDeckPhase2Verify
    phase2_desktop_tests.cpp
    phase2_pixels.cpp
)
target_link_libraries(StageDeckPhase2Verify PRIVATE StageDeckCore StageDeckVisual)
add_dependencies(StageDeckPhase2Verify StageDeck StageDeckWatchdog)

add_executable(StageDeckPhase3UnitTests
    phase3_unit_tests.cpp
    phase3_pixels.cpp
)
target_link_libraries(StageDeckPhase3UnitTests PRIVATE StageDeckCore StageDeckVisual)

add_executable(StageDeckPhase3InputTests
    phase3_input_tests.cpp
)
target_link_libraries(StageDeckPhase3InputTests PRIVATE StageDeckCore StageDeckVisual)

add_executable(StageDeckPhase3Verify
    phase3_desktop_tests.cpp
    phase3_pixels.cpp
)
target_link_libraries(StageDeckPhase3Verify PRIVATE StageDeckCore StageDeckVisual)
add_dependencies(StageDeckPhase3Verify StageDeck StageDeckWatchdog)

add_executable(StageDeckPhase3AnimUnitTests
    phase3_anim_unit_tests.cpp
    phase3_anim_analysis.cpp
)
target_link_libraries(StageDeckPhase3AnimUnitTests PRIVATE StageDeckCore mfplat mfreadwrite mfuuid ole32)

add_executable(StageDeckPhase3AnimVerify
    phase3_anim_verify.cpp
    phase3_anim_analysis.cpp
)
target_link_libraries(StageDeckPhase3AnimVerify PRIVATE StageDeckCore StageDeckVisual mfplat mfreadwrite mfuuid ole32 psapi)
add_dependencies(StageDeckPhase3AnimVerify StageDeck StageDeckTest StageDeckWatchdog StageDeckWatchdogTest)

# Phase 4 gate: Chromium wake-up behind an occluder (SPIKE.md section 7). Starts its own Edge with a temporary profile.
add_executable(StageDeckPhase4ChromiumGate
    phase4_chromium_gate.cpp
)
target_link_libraries(StageDeckPhase4ChromiumGate PRIVATE StageDeckCore d3d11 dxgi runtimeobject windowsapp shcore)

add_executable(StageDeckPhase4PendingUnitTests
    phase4_pending_unit_tests.cpp
)
target_link_libraries(StageDeckPhase4PendingUnitTests PRIVATE StageDeckCore)

add_executable(StageDeckPhase4FlightUnitTests
    phase4_flight_unit_tests.cpp
    phase3_anim_analysis.cpp
)
target_link_libraries(StageDeckPhase4FlightUnitTests PRIVATE StageDeckCore mfplat mfreadwrite mfuuid ole32)

add_executable(StageDeckPhase4FlightVerify
    phase4_flight_verify.cpp
    phase3_anim_analysis.cpp
)
target_link_libraries(StageDeckPhase4FlightVerify PRIVATE StageDeckCore StageDeckVisual mfplat mfreadwrite mfuuid ole32 psapi)
add_dependencies(StageDeckPhase4FlightVerify StageDeck StageDeckTest StageDeckWatchdog StageDeckWatchdogTest)

add_executable(StageDeckPhase5DragUnitTests
    phase5_drag_unit_tests.cpp
)
target_link_libraries(StageDeckPhase5DragUnitTests PRIVATE StageDeckCore)

add_executable(StageDeckPhase5DragVerify
    phase5_drag_verify.cpp
)
target_link_libraries(StageDeckPhase5DragVerify PRIVATE StageDeckCore StageDeckVisual ole32 psapi)
add_dependencies(StageDeckPhase5DragVerify StageDeck StageDeckTest StageDeckWatchdog StageDeckWatchdogTest)

add_executable(StageDeckPhase6TopBarUnitTests
    phase6_topbar_unit_tests.cpp
)
target_link_libraries(StageDeckPhase6TopBarUnitTests PRIVATE StageDeckCore StageDeckVisual)

add_executable(StageDeckPhase6TopBarVerify
    phase6_topbar_verify.cpp
)
target_link_libraries(StageDeckPhase6TopBarVerify PRIVATE StageDeckCore StageDeckVisual ole32 psapi)
add_dependencies(StageDeckPhase6TopBarVerify StageDeck StageDeckTest StageDeckWatchdog StageDeckWatchdogTest)

add_executable(StageDeckPhase8UnitTests
    phase8_perf_install_unit_tests.cpp
)
target_link_libraries(StageDeckPhase8UnitTests PRIVATE StageDeckCore ole32 shell32)

add_executable(StageDeckPhase8Verify
    phase8_perf_install_verify.cpp
)
target_link_libraries(StageDeckPhase8Verify PRIVATE StageDeckCore StageDeckVisual ole32 shell32 psapi)
add_dependencies(StageDeckPhase8Verify StageDeck StageDeckTest StageDeckWatchdog StageDeckWatchdogTest)

add_executable(StageDeckFullSpecUnitTests
    full_spec_unit_tests.cpp
)
target_link_libraries(StageDeckFullSpecUnitTests PRIVATE StageDeckCore StageDeckVisual)

add_executable(StageDeckDrawerPerfBench
    drawer_perf_bench.cpp
)
target_link_libraries(StageDeckDrawerPerfBench PRIVATE StageDeckCore StageDeckVisual)

