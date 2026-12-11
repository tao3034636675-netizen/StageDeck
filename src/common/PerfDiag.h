#pragma once

#include <windows.h>

namespace stagedeck::perfdiag {

// Opt-in frame-timing diagnostics. Enabled only when %LOCALAPPDATA%\StageDeck\perf_diag.on exists at startup;
// lines go to %LOCALAPPDATA%\StageDeck\perf_diag.log. Zero cost (one bool check) when disabled.
bool enabled() noexcept;
double nowMs() noexcept;
void logLine(const char* fmt, ...) noexcept;

} // namespace stagedeck::perfdiag
