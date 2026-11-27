#pragma once

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

namespace stagedeck {

enum class LogLevel {
    Debug = 0,
    Info,
    Warn,
    Error,
};

class Logger {
public:
    static Logger& instance();

    void init(const std::wstring& logFilePath, bool echoConsole = true, LogLevel minLevel = LogLevel::Info);
    void shutdown();

    void setMinLevel(LogLevel level);
    void setEchoConsole(bool echo);

    void log(LogLevel level, const char* module, const char* fmt, ...);

private:
    Logger();
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    std::mutex mtx_;
    FILE* file_ = nullptr;
    unsigned long pid_ = 0;
    std::atomic<bool> echoConsole_{ true };
    std::atomic<bool> hasFile_{ false };
    std::atomic<LogLevel> minLevel_{ LogLevel::Info };
};

} // namespace stagedeck

#define SD_LOG_DEBUG(mod, fmt, ...) ::stagedeck::Logger::instance().log(::stagedeck::LogLevel::Debug, mod, fmt, ##__VA_ARGS__)
#define SD_LOG_INFO(mod, fmt, ...)  ::stagedeck::Logger::instance().log(::stagedeck::LogLevel::Info,  mod, fmt, ##__VA_ARGS__)
#define SD_LOG_WARN(mod, fmt, ...)  ::stagedeck::Logger::instance().log(::stagedeck::LogLevel::Warn,  mod, fmt, ##__VA_ARGS__)
#define SD_LOG_ERROR(mod, fmt, ...) ::stagedeck::Logger::instance().log(::stagedeck::LogLevel::Error, mod, fmt, ##__VA_ARGS__)
