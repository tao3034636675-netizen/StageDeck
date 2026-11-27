#pragma once

#include "visual/PreviewImage.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct IWICImagingFactory;

namespace stagedeck::visual {

struct TrayAppRecord {
    std::wstring id;          // Stable unique normalized key (lowercase exe name or hash key)
    std::wstring regSubKey;   // Registry subkey under Control Panel\NotifyIconSettings (if known)
    std::wstring displayName; // Friendly display name
    std::wstring tooltip;     // Tooltip or InitialTooltip
    std::wstring exePath;     // Expanded filesystem path to the executable
    std::wstring exeNameLower;
    uint32_t pid = 0;         // Active background process PID
    uint32_t trayUid = 0;
    bool isPromotedInTaskbar = false;
    std::shared_ptr<const PreviewPixels> icon; // Premultiplied 32bpp BGRA icon pixels
};

// Non-injecting Windows 11 tray app bridge:
// - Reads HKCU\Control Panel\NotifyIconSettings + active processes (and live Shell_TrayWnd / Overflow UIA tooltips)
// - Excludes Windows system apps & StageDeck itself cleanly
// - Caches decoded PNG IconSnapshots (or EXE HICON fallback) in 32bpp premultiplied BGRA
// - Dispatches click activation and Windows 11 native UIA Invoke / ShowContextMenu or Explorer location/promote actions.
class TrayBridge {
public:
    using ActivateWindowCallback = std::function<bool(uint32_t pid, const std::wstring& exePath)>;

    TrayBridge() = default;
    ~TrayBridge() = default;
    TrayBridge(const TrayBridge&) = delete;
    TrayBridge& operator=(const TrayBridge&) = delete;

    // Scans live running processes + NotifyIconSettings and updates current third-party tray apps.
    // Returns true if the visible app list or any icon changed since the previous refresh.
    bool refresh(bool testIsolatedMode);
    void applyExternalSnapshot(std::vector<TrayAppRecord> apps);
    std::unordered_set<std::wstring> hiddenAppIds() const { return hiddenIds_; }

    const std::vector<TrayAppRecord>& apps() const noexcept { return apps_; }

    void setHiddenAppIds(std::unordered_set<std::wstring> hiddenIds);
    void hideApp(const std::wstring& appId);

    // Left-click activation: checks StageDeck callback -> UIA Invoke -> owned window restore -> ShellExecute relaunch.
    bool activateApp(const TrayAppRecord& app, const ActivateWindowCallback& onActivateManaged);

    // Tries native Windows 11 UIA ShowContextMenu if matched; returns false if fallback frosted menu should open.
    bool tryShowNativeContextMenu(const TrayAppRecord& app);

    // Opens Explorer folder containing exePath, or toggles taskbar IsPromoted flag when explicitly chosen by user.
    bool openAppFolder(const TrayAppRecord& app) const;
    bool setTaskbarPromoted(const TrayAppRecord& app, bool promoted);
    bool closeBackgroundProcess(const TrayAppRecord& app);

    static bool isSystemOrExcludedTrayExe(
        const std::wstring& exePathLower,
        const std::wstring& exeNameLower,
        const std::wstring& tooltip) noexcept;

private:
    struct CachedIcon {
        uint64_t signature = 0;
        std::shared_ptr<const PreviewPixels> image;
    };

    std::wstring expandKnownFolderExePath(const std::wstring& rawPath) const;
    std::shared_ptr<const PreviewPixels> decodePngBytesPremul(
        ::IWICImagingFactory* wic,
        const uint8_t* data,
        size_t len) const;
    std::shared_ptr<const PreviewPixels> extractIconFallbackPremul(
        ::IWICImagingFactory* wic,
        const std::wstring& exePath) const;
    std::wstring queryFriendlyDescription(const std::wstring& exePath) const;

    std::vector<TrayAppRecord> apps_;
    std::unordered_map<std::wstring, CachedIcon> iconCache_;
    mutable std::unordered_map<std::wstring, std::wstring> descCache_;
    std::unordered_set<std::wstring> hiddenIds_;
    uint64_t lastListHash_ = 0;
};

} // namespace stagedeck::visual
