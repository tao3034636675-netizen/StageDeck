#include "core/InstallerService.h"

#include "common/Utf8.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <system_error>

namespace stagedeck::core {
namespace {

namespace fs = std::filesystem;

std::wstring envPath(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return {};
    return std::wstring(buf, n);
}

std::wstring normLowerPath(const fs::path& p) {
    if (p.empty()) return {};
    std::error_code ec;
    fs::path abs = fs::weakly_canonical(p, ec);
    if (ec || abs.empty()) {
        abs = fs::absolute(p, ec);
    }
    std::wstring s = abs.lexically_normal().wstring();
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

bool pathStartsWith(const std::wstring& pathLower, const std::wstring& prefixLower) {
    if (pathLower.empty() || prefixLower.empty()) return false;
    if (pathLower == prefixLower) return true;
    if (pathLower.size() <= prefixLower.size()) return false;
    return pathLower.rfind(prefixLower + L"\\", 0) == 0;
}

struct ComInitGuard {
    HRESULT hr = E_FAIL;
    ComInitGuard() noexcept {
        hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    }
    ~ComInitGuard() {
        if (hr == S_OK || hr == S_FALSE) {
            CoUninitialize();
        }
    }
};

bool writeUtf8File(const fs::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return out.good();
}

} // namespace

InstallPaths InstallerService::defaultUserPaths(
    const fs::path& sourceBinDir,
    const fs::path& projectRootDir,
    bool enableAutoStart) {
    InstallPaths out{};
    out.sourceBinDir = sourceBinDir;
    out.projectRootDir = projectRootDir;
    const fs::path localAppData(envPath(L"LOCALAPPDATA"));
    const fs::path appData(envPath(L"APPDATA"));
    if (!localAppData.empty()) {
        out.installDir = localAppData / L"Programs" / L"StageDeck";
        out.appDataDir = localAppData / L"StageDeck";
    }
    if (!appData.empty()) {
        out.startMenuDir = appData / L"Microsoft" / L"Windows" / L"Start Menu" / L"Programs" / L"StageDeck";
        out.startupDir = appData / L"Microsoft" / L"Windows" / L"Start Menu" / L"Programs" / L"Startup";
    }
    out.enableAutoStart = enableAutoStart;
    out.testModeForbidRealShellPaths = false;
    return out;
}

bool InstallerService::isRealUserShellPath(const fs::path& p) {
    const std::wstring target = normLowerPath(p);
    if (target.empty()) return false;

    const fs::path localAppData(envPath(L"LOCALAPPDATA"));
    const fs::path appData(envPath(L"APPDATA"));
    if (!localAppData.empty()) {
        const std::wstring realPrograms = normLowerPath(localAppData / L"Programs");
        const std::wstring realStageDeckData = normLowerPath(localAppData / L"StageDeck");
        if (pathStartsWith(target, realPrograms) || pathStartsWith(target, realStageDeckData)) {
            return true;
        }
    }
    if (!appData.empty()) {
        const std::wstring realStartMenu = normLowerPath(appData / L"Microsoft" / L"Windows" / L"Start Menu");
        if (pathStartsWith(target, realStartMenu)) {
            return true;
        }
    }
    return false;
}

bool InstallerService::createShortcutLnk(
    const fs::path& lnkPath,
    const fs::path& targetPath,
    const std::wstring& arguments,
    const fs::path& workingDir,
    const std::wstring& description,
    const fs::path& iconPath) {
    std::error_code ec;
    if (!lnkPath.parent_path().empty()) {
        fs::create_directories(lnkPath.parent_path(), ec);
        if (ec) return false;
    }

    ComInitGuard com;
    IShellLinkW* psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
        IID_IShellLinkW, reinterpret_cast<void**>(&psl));
    if (FAILED(hr) || !psl) return false;

    psl->SetPath(targetPath.c_str());
    if (!arguments.empty()) psl->SetArguments(arguments.c_str());
    if (!workingDir.empty()) psl->SetWorkingDirectory(workingDir.c_str());
    if (!description.empty()) psl->SetDescription(description.c_str());
    if (!iconPath.empty()) psl->SetIconLocation(iconPath.c_str(), 0);

    IPersistFile* ppf = nullptr;
    hr = psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf));
    bool saved = false;
    if (SUCCEEDED(hr) && ppf) {
        saved = SUCCEEDED(ppf->Save(lnkPath.c_str(), TRUE));
        ppf->Release();
    }
    psl->Release();
    return saved;
}

bool InstallerService::readShortcutTarget(
    const fs::path& lnkPath,
    fs::path& outTargetPath,
    std::wstring* outArguments) {
    outTargetPath.clear();
    if (outArguments) outArguments->clear();
    std::error_code ec;
    if (!fs::is_regular_file(lnkPath, ec) || ec) return false;

    ComInitGuard com;
    IShellLinkW* psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
        IID_IShellLinkW, reinterpret_cast<void**>(&psl));
    if (FAILED(hr) || !psl) return false;

    IPersistFile* ppf = nullptr;
    hr = psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf));
    bool ok = false;
    if (SUCCEEDED(hr) && ppf) {
        if (SUCCEEDED(ppf->Load(lnkPath.c_str(), STGM_READ))) {
            wchar_t targetBuf[MAX_PATH * 4]{};
            if (SUCCEEDED(psl->GetPath(targetBuf, static_cast<int>(std::size(targetBuf)), nullptr, SLGP_RAWPATH))) {
                outTargetPath = targetBuf;
                ok = !outTargetPath.empty();
            }
            if (outArguments) {
                wchar_t argBuf[MAX_PATH * 4]{};
                if (SUCCEEDED(psl->GetArguments(argBuf, static_cast<int>(std::size(argBuf))))) {
                    *outArguments = argBuf;
                }
            }
        }
        ppf->Release();
    }
    psl->Release();
    return ok;
}

InstallReport InstallerService::install(const InstallPaths& paths) {
    InstallReport rep{};
    if (paths.installDir.empty() || paths.startMenuDir.empty() || paths.startupDir.empty()) {
        rep.error = "install/startMenu/startup directory path is empty";
        return rep;
    }
    if (paths.testModeForbidRealShellPaths) {
        if (isRealUserShellPath(paths.installDir) ||
            isRealUserShellPath(paths.startMenuDir) ||
            isRealUserShellPath(paths.startupDir) ||
            (!paths.appDataDir.empty() && isRealUserShellPath(paths.appDataDir))) {
            rep.error = "SAFETY_ABORT: test mode forbade writing to real user Start Menu / Startup / Programs directory";
            return rep;
        }
    }

    const fs::path srcMain = paths.sourceBinDir / L"StageDeck.exe";
    const fs::path srcWd = paths.sourceBinDir / L"StageDeckWatchdog.exe";
    std::error_code ec;
    if (!fs::is_regular_file(srcMain, ec) || !fs::is_regular_file(srcWd, ec)) {
        rep.error = "source StageDeck.exe or StageDeckWatchdog.exe not found";
        return rep;
    }

    fs::create_directories(paths.installDir, ec);
    if (ec) {
        rep.error = "failed to create installDir: " + ec.message();
        return rep;
    }
    fs::create_directories(paths.startMenuDir, ec);
    if (ec) {
        rep.error = "failed to create startMenuDir: " + ec.message();
        return rep;
    }
    fs::create_directories(paths.startupDir, ec);
    if (ec) {
        rep.error = "failed to create startupDir: " + ec.message();
        return rep;
    }

    const fs::path dstMain = paths.installDir / L"StageDeck.exe";
    const fs::path dstWd = paths.installDir / L"StageDeckWatchdog.exe";
    fs::copy_file(srcMain, dstMain, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        rep.error = "failed to copy StageDeck.exe: " + ec.message();
        return rep;
    }
    rep.createdFiles.push_back(dstMain);

    fs::copy_file(srcWd, dstWd, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        rep.error = "failed to copy StageDeckWatchdog.exe: " + ec.message();
        return rep;
    }
    rep.createdFiles.push_back(dstWd);

    // Default app list file 要接管的程序.txt (keep user customization if already present)
    const fs::path dstAppList = paths.installDir / L"要接管的程序.txt";
    if (!fs::exists(dstAppList, ec)) {
        const fs::path srcAppList = paths.projectRootDir / L"要接管的程序.txt";
        if (!paths.projectRootDir.empty() && fs::is_regular_file(srcAppList, ec)) {
            fs::copy_file(srcAppList, dstAppList, fs::copy_options::overwrite_existing, ec);
        } else {
            writeUtf8File(dstAppList,
                "# 每行写一个要接管的程序名（不带 .exe 也可以），# 开头是注释\r\n"
                "notepad.exe\r\n");
        }
    }
    rep.createdFiles.push_back(dstAppList);

    // Installed launcher script 启动StageDeck.bat (supports '*' wildcard dynamic --allow-proc & excludes system hosts)
    const fs::path dstLauncher = paths.installDir / L"启动StageDeck.bat";
    const std::string launcherContent =
        "@echo off\r\n"
        "chcp 65001 >nul\r\n"
        "set \"SD_DIR=%~dp0\"\r\n"
        "powershell -NoProfile -ExecutionPolicy Bypass -Command ^\r\n"
        "  \"$dir = $env:SD_DIR.TrimEnd('\\'); \" ^\r\n"
        "  \"$exe = Join-Path $dir 'StageDeck.exe'; \" ^\r\n"
        "  \"$cfg = Join-Path $dir '要接管的程序.txt'; \" ^\r\n"
        "  \"$never = @('stagedeck','stagedeckwatchdog','stagedecktest','powershell','cmd','conhost','applicationframehost','searchhost','searchapp','startmenuexperiencehost','shellexperiencehost','textinputhost','lockapp','ctfmon','tabtip','sihost','dwm'); \" ^\r\n"
        "  \"$names = Get-Content $cfg -Encoding UTF8 | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') } | ForEach-Object { ($_ -replace '\\.exe$','').ToLower() }; \" ^\r\n"
        "  \"$all = $names -contains '*'; $allow = if ($all) { @('*') } else { @($names | Where-Object { $_ -ne '*' -and $_ -notin $never }) }; \" ^\r\n"
        "  \"if ($allow.Count -eq 0) { exit 0 }; \" ^\r\n"
        "  \"$args2 = @('--strip','--enable-hide') + ($allow | ForEach-Object { '--allow-proc', $_ }); \" ^\r\n"
        "  \"Start-Process $exe -ArgumentList $args2 -WorkingDirectory $dir\"\r\n";
    if (!writeUtf8File(dstLauncher, launcherContent)) {
        rep.error = "failed to write 启动StageDeck.bat";
        return rep;
    }
    rep.createdFiles.push_back(dstLauncher);

    // Installed uninstaller script 卸载StageDeck.bat (rescues hidden windows BEFORE stopping StageDeck)
    const fs::path dstUninstallBat = paths.installDir / L"卸载StageDeck.bat";
    const std::string uninstallBatContent =
        "@echo off\r\n"
        "chcp 65001 >nul\r\n"
        "set \"SD_DIR=%~dp0\"\r\n"
        "powershell -NoProfile -ExecutionPolicy Bypass -Command ^\r\n"
        "  \"$instDir = $env:SD_DIR.TrimEnd('\\'); \" ^\r\n"
        "  \"$exe = Join-Path $instDir 'StageDeck.exe'; \" ^\r\n"
        "  \"if (Test-Path $exe) { $p = Start-Process $exe -ArgumentList '--rescue' -Wait -PassThru -WindowStyle Hidden; if ($p.ExitCode -eq 21) { Write-Host '仍有窗口尚未恢复，已中止卸载以避免窗口丢失。'; Read-Host '按回车退出'; exit 1 } }; \" ^\r\n"
        "  \"Get-Process -Name 'StageDeck' -ErrorAction SilentlyContinue | ForEach-Object { $_.CloseMainWindow() | Out-Null }; \" ^\r\n"
        "  \"Start-Sleep -Milliseconds 600; \" ^\r\n"
        "  \"Get-Process -Name 'StageDeck*' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue; \" ^\r\n"
        "  \"Start-Sleep -Milliseconds 300; \" ^\r\n"
        "  \"Remove-Item (Join-Path $env:APPDATA 'Microsoft\\Windows\\Start Menu\\Programs\\Startup\\StageDeck.lnk') -Force -ErrorAction SilentlyContinue; \" ^\r\n"
        "  \"Remove-Item (Join-Path $env:APPDATA 'Microsoft\\Windows\\Start Menu\\Programs\\StageDeck') -Recurse -Force -ErrorAction SilentlyContinue; \" ^\r\n"
        "  \"$dataDir = Join-Path $env:LOCALAPPDATA 'StageDeck'; \" ^\r\n"
        "  \"if ((Test-Path $dataDir) -and @(Get-ChildItem $dataDir -Force -ErrorAction SilentlyContinue).Count -eq 0) { Remove-Item $dataDir -Force -ErrorAction SilentlyContinue }; \" ^\r\n"
        "  \"Start-Process cmd.exe -ArgumentList ('/c ping 127.0.0.1 -n 2 >nul & rmdir /s /q \"' + $instDir + '\"') -WindowStyle Hidden\"\r\n";
    if (!writeUtf8File(dstUninstallBat, uninstallBatContent)) {
        rep.error = "failed to write 卸载StageDeck.bat";
        return rep;
    }
    rep.createdFiles.push_back(dstUninstallBat);

    // Start Menu shortcuts
    const fs::path startMenuLnk = paths.startMenuDir / L"StageDeck.lnk";
    if (!createShortcutLnk(startMenuLnk, dstLauncher, L"", paths.installDir, L"启动 StageDeck 台前调度", dstMain)) {
        rep.error = "failed to create Start Menu StageDeck.lnk";
        return rep;
    }
    rep.createdFiles.push_back(startMenuLnk);

    const fs::path startMenuUninstallLnk = paths.startMenuDir / L"卸载 StageDeck.lnk";
    if (!createShortcutLnk(startMenuUninstallLnk, dstUninstallBat, L"", paths.installDir, L"卸载 StageDeck", dstMain)) {
        rep.error = "failed to create Start Menu uninstall shortcut";
        return rep;
    }
    rep.createdFiles.push_back(startMenuUninstallLnk);

    // Optional Auto-Start on login shortcut in Startup folder
    const fs::path startupLnk = paths.startupDir / L"StageDeck.lnk";
    if (paths.enableAutoStart) {
        if (!createShortcutLnk(startupLnk, dstLauncher, L"", paths.installDir, L"StageDeck 开机自启", dstMain)) {
            rep.error = "failed to create Startup StageDeck.lnk";
            return rep;
        }
        rep.createdFiles.push_back(startupLnk);
    } else if (fs::exists(startupLnk, ec)) {
        fs::remove(startupLnk, ec);
    }

    // Manifest file
    const fs::path manifestPath = paths.installDir / L"install_manifest.txt";
    std::string manifestText = "StageDeck User-Mode Installation Manifest\r\n";
    for (const auto& f : rep.createdFiles) {
        manifestText += wideToUtf8(f.wstring()) + "\r\n";
    }
    writeUtf8File(manifestPath, manifestText);
    rep.createdFiles.push_back(manifestPath);

    rep.ok = true;
    return rep;
}

InstallReport InstallerService::uninstall(const InstallPaths& paths) {
    InstallReport rep{};
    if (paths.testModeForbidRealShellPaths) {
        if (isRealUserShellPath(paths.installDir) ||
            isRealUserShellPath(paths.startMenuDir) ||
            isRealUserShellPath(paths.startupDir) ||
            (!paths.appDataDir.empty() && isRealUserShellPath(paths.appDataDir))) {
            rep.error = "SAFETY_ABORT: test mode forbade modifying real user Start Menu / Startup / Programs directory";
            return rep;
        }
    }

    std::error_code ec;
    if (!paths.startupDir.empty()) {
        const fs::path startupLnk = paths.startupDir / L"StageDeck.lnk";
        if (fs::exists(startupLnk, ec)) {
            fs::remove(startupLnk, ec);
        }
    }

    if (!paths.startMenuDir.empty() && fs::exists(paths.startMenuDir, ec)) {
        fs::remove(paths.startMenuDir / L"StageDeck.lnk", ec);
        fs::remove(paths.startMenuDir / L"卸载 StageDeck.lnk", ec);
        if (fs::is_directory(paths.startMenuDir, ec) && fs::is_empty(paths.startMenuDir, ec)) {
            fs::remove(paths.startMenuDir, ec);
        }
    }

    if (!paths.installDir.empty() && fs::exists(paths.installDir, ec)) {
        static constexpr const wchar_t* kKnownFiles[] = {
            L"StageDeck.exe",
            L"StageDeckWatchdog.exe",
            L"启动StageDeck.bat",
            L"卸载StageDeck.bat",
            L"要接管的程序.txt",
            L"install_manifest.txt",
        };
        for (const wchar_t* name : kKnownFiles) {
            fs::remove(paths.installDir / name, ec);
        }
        if (fs::is_directory(paths.installDir, ec) && fs::is_empty(paths.installDir, ec)) {
            fs::remove(paths.installDir, ec);
        }
    }

    // Clean up %LOCALAPPDATA%\StageDeck if it exists and is empty (never delete active recovery journals!)
    if (!paths.appDataDir.empty() && fs::is_directory(paths.appDataDir, ec) && !ec) {
        if (fs::is_empty(paths.appDataDir, ec) && !ec) {
            fs::remove(paths.appDataDir, ec);
        }
    }

    rep.ok = true;
    return rep;
}

bool InstallerService::verifyInstallation(const InstallPaths& paths, std::string* outReason) {
    const auto fail = [&](const char* msg) {
        if (outReason) *outReason = msg;
        return false;
    };
    std::error_code ec;
    if (!fs::is_regular_file(paths.installDir / L"StageDeck.exe", ec)) return fail("StageDeck.exe missing");
    if (!fs::is_regular_file(paths.installDir / L"StageDeckWatchdog.exe", ec)) return fail("StageDeckWatchdog.exe missing");
    if (!fs::is_regular_file(paths.installDir / L"启动StageDeck.bat", ec)) return fail("启动StageDeck.bat missing");
    if (!fs::is_regular_file(paths.installDir / L"卸载StageDeck.bat", ec)) return fail("卸载StageDeck.bat missing");
    if (!fs::is_regular_file(paths.installDir / L"要接管的程序.txt", ec)) return fail("要接管的程序.txt missing");
    if (!fs::is_regular_file(paths.installDir / L"install_manifest.txt", ec)) return fail("install_manifest.txt missing");

    const fs::path startLnk = paths.startMenuDir / L"StageDeck.lnk";
    fs::path lnkTarget;
    if (!readShortcutTarget(startLnk, lnkTarget)) return fail("Start Menu StageDeck.lnk missing or unreadable");
    if (normLowerPath(lnkTarget) != normLowerPath(paths.installDir / L"启动StageDeck.bat")) {
        return fail("Start Menu StageDeck.lnk target mismatch");
    }

    const fs::path startupLnk = paths.startupDir / L"StageDeck.lnk";
    if (paths.enableAutoStart) {
        fs::path startupTarget;
        if (!readShortcutTarget(startupLnk, startupTarget)) return fail("Startup StageDeck.lnk missing or unreadable");
        if (normLowerPath(startupTarget) != normLowerPath(paths.installDir / L"启动StageDeck.bat")) {
            return fail("Startup StageDeck.lnk target mismatch");
        }
    } else {
        if (fs::exists(startupLnk, ec)) return fail("Startup StageDeck.lnk exists when enableAutoStart=false");
    }
    if (outReason) *outReason = "ok";
    return true;
}

bool InstallerService::verifyCleanUninstall(const InstallPaths& paths, std::string* outReason) {
    const auto fail = [&](const char* msg) {
        if (outReason) *outReason = msg;
        return false;
    };
    std::error_code ec;
    if (fs::exists(paths.installDir, ec)) return fail("installDir still exists after uninstall");
    if (fs::exists(paths.startMenuDir, ec)) return fail("startMenuDir still exists after uninstall");
    if (fs::exists(paths.startupDir / L"StageDeck.lnk", ec)) return fail("Startup StageDeck.lnk still exists after uninstall");
    if (!paths.appDataDir.empty() && fs::exists(paths.appDataDir, ec)) {
        return fail("empty appDataDir still exists after uninstall");
    }
    if (outReason) *outReason = "clean";
    return true;
}

} // namespace stagedeck::core
