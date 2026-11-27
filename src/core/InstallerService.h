#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace stagedeck::core {

struct InstallPaths {
    std::filesystem::path sourceBinDir;   // Directory containing StageDeck.exe & StageDeckWatchdog.exe
    std::filesystem::path projectRootDir; // Optional root containing 要接管的程序.txt
    std::filesystem::path installDir;     // Target install directory (e.g. %LOCALAPPDATA%\Programs\StageDeck)
    std::filesystem::path startMenuDir;   // Target Start Menu folder (e.g. %APPDATA%\...\Programs\StageDeck)
    std::filesystem::path startupDir;     // Target Startup folder (e.g. %APPDATA%\...\Programs\Startup)
    std::filesystem::path appDataDir;     // Runtime data folder (e.g. %LOCALAPPDATA%\StageDeck)
    bool enableAutoStart = false;
    bool testModeForbidRealShellPaths = false; // Safety guard: refuses real Start Menu / Startup in tests
};

struct InstallReport {
    bool ok = false;
    std::string error;
    std::vector<std::filesystem::path> createdFiles;
};

class InstallerService {
public:
    static InstallPaths defaultUserPaths(
        const std::filesystem::path& sourceBinDir,
        const std::filesystem::path& projectRootDir,
        bool enableAutoStart = false);

    // Returns true if the given path overlaps the real user Start Menu, Startup, or %LOCALAPPDATA%\Programs.
    static bool isRealUserShellPath(const std::filesystem::path& p);

    // Installs StageDeck binaries, launcher script, default app list, Start Menu shortcut, and optional Startup shortcut.
    // Requires no admin privileges and modifies no system settings or registry keys.
    static InstallReport install(const InstallPaths& paths);

    // Cleanly removes all installed files, Start Menu shortcuts, Startup shortcut, and empty runtime directory.
    static InstallReport uninstall(const InstallPaths& paths);

    // Verifies all expected installed artifacts and .lnk shortcut targets exist.
    static bool verifyInstallation(const InstallPaths& paths, std::string* outReason = nullptr);

    // Verifies all installed artifacts, shortcuts, and empty directories have been completely removed.
    static bool verifyCleanUninstall(const InstallPaths& paths, std::string* outReason = nullptr);

    // Creates or reads a Windows Shell Link (.lnk) file via IShellLinkW / IPersistFile.
    static bool createShortcutLnk(
        const std::filesystem::path& lnkPath,
        const std::filesystem::path& targetPath,
        const std::wstring& arguments,
        const std::filesystem::path& workingDir,
        const std::wstring& description,
        const std::filesystem::path& iconPath = {});

    static bool readShortcutTarget(
        const std::filesystem::path& lnkPath,
        std::filesystem::path& outTargetPath,
        std::wstring* outArguments = nullptr);
};

} // namespace stagedeck::core
