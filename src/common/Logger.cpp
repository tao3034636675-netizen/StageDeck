#include "common/Logger.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>

namespace stagedeck {

namespace {

const char* levelTag(LogLevel lv) noexcept {
    switch (lv) {
    case LogLevel::Debug: return "DBG";
    case LogLevel::Info:  return "INF";
    case LogLevel::Warn:  return "WRN";
    case LogLevel::Error: return "ERR";
    }
    return "UNK";
}

bool hasUsableStdout() noexcept {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    const DWORD t = GetFileType(h);
    return t == FILE_TYPE_CHAR || t == FILE_TYPE_DISK || t == FILE_TYPE_PIPE;
}

} // namespace

Logger::Logger() : pid_(static_cast<unsigned long>(GetCurrentProcessId())) {}

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

Logger::~Logger() {
    shutdown();
}

void Logger::init(const std::wstring& logFilePath, bool echoConsole, LogLevel minLevel) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (file_) {
        fflush(file_);
        fclose(file_);
        file_ = nullptr;
    }
    echoConsole_.store(echoConsole && hasUsableStdout(), std::memory_order_relaxed);
    minLevel_.store(minLevel, std::memory_order_relaxed);

    if (!logFilePath.empty()) {
        std::error_code ec;
        std::filesystem::path p(logFilePath);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path(), ec);
        }
        FILE* f = nullptr;
        if (_wfopen_s(&f, logFilePath.c_str(), L"ab") == 0 && f) {
            file_ = f;
        }
    }
    hasFile_.store(file_ != nullptr, std::memory_order_relaxed);
}

void Logger::shutdown() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (file_) {
        fflush(file_);
        fclose(file_);
        file_ = nullptr;
    }
    hasFile_.store(false, std::memory_order_relaxed);
}

void Logger::setMinLevel(LogLevel level) {
    minLevel_.store(level, std::memory_order_relaxed);
}

void Logger::setEchoConsole(bool echo) {
    echoConsole_.store(echo, std::memory_order_relaxed);
}

void Logger::log(LogLevel level, const char* module, const char* fmt, ...) {
    if (static_cast<int>(level) < static_cast<int>(minLevel_.load(std::memory_order_relaxed))) return;
    if (!echoConsole_.load(std::memory_order_relaxed) && !hasFile_.load(std::memory_order_relaxed)) return;

    SYSTEMTIME tm{};
    GetLocalTime(&tm);

    char msgBuf[1536]{};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf_s(msgBuf, sizeof(msgBuf), _TRUNCATE, fmt, ap);
    va_end(ap);

    char line[1792]{};
    const int n = snprintf(
        line, sizeof(line),
        "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s][pid:%lu][%s] %s\n",
        tm.wYear, tm.wMonth, tm.wDay,
        tm.wHour, tm.wMinute, tm.wSecond, tm.wMilliseconds,
        levelTag(level),
        pid_,
        module ? module : "core",
        msgBuf);
    if (n <= 0) return;
    const size_t writeLen = std::min<size_t>(static_cast<size_t>(n), sizeof(line) - 1);

    std::lock_guard<std::mutex> lock(mtx_);
    if (static_cast<int>(level) < static_cast<int>(minLevel_.load(std::memory_order_relaxed))) return;
    if (echoConsole_.load(std::memory_order_relaxed)) {
        fwrite(line, 1, writeLen, stdout);
        fflush(stdout);
    }
    if (file_) {
        fwrite(line, 1, writeLen, file_);
        fflush(file_);
    }
}

} // namespace stagedeck
