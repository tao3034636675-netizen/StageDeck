#pragma once

#include "core/DesktopDrawerController.h"
#include "visual/PreviewImage.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace stagedeck::visual {

struct DesktopBridgeRecord {
    core::DesktopDrawerItem item;
    uint64_t signature = 0;
    uint64_t modifiedTime64 = 0;
    std::shared_ptr<const PreviewPixels> icon;
};

// Enumerates User Desktop + Public Desktop + Recycle Bin (or a dedicated folder like "隔空传送"),
// extracts sharp 96x96 premultiplied BGRA thumbnails/icons off the UI thread, and executes open/reveal actions.
class DesktopItemsBridge {
public:
    DesktopItemsBridge() = default;
    ~DesktopItemsBridge() = default;
    DesktopItemsBridge(const DesktopItemsBridge&) = delete;
    DesktopItemsBridge& operator=(const DesktopItemsBridge&) = delete;

    void setCustomDirectory(std::wstring customDir, bool newestFirst = true);
    const std::wstring& customDirectory() const noexcept { return customDirectory_; }

    void setExcludedNames(std::vector<std::wstring> excludedNames);

    // Scans target directories & updates cached items/icons. Returns true if item list changed.
    bool refresh();
    void applyExternalSnapshot(std::vector<DesktopBridgeRecord> records);
    bool moveRecord(int fromIndex, int toIndex);
    static void applyCustomOrder(std::vector<DesktopBridgeRecord>& records, const std::vector<std::wstring>& orderedIds);

    const std::vector<DesktopBridgeRecord>& records() const noexcept { return records_; }
    std::vector<core::DesktopDrawerItem> coreItems() const;

    static std::shared_ptr<const PreviewPixels> extractIconForPath(const std::wstring& path);
    static bool openItem(const core::DesktopDrawerItem& item);
    static bool revealInExplorer(const core::DesktopDrawerItem& item);
    static bool openDesktopFolder();
    static bool openDirectoryPath(const std::wstring& dirPath);
    static std::wstring resolveDesktopSubfolder(const std::wstring& folderName);
    static bool naturalLess(const std::wstring& a, const std::wstring& b) noexcept;

private:
    struct CachedIcon {
        uint64_t signature = 0;
        std::wstring displayName;
        std::shared_ptr<const PreviewPixels> pixels;
    };

    std::wstring customDirectory_;
    bool newestFirst_ = false;
    std::unordered_set<std::wstring> excludedLower_;
    std::vector<DesktopBridgeRecord> records_;
    std::unordered_map<std::wstring, CachedIcon> iconCache_;
    uint64_t lastListHash_ = 0;
};

} // namespace stagedeck::visual
