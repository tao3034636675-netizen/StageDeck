#pragma once

#include "common/Utf8.h"
#include "window/WindowTracker.h"

#include <windows.h>
#include <shellscalingapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace stagedeck::verify {

inline constexpr int kExitPass = 0;
inline constexpr int kExitFail = 1;
inline constexpr int kExitBadArgs = 64;
inline constexpr int kExitRecoveryDirExists = 70;
inline constexpr int kExitStageDeckRunning = 71;
inline constexpr int kExitEnvError = 72;
inline constexpr int kExitEvidenceError = 73;
inline constexpr int kExitStaleExe = 74;
inline constexpr int kExitMyDockFinderRunning = 75;
inline constexpr int kExitWrongDesktop = 76;
inline constexpr int kExitDisplayMismatch = 77;

inline constexpr double kHardHangGraceMs = 5000.0;

struct CaseAbort {
    std::string why;
};

struct FreshnessTarget {
    std::filesystem::path exePath;
    std::vector<std::filesystem::path> inputs;
};

struct PreflightInfo {
    std::filesystem::path root;
    std::filesystem::path stageDeckExe;
    std::wstring desktopName;
    int screenW = 0;
    int screenH = 0;
    UINT dpiY = 0;
};

namespace detail {
inline UINT& savedConsoleCp() {
    static UINT cp = 0;
    return cp;
}

inline HANDLE& globalJobHandle() {
    static HANDLE job = nullptr;
    return job;
}
} // namespace detail

inline void restoreConsoleCp() noexcept {
    const UINT oldCp = detail::savedConsoleCp();
    if (oldCp != 0) {
        SetConsoleOutputCP(oldCp);
        detail::savedConsoleCp() = 0;
    }
}

class CpGuard {
public:
    CpGuard() noexcept {
        detail::savedConsoleCp() = GetConsoleOutputCP();
        SetConsoleOutputCP(CP_UTF8);
    }
    ~CpGuard() { restoreConsoleCp(); }
    CpGuard(const CpGuard&) = delete;
    CpGuard& operator=(const CpGuard&) = delete;
};

inline double nowMs() noexcept {
    static const double qpcFreqMs = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? (static_cast<double>(f.QuadPart) / 1000.0) : 1.0;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / qpcFreqMs;
}

inline std::wstring lowerW(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

inline std::wstring timestamp() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t buf[64]{};
    swprintf_s(buf, L"%04u%02u%02u-%02u%02u%02u",
        t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return buf;
}

inline std::filesystem::path selfPath() {
    std::wstring buf(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(len);
    return std::filesystem::path(buf);
}

inline std::filesystem::path projectRoot(const std::filesystem::path& exePath = selfPath()) {
    std::filesystem::path cur = exePath.parent_path();
    for (int i = 0; i < 6; ++i) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(cur / L"CMakeLists.txt", ec) &&
            std::filesystem::is_directory(cur / L"src", ec) &&
            std::filesystem::is_directory(cur / L"tests", ec) &&
            std::filesystem::is_directory(cur / L"docs", ec)) {
            return cur;
        }
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

inline std::filesystem::path stageDeckExeFromSelf(const std::filesystem::path& exePath = selfPath()) {
    return exePath.parent_path().parent_path() / L"src" / L"StageDeck.exe";
}

inline bool isTrackedSourceFile(const std::filesystem::path& p) {
    const std::wstring extLower = lowerW(p.extension().wstring());
    return extLower == L".cpp" || extLower == L".h";
}

inline std::vector<std::filesystem::path> defaultAppFreshnessInputs(const std::filesystem::path& root) {
    const auto src = root / L"src";
    return { src / L"common", src / L"core", src / L"window", src / L"visual", src / L"app" };
}

inline std::vector<std::filesystem::path> defaultWatchdogFreshnessInputs(const std::filesystem::path& root) {
    const auto src = root / L"src";
    return { src / L"common", src / L"window", src / L"watchdog" };
}

inline bool newestInput(
    const std::vector<std::filesystem::path>& inputs,
    std::filesystem::file_time_type& outNewest,
    std::filesystem::path& outNewestFile) {
    outNewest = std::filesystem::file_time_type::min();
    outNewestFile.clear();
    bool anyFound = false;

    const auto considerFile = [&](const std::filesystem::path& filePath) -> bool {
        std::error_code ec;
        const auto mtime = std::filesystem::last_write_time(filePath, ec);
        if (ec) return false;
        if (!anyFound || mtime > outNewest) {
            outNewest = mtime;
            outNewestFile = filePath;
            anyFound = true;
        }
        return true;
    };

    for (const auto& entry : inputs) {
        std::error_code ec;
        if (!std::filesystem::exists(entry, ec) || ec) {
            outNewestFile = entry;
            return false;
        }
        if (std::filesystem::is_directory(entry, ec)) {
            if (ec) {
                outNewestFile = entry;
                return false;
            }
            for (std::filesystem::recursive_directory_iterator it(entry, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code fileEc;
                if (it->is_regular_file(fileEc) && !fileEc && isTrackedSourceFile(it->path())) {
                    if (!considerFile(it->path())) {
                        outNewestFile = it->path();
                        return false;
                    }
                }
            }
            if (ec) {
                outNewestFile = entry;
                return false;
            }
        } else {
            if (!considerFile(entry)) {
                outNewestFile = entry;
                return false;
            }
        }
    }
    return anyFound;
}

inline bool exesUpToDate(const std::filesystem::path& root, const std::vector<FreshnessTarget>& targets) {
    bool ok = true;
    for (const auto& target : targets) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(target.exePath, ec) || ec) {
            std::printf("可执行文件不存在或无法读取，请先重新编译：%s\n",
                wideToUtf8(target.exePath.filename().wstring()).c_str());
            ok = false;
            continue;
        }
        const auto builtTime = std::filesystem::last_write_time(target.exePath, ec);
        if (ec) {
            std::printf("无法读取可执行文件时间戳：%s\n",
                wideToUtf8(target.exePath.filename().wstring()).c_str());
            ok = false;
            continue;
        }
        std::filesystem::file_time_type newestTime = std::filesystem::file_time_type::min();
        std::filesystem::path newestFile;
        if (!newestInput(target.inputs, newestTime, newestFile)) {
            std::printf("无法检查源码时间戳（缺失或不可读）：%s\n",
                wideToUtf8(newestFile.wstring()).c_str());
            ok = false;
            continue;
        }
        if (builtTime < newestTime) {
            std::error_code relEc;
            const auto rel = std::filesystem::relative(newestFile, root, relEc);
            const std::wstring newestShown = (!relEc && !rel.empty()) ? rel.wstring() : newestFile.wstring();
            std::printf("可执行文件旧于源码，请先重新编译：%s（最新改动：%s）\n",
                wideToUtf8(target.exePath.filename().wstring()).c_str(),
                wideToUtf8(newestShown).c_str());
            ok = false;
        }
    }
    return ok;
}

inline std::vector<std::wstring> runningStageDeckProcesses() {
    std::vector<std::wstring> found;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return found;
    const DWORD selfPid = GetCurrentProcessId();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == selfPid) continue;
        if (lowerW(pe.szExeFile).rfind(L"stagedeck", 0) == 0) {
            found.push_back(std::wstring(pe.szExeFile) + L" (pid " + std::to_wstring(pe.th32ProcessID) + L")");
        }
    }
    CloseHandle(snap);
    return found;
}

inline std::vector<std::wstring> runningMyDockFinderProcesses() {
    std::vector<std::wstring> found;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return found;
    const DWORD selfPid = GetCurrentProcessId();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == selfPid) continue;
        const std::wstring exeLower = lowerW(pe.szExeFile);
        bool match = (exeLower.find(L"mydockfinder") != std::wstring::npos) ||
                     (exeLower == L"dock_64.exe") ||
                     (exeLower == L"dock.exe") ||
                     (exeLower == L"myfinder.exe");
        if (!match) {
            HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (proc) {
                std::wstring fullPath(1024, L'\0');
                DWORD cap = static_cast<DWORD>(fullPath.size());
                if (QueryFullProcessImageNameW(proc, 0, fullPath.data(), &cap)) {
                    fullPath.resize(cap);
                    if (lowerW(fullPath).find(L"mydockfinder") != std::wstring::npos) {
                        match = true;
                    }
                }
                CloseHandle(proc);
            }
        }
        if (match) {
            found.push_back(std::wstring(pe.szExeFile) + L" (pid " + std::to_wstring(pe.th32ProcessID) + L")");
        }
    }
    CloseHandle(snap);
    return found;
}

inline int runPreflight(
    const std::vector<FreshnessTarget>& targets,
    PreflightInfo& outInfo) {
    outInfo = PreflightInfo{};
    const std::filesystem::path self = selfPath();
    outInfo.root = projectRoot(self);
    if (outInfo.root.empty()) {
        std::printf("ENV_ERROR: 找不到 StageDeck 工程根目录。\n");
        return kExitEvidenceError;
    }

    outInfo.stageDeckExe = stageDeckExeFromSelf(self);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(outInfo.stageDeckExe, ec) || ec) {
        std::printf("ENV_ERROR: 找不到 StageDeck.exe：%s\n",
            wideToUtf8(outInfo.stageDeckExe.wstring()).c_str());
        return kExitEnvError;
    }

    if (!exesUpToDate(outInfo.root, targets)) {
        return kExitStaleExe;
    }

    const auto stageDeckProcs = runningStageDeckProcesses();
    if (!stageDeckProcs.empty()) {
        std::printf("ENV_ERROR: 检测到 StageDeck 进程仍在运行，测试未运行：\n");
        for (const auto& p : stageDeckProcs) {
            std::printf("  %s\n", wideToUtf8(p).c_str());
        }
        return kExitStageDeckRunning;
    }

    const auto dockProcs = runningMyDockFinderProcesses();
    if (!dockProcs.empty()) {
        std::printf("ENV_ERROR: 检测到 MyDockFinder 进程正在运行，测试未运行：\n");
        for (const auto& p : dockProcs) {
            std::printf("  %s\n", wideToUtf8(p).c_str());
        }
        return kExitMyDockFinderRunning;
    }

    wchar_t localAppData[MAX_PATH * 4]{};
    const DWORD nEnv = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, static_cast<DWORD>(std::size(localAppData)));
    if (nEnv == 0 || nEnv >= std::size(localAppData)) {
        std::printf("ENV_ERROR: 无法读取 LOCALAPPDATA 环境变量。\n");
        return kExitRecoveryDirExists;
    }
    const std::filesystem::path recoveryDir = std::filesystem::path(localAppData) / L"StageDeck";
    if (std::filesystem::exists(recoveryDir, ec) || ec) {
        std::error_code emptyEc;
        if (!ec && std::filesystem::is_directory(recoveryDir, emptyEc) && !emptyEc &&
            std::filesystem::is_empty(recoveryDir, emptyEc) && !emptyEc) {
            std::filesystem::remove(recoveryDir, emptyEc);
        } else {
            std::printf("ENV_ERROR: 检测到 %%LOCALAPPDATA%%\\StageDeck 已存在（请先清理或恢复）：%s\n",
                wideToUtf8(recoveryDir.wstring()).c_str());
            return kExitRecoveryDirExists;
        }
    }

    if (stagedeck::win::WindowTracker::isProcessElevated(GetCurrentProcessId())) {
        std::printf("ENV_ERROR: 当前进程处于管理员权限，请改用普通权限运行测试。\n");
        return kExitEnvError;
    }

    wchar_t deskName[128]{};
    DWORD need = 0;
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, deskName, sizeof(deskName), &need)) {
        std::printf("ENV_ERROR: 无法获取当前线程桌面名称。\n");
        return kExitWrongDesktop;
    }
    outInfo.desktopName = deskName;
    if (outInfo.desktopName != L"Default") {
        std::printf("ENV_ERROR: 需要在 Default 桌面运行，当前桌面为：%s\n",
            wideToUtf8(outInfo.desktopName).c_str());
        return kExitWrongDesktop;
    }

    const HMONITOR primary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(primary, &mi)) {
        std::printf("ENV_ERROR: 无法读取主显示器信息。\n");
        return kExitDisplayMismatch;
    }
    outInfo.screenW = mi.rcMonitor.right - mi.rcMonitor.left;
    outInfo.screenH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    UINT dpiX = 96;
    UINT dpiY = 96;
    if (FAILED(GetDpiForMonitor(primary, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
        dpiY = GetDpiForSystem();
    }
    outInfo.dpiY = dpiY;
    if (outInfo.screenW != 3840 || outInfo.screenH != 2160 || outInfo.dpiY != 144) {
        std::printf("ENV_MISMATCH: 需要 Default 桌面 3840x2160 / 150%% (DPI 144)，实际为 desktop=%s %dx%d DPI=%u\n",
            wideToUtf8(outInfo.desktopName).c_str(), outInfo.screenW, outInfo.screenH, outInfo.dpiY);
        return kExitDisplayMismatch;
    }

    return kExitPass;
}

inline bool archiveExistingEvidence(
    const std::filesystem::path& dir,
    const std::vector<std::wstring>& filenames,
    const std::wstring& ts,
    std::vector<std::pair<std::wstring, std::wstring>>& outArchived) {
    outArchived.clear();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        std::printf("EVIDENCE_ERROR: 无法创建证据目录 %s: %s\n",
            wideToUtf8(dir.wstring()).c_str(), ec.message().c_str());
        return false;
    }

    for (const auto& name : filenames) {
        const std::filesystem::path src = dir / name;
        const bool exists = std::filesystem::exists(src, ec);
        if (ec) {
            std::printf("EVIDENCE_ERROR: 检查旧证据失败 %s: %s\n",
                wideToUtf8(src.wstring()).c_str(), ec.message().c_str());
            return false;
        }
        if (!exists) continue;

        const std::wstring stem = src.stem().wstring();
        const std::wstring ext = src.extension().wstring();
        std::filesystem::path dst = dir / (stem + L"." + ts + ext);
        for (int suffix = 1; suffix < 1000; ++suffix) {
            const bool dstExists = std::filesystem::exists(dst, ec);
            if (ec) {
                std::printf("EVIDENCE_ERROR: 检查归档目标失败 %s: %s\n",
                    wideToUtf8(dst.wstring()).c_str(), ec.message().c_str());
                return false;
            }
            if (!dstExists) break;
            dst = dir / (stem + L"." + ts + L"-" + std::to_wstring(suffix) + ext);
        }
        if (std::filesystem::exists(dst, ec) || ec) {
            std::printf("EVIDENCE_ERROR: 无法分配不冲突的归档文件名 %s\n",
                wideToUtf8(dst.wstring()).c_str());
            return false;
        }

        std::filesystem::rename(src, dst, ec);
        if (ec || std::filesystem::exists(src, ec)) {
            std::printf("EVIDENCE_ERROR: 归档旧证据失败 %s -> %s: %s\n",
                wideToUtf8(name).c_str(), wideToUtf8(dst.filename().wstring()).c_str(), ec.message().c_str());
            return false;
        }
        outArchived.emplace_back(name, dst.filename().wstring());
    }
    return true;
}

class HarnessRuntime {
public:
    HarnessRuntime() = default;
    ~HarnessRuntime() { stopMonitor(); }
    HarnessRuntime(const HarnessRuntime&) = delete;
    HarnessRuntime& operator=(const HarnessRuntime&) = delete;

    bool initJob() {
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (!job) {
            std::printf("ENV_ERROR: CreateJobObjectW failed err=%lu\n", GetLastError());
            return false;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli)) ||
            !AssignProcessToJobObject(job, GetCurrentProcess())) {
            std::printf("ENV_ERROR: Job Object setup failed err=%lu\n", GetLastError());
            CloseHandle(job);
            return false;
        }
        detail::globalJobHandle() = job;
        SetConsoleCtrlHandler(&HarnessRuntime::ctrlHandler, TRUE);
        return true;
    }

    void startMonitor(std::function<void(const std::string&)> logFn) {
        stopMonitor();
        logFn_ = std::move(logFn);
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        monitorThread_ = std::thread([this]() { monitorLoop(); });
    }

    void stopMonitor() {
        if (stopEvent_) SetEvent(stopEvent_);
        if (monitorThread_.joinable()) monitorThread_.join();
        if (stopEvent_) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
    }

    void setCaseDeadline(const std::string& caseId, double limitSec) {
        {
            std::lock_guard<std::mutex> lk(caseMutex_);
            activeCaseId_ = caseId;
        }
        deadlineMs_.store(limitSec > 0.0 ? (nowMs() + limitSec * 1000.0) : 0.0);
    }

    void clearCaseDeadline() noexcept {
        deadlineMs_.store(0.0);
        std::lock_guard<std::mutex> lk(caseMutex_);
        activeCaseId_.clear();
    }

    void checkDeadline() const {
        const double d = deadlineMs_.load();
        if (d > 0.0 && nowMs() > d) {
            throw CaseAbort{ "用例超时" };
        }
    }

private:
    static BOOL WINAPI ctrlHandler(DWORD) {
        restoreConsoleCp();
        if (detail::globalJobHandle()) {
            TerminateJobObject(detail::globalJobHandle(), 1);
        }
        return FALSE;
    }

    void monitorLoop() {
        for (;;) {
            if (stopEvent_ && WaitForSingleObject(stopEvent_, 100) == WAIT_OBJECT_0) {
                return;
            }
            const double d = deadlineMs_.load();
            if (d > 0.0 && nowMs() > d + kHardHangGraceMs) {
                std::string cid;
                {
                    std::lock_guard<std::mutex> lk(caseMutex_);
                    cid = activeCaseId_.empty() ? "?" : activeCaseId_;
                }
                if (logFn_) {
                    logFn_("[FAIL] 用例 " + cid + " 卡死且超过硬上限，终止测试程序");
                }
                restoreConsoleCp();
                if (detail::globalJobHandle()) {
                    TerminateJobObject(detail::globalJobHandle(), 1);
                }
                TerminateProcess(GetCurrentProcess(), 1);
                return;
            }
        }
    }

    std::function<void(const std::string&)> logFn_;
    HANDLE stopEvent_ = nullptr;
    std::thread monitorThread_;
    std::atomic<double> deadlineMs_{ 0.0 };
    std::mutex caseMutex_;
    std::string activeCaseId_;
};

class ScopedChildProcess {
public:
    ScopedChildProcess() = default;
    ~ScopedChildProcess() { terminateAndClose(); }
    ScopedChildProcess(const ScopedChildProcess&) = delete;
    ScopedChildProcess& operator=(const ScopedChildProcess&) = delete;

    bool spawn(std::wstring cmdline, DWORD creationFlags = CREATE_NO_WINDOW) {
        terminateAndClose();
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                creationFlags, nullptr, nullptr, &si, &pi_)) {
            pi_ = PROCESS_INFORMATION{};
            return false;
        }
        return true;
    }

    HANDLE processHandle() const noexcept { return pi_.hProcess; }

    void terminateAndClose() noexcept {
        if (pi_.hProcess) {
            if (WaitForSingleObject(pi_.hProcess, 0) == WAIT_TIMEOUT) {
                TerminateProcess(pi_.hProcess, 1);
                WaitForSingleObject(pi_.hProcess, 2000);
            }
            CloseHandle(pi_.hProcess);
            pi_.hProcess = nullptr;
        }
        if (pi_.hThread) {
            CloseHandle(pi_.hThread);
            pi_.hThread = nullptr;
        }
        pi_.dwProcessId = 0;
        pi_.dwThreadId = 0;
    }

private:
    PROCESS_INFORMATION pi_{};
};

enum class WaitProcessResult {
    Exited = 0,
    ChildTimeout,
    WaitError,
};

inline WaitProcessResult waitProcessWithDeadline(
    HANDLE hProc,
    double childTimeoutMs,
    const HarnessRuntime& runtime,
    DWORD& outExitCode) {
    outExitCode = 999;
    if (!hProc) return WaitProcessResult::WaitError;
    const double childEnd = nowMs() + childTimeoutMs;
    for (;;) {
        runtime.checkDeadline();
        const double left = childEnd - nowMs();
        const DWORD slice = (left <= 0.0) ? 0u : static_cast<DWORD>(std::min(left, 100.0));
        const DWORD rc = WaitForSingleObject(hProc, slice);
        if (rc == WAIT_OBJECT_0) {
            GetExitCodeProcess(hProc, &outExitCode);
            return WaitProcessResult::Exited;
        }
        if (rc == WAIT_FAILED) {
            return WaitProcessResult::WaitError;
        }
        if (nowMs() >= childEnd) {
            return WaitProcessResult::ChildTimeout;
        }
    }
}

} // namespace stagedeck::verify
