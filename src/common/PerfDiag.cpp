#include "common/PerfDiag.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace stagedeck::perfdiag {
namespace {

std::wstring diagDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::wstring(buf) + L"\\StageDeck\\";
}

struct State {
    bool on = false;
    FILE* file = nullptr;
    double qpcPerMs = 1.0;
    std::mutex mtx;
    State() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        qpcPerMs = f.QuadPart > 0 ? static_cast<double>(f.QuadPart) / 1000.0 : 1.0;
        const std::wstring dir = diagDir();
        if (dir.empty()) return;
        if (GetFileAttributesW((dir + L"perf_diag.on").c_str()) == INVALID_FILE_ATTRIBUTES) return;
        file = _wfsopen((dir + L"perf_diag.log").c_str(), L"a", _SH_DENYNO);
        on = file != nullptr;
    }
};

State& state() {
    static State s;
    return s;
}

} // namespace

bool enabled() noexcept { return state().on; }

double nowMs() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<double>(li.QuadPart) / state().qpcPerMs;
}

void logLine(const char* fmt, ...) noexcept {
    State& s = state();
    if (!s.on) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(s.mtx);
    std::fprintf(s.file, "%.1f tid=%lu %s\n", nowMs(), GetCurrentThreadId(), line);
    std::fflush(s.file);
}

} // namespace stagedeck::perfdiag
