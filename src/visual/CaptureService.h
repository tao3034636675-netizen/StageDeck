#pragma once

#include "visual/PreviewImage.h"

#include <windows.h>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace stagedeck::visual {

struct CaptureSource {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    bool captureAllowed = true;
};

struct CaptureFrameStats {
    bool hasFrame = false;
    uint64_t frameSeq = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t minAlpha = 255;
    uint8_t maxAlpha = 0;
    bool hasTransparent = false;
    bool hasPartialAlpha = false;
};

// The caller owns the WinRT apartment and invokes public methods on its UI thread.
class CaptureService {
public:
    CaptureService(ID3D11Device* device, HWND notifyWindow, UINT notifyMessage);
    ~CaptureService();
    CaptureService(const CaptureService&) = delete;
    CaptureService& operator=(const CaptureService&) = delete;

    void setSources(std::span<const CaptureSource> sources);
    void setInteractionBusy(bool busy) noexcept;
    bool update();
    bool update(std::vector<HWND>* updatedHwnds, bool* outSourcesChanged = nullptr);
    bool captureSnapshotNow(HWND hwnd, DWORD pid, DWORD timeoutMs = 80);
    PreviewImage frame(HWND hwnd) const;
    PreviewImage icon(HWND hwnd) const;
    CaptureFrameStats frameStats(HWND hwnd) const;
    bool hasActiveSession(HWND hwnd) const;
    void clear();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stagedeck::visual
