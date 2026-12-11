#pragma once

#include "common/LayoutTokens.h"
#include "core/FlightController.h"
#include "visual/CaptureService.h"

#include <d3d11.h>
#include <windows.h>

#include <cstdint>
#include <memory>
#include <span>

namespace stagedeck::visual {

// Dedicated full-monitor DirectComposition topmost overlay (positioned immediately below StripOverlay)
// that renders flying Incoming, Outgoing, and Stowing windows and performs T0->T1->T2 tail handoff.
class FlightOverlay {
public:
    FlightOverlay();
    ~FlightOverlay();

    FlightOverlay(const FlightOverlay&) = delete;
    FlightOverlay& operator=(const FlightOverlay&) = delete;

    bool start(
        ID3D11Device* sharedDevice,
        CaptureService* sharedCaptures,
        RECT monitorRect,
        float dpiScale,
        bool allowOverlayCaptureForTest = false);
    void stop();
    bool isDeviceLost() const noexcept;
    bool rebindDevice(ID3D11Device* sharedDevice, CaptureService* sharedCaptures);

    void onDisplayMetricsChanged(RECT monitorRect, float dpiScale);

    bool render(
        std::span<const core::FlightRenderItem> items,
        HWND stripHwnd,
        const layout::LayoutTokens& tokens,
        HWND topBarHwnd = nullptr,
        HWND topBarPopupHwnd = nullptr);
    void clearAndHide();
    void suspendGpu() noexcept;
    bool resumeGpu();

    bool isRunning() const noexcept { return hwnd_ != nullptr; }
    bool isShown() const noexcept { return shown_; }
    HWND hwnd() const noexcept { return hwnd_; }
    uint64_t drawCount() const noexcept { return drawCount_; }

private:
    struct Impl;

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool initGpuForWindow(ID3D11Device* sharedDevice);

    HWND hwnd_ = nullptr;
    bool shown_ = false;
    bool allowCaptureForTest_ = false;
    RECT monitorRect_{};
    float dpiScale_ = 1.0f;
    uint32_t widthPx_ = 0;
    uint32_t heightPx_ = 0;
    uint64_t drawCount_ = 0;
    CaptureService* captures_ = nullptr;
    std::unique_ptr<Impl> impl_;
};

} // namespace stagedeck::visual
