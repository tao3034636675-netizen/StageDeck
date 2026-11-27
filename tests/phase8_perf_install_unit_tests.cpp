#include "core/DragController.h"
#include "core/FlightController.h"
#include "core/InstallerService.h"
#include "core/StripController.h"
#include "core/TopBarController.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

using namespace stagedeck;
using namespace stagedeck::core;
namespace fs = std::filesystem;

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const char* msg, const std::string& detail = {}) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::printf("  [FAIL] %s%s\n", msg, detail.empty() ? "" : (" (" + detail + ")").c_str());
    }
}

fs::path selfExePath() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return fs::path(std::wstring(buf, n));
}

void testInstallerSafetyAndLifecycle() {
    std::printf("[Test 1] User-mode InstallerService safety guard, install, .lnk shortcuts, autostart & clean uninstall\n");
    const fs::path self = selfExePath();
    const fs::path binDir = self.parent_path().parent_path() / L"src";
    const fs::path rootDir = self.parent_path().parent_path().parent_path();

    // 1. Safety guard must refuse real user Start Menu / Startup / Programs paths in test mode
    InstallPaths realPaths = InstallerService::defaultUserPaths(binDir, rootDir, true);
    realPaths.testModeForbidRealShellPaths = true;
    check(InstallerService::isRealUserShellPath(realPaths.installDir), "default installDir recognized as real user path");
    check(InstallerService::isRealUserShellPath(realPaths.startMenuDir), "default startMenuDir recognized as real user path");
    check(InstallerService::isRealUserShellPath(realPaths.startupDir), "default startupDir recognized as real user path");
    const InstallReport refusedRep = InstallerService::install(realPaths);
    check(!refusedRep.ok, "testModeForbidRealShellPaths refuses writing to real user paths", refusedRep.error);

    // 2. Install into isolated temporary directory (enableAutoStart = false)
    std::error_code ec;
    const fs::path tempRoot = fs::temp_directory_path(ec) / (L"sd_p8_unit_" + std::to_wstring(GetCurrentProcessId()));
    fs::remove_all(tempRoot, ec);

    InstallPaths testPaths{};
    testPaths.sourceBinDir = binDir;
    testPaths.projectRootDir = rootDir;
    testPaths.installDir = tempRoot / L"Programs" / L"StageDeck";
    testPaths.startMenuDir = tempRoot / L"StartMenu" / L"Programs" / L"StageDeck";
    testPaths.startupDir = tempRoot / L"StartMenu" / L"Programs" / L"Startup";
    testPaths.appDataDir = tempRoot / L"LocalAppData" / L"StageDeck";
    testPaths.enableAutoStart = false;
    testPaths.testModeForbidRealShellPaths = true;

    check(!InstallerService::isRealUserShellPath(testPaths.installDir), "temp installDir is not a real user shell path");

    const InstallReport rep1 = InstallerService::install(testPaths);
    check(rep1.ok, "install (enableAutoStart=false) succeeded in temp dir", rep1.error);
    {
        std::ifstream launchIn(testPaths.installDir / L"启动StageDeck.bat", std::ios::binary);
        std::string launchText((std::istreambuf_iterator<char>(launchIn)), std::istreambuf_iterator<char>());
        check(launchText.find("'*'") != std::string::npos && launchText.find("applicationframehost") != std::string::npos,
            "installed 启动StageDeck.bat supports '*' wildcard and system exclusions");
    }

    std::string verifyReason;
    check(InstallerService::verifyInstallation(testPaths, &verifyReason),
        "verifyInstallation passes for enableAutoStart=false", verifyReason);

    // 3. Re-install with enableAutoStart = true and custom 要接管的程序.txt preserved
    {
        std::ofstream customCfg(testPaths.installDir / L"要接管的程序.txt", std::ios::binary | std::ios::trunc);
        customCfg << "notepad.exe\r\ncalc.exe\r\n";
    }
    testPaths.enableAutoStart = true;
    const InstallReport rep2 = InstallerService::install(testPaths);
    check(rep2.ok, "install (enableAutoStart=true) succeeded in temp dir", rep2.error);
    check(InstallerService::verifyInstallation(testPaths, &verifyReason),
        "verifyInstallation passes for enableAutoStart=true", verifyReason);

    // Verify custom 要接管的程序.txt was preserved on upgrade/re-install
    {
        std::ifstream in(testPaths.installDir / L"要接管的程序.txt", std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(content.find("calc.exe") != std::string::npos, "existing user 要接管的程序.txt preserved on re-install");
    }

    // 4. Create an empty appDataDir and verify uninstall removes everything cleanly
    fs::create_directories(testPaths.appDataDir, ec);
    check(fs::exists(testPaths.appDataDir, ec), "empty appDataDir created before uninstall");

    const InstallReport unRep = InstallerService::uninstall(testPaths);
    check(unRep.ok, "uninstall succeeded", unRep.error);
    check(InstallerService::verifyCleanUninstall(testPaths, &verifyReason),
        "verifyCleanUninstall confirms zero leftover files or directories", verifyReason);

    // 5. Verify uninstall NEVER deletes a non-empty appDataDir that still has a recovery journal
    fs::create_directories(testPaths.appDataDir, ec);
    {
        std::ofstream dummyJournal(testPaths.appDataDir / L"recovery.bin", std::ios::binary);
        dummyJournal << "active";
    }
    InstallerService::uninstall(testPaths);
    check(fs::exists(testPaths.appDataDir / L"recovery.bin", ec),
        "uninstall preserves non-empty appDataDir containing an active recovery file");

    fs::remove_all(tempRoot, ec);
}

void testControllersCpuThroughput() {
    std::printf("[Test 2] 160 Hz controller tick CPU budget benchmark (< 0.05 ms per frame)\n");
    StripController strip;
    strip.setDisplayMetrics(2160, 1.5f);
    strip.setGroups({ 1, 2, 3, 4, 5, 6, 7, 8 }, 0.0);
    strip.revealNow(0.0);

    FlightController flight;
    FlightWindowSpec inSpec{};
    inSpec.hwnd = 101;
    inSpec.groupId = 1;
    inSpec.layerIndex = 0;
    inSpec.layerCount = 1;
    inSpec.isTopOfGroup = true;
    inSpec.startRect = { 36.0f, 100.0f, 383.0f, 317.0f };
    inSpec.destRect = { 900.0f, 260.0f, 1900.0f, 980.0f };
    inSpec.startTilt = 1.0f;
    inSpec.destTilt = 0.0f;
    flight.startTransition(1, 0.0, { inSpec }, {});

    DragController drag;
    DragStartSpec dSpec{};
    dSpec.hwnd = 202;
    dSpec.sourceGroupId = 2;
    dSpec.startWindowRect = { 900.0f, 260.0f, 1900.0f, 980.0f };
    dSpec.grabCursorX = 1200.0f;
    dSpec.grabCursorY = 280.0f;
    drag.beginDrag(dSpec, 0.0);
    drag.updateDragMove(200.0f, 400.0f, std::nullopt, 6.25);

    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kFrames = 2000;
    for (int i = 1; i <= kFrames; ++i) {
        const double nowMs = static_cast<double>(i) * 6.25;
        strip.tick(nowMs);
        flight.tick(nowMs, static_cast<uint64_t>(i));
        drag.tick(nowMs);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double perFrameMs = totalMs / static_cast<double>(kFrames);
    std::printf("  2000 controller ticks total=%.3f ms (%.5f ms/frame)\n", totalMs, perFrameMs);
    check(perFrameMs < 0.05, "controller tick CPU time is well under 0.05 ms/frame");
}

} // namespace

int main() {
    std::printf("=== StageDeck Phase 8 Performance & Installer Unit Tests ===\n");
    testInstallerSafetyAndLifecycle();
    testControllersCpuThroughput();
    std::printf("=== SUMMARY: PASS=%d FAIL=%d ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
