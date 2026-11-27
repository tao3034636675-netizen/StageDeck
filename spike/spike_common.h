#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <dcomp.h>

#include <cstdint>
#include <string>
#include <vector>

namespace spike {

struct SpikeOptions {
    // Safety defaults: NEVER touch real desktop windows unless --real-windows AND explicit HWND flags are passed!
    bool allowRealWindows = false;
    bool saveRealScreenshots = false;
    HWND targetHwnd = nullptr;
    HWND chromiumHwnd = nullptr;
    HWND uwpHwnd = nullptr;
    HWND elevatedHwnd = nullptr;
};

struct FrameMetrics {
    int width = 0;
    int height = 0;
    int framesReceived = 0;
    double nonBlackRatio = 0.0;
    double meanLuma = 0.0;
    double temporalDiffRatio = 0.0;
    HRESULT hr = S_OK;
    std::string note;
};

struct HelperProcess {
    PROCESS_INFORMATION pi{};
    HWND hwnd = nullptr;
    DWORD pid = 0;

    void close();
};

// Launches a separate StageDeckSpike.exe --helper-window process for true cross-process tests.
bool launchHelperWindow(
    const std::wstring& mode,
    int x, int y, int w, int h,
    const std::wstring& title,
    HelperProcess& out);

int runHelperWindow(int argc, wchar_t** argv);

// Asks a helper window to hand the foreground to wParam(HWND). Only the foreground process may do that reliably.
inline constexpr UINT kHelperMsgGiveForeground = WM_APP + 7;

std::string wideToUtf8(const std::wstring& w);

// Privacy-safe descriptor for real windows: ONLY processName + className (NEVER window title!).
std::string describeWindowSafe(HWND hwnd);

// Read-only diagnostic listing of visible desktop windows (NO titles, ONLY HWND/PID/Process/Class/Rect/Flags).
int listDesktopWindowsSafe();

bool isProcessElevated(DWORD pid);

HWND createSolidBackdropWindow(int x, int y, int w, int h, COLORREF color, bool topmost = false);

bool saveBgraToBmp(const std::wstring& path, int width, int height, const uint8_t* bgra, int rowPitch);

bool captureScreenRectBgra(RECT rc, std::vector<uint8_t>& outBgra, int& outW, int& outH);

double nowMs();

std::wstring getOutputDir();

uint32_t getHelperTick(HWND hwnd);

bool createD3D11Device(ID3D11Device** outDevice, ID3D11DeviceContext** outContext);

FrameMetrics probeWindowWgc(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    HWND hwnd,
    int durationMs,
    bool disableBorder,
    const std::wstring& saveBmpPath = L"",
    bool* outBorderSetOk = nullptr);

struct SharedThumbProbeResult {
    HRESULT createHr = E_FAIL;
    HRESULT clipHr = E_FAIL;
    HRESULT transformHr = E_FAIL;
    HRESULT commitHr = E_FAIL;
    SIZE srcSize{};
    double nonBlackRatio = 0.0;
    double meanLuma = 0.0;
    double temporalDiffRatio = 0.0;
    int barCenterX1 = -1;
    int barCenterX2 = -1;
};

SharedThumbProbeResult probeSharedThumbnailOnOpaqueBackdrop(
    ID3D11Device* device,
    HWND targetHwnd,
    int waitBetweenFramesMs,
    const std::wstring& bmpPrefix,
    bool applyTiltAndClip);

int runExperimentCapture(const SpikeOptions& opt);
int runExperimentHide(const SpikeOptions& opt);
int runExperimentDrag(const SpikeOptions& opt);
int runExperimentHandoff(const SpikeOptions& opt);

// Revision 4 "recheck": only the items left open by the Rev 3 run, so a re-run does not repeat the whole matrix.
int runRecheckPerspective();                        // spike_capture.cpp
int runRecheckHide(const SpikeOptions& opt);        // spike_hide.cpp
int runRecheckHandoff(const SpikeOptions& opt);     // spike_handoff.cpp
int runRecheckChromium(const SpikeOptions& opt);    // spike_hide.cpp: occlusion workarounds and wake-up after re-stage

} // namespace spike
