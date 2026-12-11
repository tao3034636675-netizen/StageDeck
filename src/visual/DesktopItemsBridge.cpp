#include "visual/DesktopItemsBridge.h"
#include "window/SafeCalls.h"

#include <commctrl.h>
#include <commoncontrols.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <unordered_set>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kRecycleBinParsing[] = L"::{645FF040-5081-101B-9F08-00AA002F954E}";
constexpr int kIconTargetPx = 96;

uint64_t fnv1aHash(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring toLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& c : out) c = static_cast<wchar_t>(std::towlower(c));
    return out;
}

bool isRecycleBinShownOnDesktop() noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    const wchar_t* guidVal = L"{645FF040-5081-101B-9F08-00AA002F954E}";
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel",
            guidVal, RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val == 0;
    }
    cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\ClassicStartMenu",
            guidVal, RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

std::wstring getKnownFolderString(REFKNOWNFOLDERID fid) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(fid, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw) {
        return {};
    }
    std::wstring res(raw);
    CoTaskMemFree(raw);
    return res;
}

std::shared_ptr<const PreviewPixels> hbitmapToPreviewPixels(IWICImagingFactory* wic, HBITMAP hbmp) {
    if (!hbmp) return nullptr;
    BITMAP bm{};
    if (!GetObjectW(hbmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        return nullptr;
    }

    const int w = bm.bmWidth;
    const int h = bm.bmHeight;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h; // Top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    auto px = std::make_shared<PreviewPixels>();
    px->width = static_cast<uint32_t>(w);
    px->height = static_cast<uint32_t>(h);
    px->bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

    HDC hdc = GetDC(nullptr);
    const int rows = hdc
        ? GetDIBits(hdc, hbmp, 0, static_cast<UINT>(h), px->bgra.data(), &bi, DIB_RGB_COLORS)
        : 0;
    if (hdc) ReleaseDC(nullptr, hdc);
    if (rows <= 0) return nullptr;

    bool anyAlpha = false;
    bool anyRgb = false;
    for (size_t i = 0; i + 3 < px->bgra.size(); i += 4) {
        if (px->bgra[i + 3] != 0) anyAlpha = true;
        if ((px->bgra[i + 0] | px->bgra[i + 1] | px->bgra[i + 2]) != 0) anyRgb = true;
    }
    if (!anyAlpha && !anyRgb) return nullptr;

    for (size_t i = 0; i + 3 < px->bgra.size(); i += 4) {
        if (!anyAlpha) {
            px->bgra[i + 3] = 255;
        } else {
            const uint8_t a = px->bgra[i + 3];
            px->bgra[i + 0] = static_cast<uint8_t>((static_cast<uint32_t>(px->bgra[i + 0]) * a + 127u) / 255u);
            px->bgra[i + 1] = static_cast<uint8_t>((static_cast<uint32_t>(px->bgra[i + 1]) * a + 127u) / 255u);
            px->bgra[i + 2] = static_cast<uint8_t>((static_cast<uint32_t>(px->bgra[i + 2]) * a + 127u) / 255u);
        }
    }

    // Cap oversized shell thumbnails/icons (>128px from SIIGBF_BIGGERSIZEOK) down to kIconTargetPx (96px).
    if (wic && (w > 128 || h > 128)) {
        const double scale = static_cast<double>(kIconTargetPx) / static_cast<double>(std::max(w, h));
        const UINT dstW = std::max<UINT>(1u, static_cast<UINT>(std::lround(w * scale)));
        const UINT dstH = std::max<UINT>(1u, static_cast<UINT>(std::lround(h * scale)));
        ComPtr<IWICBitmap> srcBmp;
        if (SUCCEEDED(wic->CreateBitmapFromMemory(
                static_cast<UINT>(w), static_cast<UINT>(h),
                GUID_WICPixelFormat32bppPBGRA,
                static_cast<UINT>(w) * 4u,
                static_cast<UINT>(px->bgra.size()),
                px->bgra.data(),
                &srcBmp)) && srcBmp) {
            ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
                SUCCEEDED(scaler->Initialize(srcBmp.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
                auto scaled = std::make_shared<PreviewPixels>();
                scaled->width = dstW;
                scaled->height = dstH;
                const UINT dstStride = dstW * 4u;
                scaled->bgra.resize(static_cast<size_t>(dstStride) * dstH);
                if (SUCCEEDED(scaler->CopyPixels(nullptr, dstStride, static_cast<UINT>(scaled->bgra.size()), scaled->bgra.data()))) {
                    return scaled;
                }
            }
        }
    }
    return px;
}

std::shared_ptr<const PreviewPixels> hiconToPreviewPixels(IWICImagingFactory* wic, HICON hicon) {
    if (!wic || !hicon) return nullptr;
    ComPtr<IWICBitmap> wicBmp;
    if (FAILED(wic->CreateBitmapFromHICON(hicon, &wicBmp)) || !wicBmp) return nullptr;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return nullptr;
    if (FAILED(conv->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return nullptr;

    ComPtr<IWICBitmapSource> src = conv;
    if (w > 128 || h > 128) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(conv.Get(), kIconTargetPx, kIconTargetPx, WICBitmapInterpolationModeFant))) {
            w = kIconTargetPx;
            h = kIconTargetPx;
            src = scaler;
        }
    }
    auto px = std::make_shared<PreviewPixels>();
    px->width = w;
    px->height = h;
    const UINT stride = w * 4u;
    px->bgra.resize(static_cast<size_t>(stride) * h);
    if (FAILED(src->CopyPixels(nullptr, stride, static_cast<UINT>(px->bgra.size()), px->bgra.data()))) {
        return nullptr;
    }
    return px;
}

std::shared_ptr<const PreviewPixels> extractShellIcon(
    IWICImagingFactory* wic,
    const std::wstring& parsingPath,
    bool isRecycleBin) {
    // 1. Prefer IShellItemImageFactory for full-resolution 96x96 thumbnails & vector shell icons.
    const std::wstring target = isRecycleBin ? L"shell:RecycleBinFolder" : parsingPath;
    ComPtr<IShellItemImageFactory> factory;
    if (SUCCEEDED(SHCreateItemFromParsingName(target.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
        HBITMAP hbmp = nullptr;
        const int flags = isRecycleBin
            ? (SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK)
            : (SIIGBF_RESIZETOFIT | SIIGBF_BIGGERSIZEOK);
        HRESULT hr = factory->GetImage(SIZE{ kIconTargetPx, kIconTargetPx }, flags, &hbmp);
        if (FAILED(hr) || !hbmp) {
            hr = factory->GetImage(SIZE{ kIconTargetPx, kIconTargetPx }, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
        }
        if (SUCCEEDED(hr) && hbmp) {
            auto px = hbitmapToPreviewPixels(wic, hbmp);
            DeleteObject(hbmp);
            if (px) return px;
        }
    }

    // 2. SHGetFileInfo + SHIL_JUMBO fallback (supports Recycle Bin PIDL cleanly too).
    PIDLIST_ABSOLUTE pidl = nullptr;
    SHFILEINFOW sfi{};
    DWORD_PTR infoOk = 0;
    if (isRecycleBin) {
        if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &pidl)) && pidl) {
            infoOk = SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0, &sfi, sizeof(sfi),
                SHGFI_PIDL | SHGFI_SYSICONINDEX);
            CoTaskMemFree(pidl);
        }
    } else {
        infoOk = SHGetFileInfoW(parsingPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX);
    }

    if (infoOk && wic) {
        ComPtr<IImageList> jumboList;
        if (SUCCEEDED(SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(&jumboList))) && jumboList) {
            HICON hicon = nullptr;
            if (SUCCEEDED(jumboList->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hicon)) && hicon) {
                auto px = hiconToPreviewPixels(wic, hicon);
                DestroyIcon(hicon);
                if (px) return px;
            }
        }
    }

    if (wic) {
        SHFILEINFOW sfiIcon{};
        DWORD_PTR iconOk = 0;
        if (isRecycleBin) {
            PIDLIST_ABSOLUTE rbPidl = nullptr;
            if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &rbPidl)) && rbPidl) {
                iconOk = SHGetFileInfoW(reinterpret_cast<LPCWSTR>(rbPidl), 0, &sfiIcon, sizeof(sfiIcon),
                    SHGFI_PIDL | SHGFI_ICON | SHGFI_LARGEICON);
                CoTaskMemFree(rbPidl);
            }
        } else {
            iconOk = SHGetFileInfoW(parsingPath.c_str(), 0, &sfiIcon, sizeof(sfiIcon), SHGFI_ICON | SHGFI_LARGEICON);
        }
        if (iconOk && sfiIcon.hIcon) {
            auto px = hiconToPreviewPixels(wic, sfiIcon.hIcon);
            DestroyIcon(sfiIcon.hIcon);
            if (px) return px;
        }
    }
    return nullptr;
}

std::wstring queryShellDisplayName(const std::wstring& path, const std::wstring& fallbackName) {
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_DISPLAYNAME) && sfi.szDisplayName[0] != L'\0') {
        return sfi.szDisplayName;
    }
    return fallbackName;
}

} // namespace

bool DesktopItemsBridge::naturalLess(const std::wstring& a, const std::wstring& b) noexcept {
    size_t ia = 0, ib = 0;
    while (ia < a.size() && ib < b.size()) {
        const bool digA = std::iswdigit(a[ia]) != 0;
        const bool digB = std::iswdigit(b[ib]) != 0;
        if (digA && digB) {
            size_t za = ia, zb = ib;
            while (za < a.size() && a[za] == L'0') ++za;
            while (zb < b.size() && b[zb] == L'0') ++zb;
            size_t ea = za, eb = zb;
            while (ea < a.size() && std::iswdigit(a[ea])) ++ea;
            while (eb < b.size() && std::iswdigit(b[eb])) ++eb;
            const size_t lenA = ea - za;
            const size_t lenB = eb - zb;
            if (lenA != lenB) return lenA < lenB;
            for (size_t k = 0; k < lenA; ++k) {
                if (a[za + k] != b[zb + k]) return a[za + k] < b[zb + k];
            }
            const size_t totalA = ea - ia;
            const size_t totalB = eb - ib;
            if (totalA != totalB) return totalA < totalB;
            ia = ea;
            ib = eb;
            continue;
        }
        const wchar_t ca = static_cast<wchar_t>(std::towlower(a[ia]));
        const wchar_t cb = static_cast<wchar_t>(std::towlower(b[ib]));
        if (ca != cb) return ca < cb;
        ++ia;
        ++ib;
    }
    return a.size() < b.size();
}

void DesktopItemsBridge::setCustomDirectory(std::wstring customDir, bool newestFirst) {
    if (customDirectory_ != customDir || newestFirst_ != newestFirst) {
        lastListHash_ = 0;
    }
    customDirectory_ = std::move(customDir);
    newestFirst_ = newestFirst;
}

void DesktopItemsBridge::setExcludedNames(std::vector<std::wstring> excludedNames) {
    std::unordered_set<std::wstring> next;
    next.reserve(excludedNames.size());
    for (const auto& name : excludedNames) {
        if (!name.empty()) next.insert(toLowerCopy(name));
    }
    if (next != excludedLower_) {
        excludedLower_ = std::move(next);
        lastListHash_ = 0;
    }
}

bool DesktopItemsBridge::refresh() {
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));

    std::vector<DesktopBridgeRecord> next;
    std::unordered_set<std::wstring> seenIds;

    auto scanDirectory = [&](const std::wstring& dir) {
        if (dir.empty()) return;
        const std::wstring pattern = (dir.back() == L'\\') ? (dir + L"*") : (dir + L"\\*");
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) return;

        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (_wcsicmp(fd.cFileName, L"desktop.ini") == 0 || _wcsicmp(fd.cFileName, L"thumbs.db") == 0) continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0) continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0 &&
                (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                continue;
            }

            const std::wstring leafLower = toLowerCopy(fd.cFileName);
            if (!excludedLower_.empty() && excludedLower_.count(leafLower) != 0) {
                continue;
            }
            const std::wstring fullPath = (dir.back() == L'\\') ? (dir + fd.cFileName) : (dir + L"\\" + fd.cFileName);
            const std::wstring id = toLowerCopy(fullPath);

            const uint64_t modTime64 = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                static_cast<uint64_t>(fd.ftLastWriteTime.dwLowDateTime);
            uint64_t sig = modTime64;
            sig ^= (static_cast<uint64_t>(fd.nFileSizeHigh) << 40) ^ static_cast<uint64_t>(fd.nFileSizeLow);
            sig = fnv1aHash(id.data(), id.size() * sizeof(wchar_t), sig | 1ULL);

            auto cacheIt = iconCache_.find(id);
            const bool cacheHit = (cacheIt != iconCache_.end() && cacheIt->second.signature == sig);
            std::wstring disp = (cacheHit && !cacheIt->second.displayName.empty())
                ? cacheIt->second.displayName
                : queryShellDisplayName(fullPath, fd.cFileName);
            if (!excludedLower_.empty() && excludedLower_.count(toLowerCopy(disp)) != 0) {
                continue;
            }
            if (!seenIds.insert(id).second) continue;

            DesktopBridgeRecord rec{};
            rec.item.id = id;
            rec.item.parsingPath = fullPath;
            rec.item.isFolder = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const std::wstring extLower = toLowerCopy(std::filesystem::path(fullPath).extension().wstring());
            rec.item.isShortcut = (!rec.item.isFolder && (extLower == L".lnk" || extLower == L".url"));
            rec.item.displayName = std::move(disp);
            rec.modifiedTime64 = modTime64;
            rec.signature = sig;

            if (cacheHit && cacheIt->second.pixels) {
                rec.icon = cacheIt->second.pixels;
            } else {
                rec.icon = extractShellIcon(wic.Get(), fullPath, false);
                iconCache_[id] = CachedIcon{ sig, rec.item.displayName, rec.icon };
            }
            next.push_back(std::move(rec));
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
    };

    if (!customDirectory_.empty()) {
        scanDirectory(customDirectory_);
        if (newestFirst_) {
            std::sort(next.begin(), next.end(), [](const DesktopBridgeRecord& a, const DesktopBridgeRecord& b) {
                if (a.item.isFolder != b.item.isFolder) return !a.item.isFolder; // AirDrop screenshots/files first, subfolders after
                if (a.modifiedTime64 != b.modifiedTime64) return a.modifiedTime64 > b.modifiedTime64;
                return naturalLess(a.item.displayName, b.item.displayName);
            });
        } else {
            std::sort(next.begin(), next.end(), [](const DesktopBridgeRecord& a, const DesktopBridgeRecord& b) {
                if (a.item.isFolder != b.item.isFolder) return a.item.isFolder;
                return naturalLess(a.item.displayName, b.item.displayName);
            });
        }
    } else {
        // 1. Visible Recycle Bin entry (if user hasn't explicitly disabled it in Windows Explorer settings)
        if (isRecycleBinShownOnDesktop()) {
            DesktopBridgeRecord rb{};
            rb.item.id = toLowerCopy(kRecycleBinParsing);
            rb.item.parsingPath = L"shell:::" + std::wstring(kRecycleBinParsing).substr(2);
            rb.item.isRecycleBin = true;
            rb.item.isFolder = true;
            rb.item.displayName = L"回收站";

            ComPtr<IShellItem> si;
            if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:RecycleBinFolder", nullptr, IID_PPV_ARGS(&si))) && si) {
                PWSTR disp = nullptr;
                if (SUCCEEDED(si->GetDisplayName(SIGDN_NORMALDISPLAY, &disp)) && disp) {
                    rb.item.displayName = disp;
                    CoTaskMemFree(disp);
                }
            }
            SHQUERYRBINFO rbInfo{ sizeof(SHQUERYRBINFO), 0, 0 };
            uint64_t rbSig = 1ULL;
            if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &rbInfo))) {
                rbSig = static_cast<uint64_t>(rbInfo.i64NumItems) ^
                    (static_cast<uint64_t>(rbInfo.i64Size) << 16) ^ 0xA55A1ULL;
            }
            rb.signature = rbSig;
            if (auto it = iconCache_.find(rb.item.id); it != iconCache_.end() && it->second.signature == rb.signature && it->second.pixels) {
                rb.icon = it->second.pixels;
            } else {
                rb.icon = extractShellIcon(wic.Get(), rb.item.parsingPath, true);
                iconCache_[rb.item.id] = CachedIcon{ rb.signature, rb.item.displayName, rb.icon };
            }
            seenIds.insert(rb.item.id);
            next.push_back(std::move(rb));
        }

        // 2. Filesystem Desktop directories (User Desktop + Public Desktop)
        const std::wstring userDesktop = getKnownFolderString(FOLDERID_Desktop);
        const std::wstring publicDesktop = getKnownFolderString(FOLDERID_PublicDesktop);
        scanDirectory(userDesktop);
        if (!publicDesktop.empty() && toLowerCopy(publicDesktop) != toLowerCopy(userDesktop)) {
            scanDirectory(publicDesktop);
        }

        // Order cleanly like macOS desktop stacks: Recycle Bin -> Folders -> Files (logical natural sort).
        std::sort(next.begin(), next.end(), [](const DesktopBridgeRecord& a, const DesktopBridgeRecord& b) {
            if (a.item.isRecycleBin != b.item.isRecycleBin) return a.item.isRecycleBin;
            if (a.item.isFolder != b.item.isFolder) return a.item.isFolder;
            return naturalLess(a.item.displayName, b.item.displayName);
        });
    }

    // Prune stale icon cache entries
    for (auto it = iconCache_.begin(); it != iconCache_.end();) {
        if (seenIds.find(it->first) == seenIds.end()) it = iconCache_.erase(it);
        else ++it;
    }

    uint64_t hash = 14695981039346656037ULL;
    for (const auto& r : next) {
        hash = fnv1aHash(r.item.id.data(), r.item.id.size() * sizeof(wchar_t), hash);
        hash = fnv1aHash(r.item.displayName.data(), r.item.displayName.size() * sizeof(wchar_t), hash);
        hash ^= r.signature;
        hash *= 1099511628211ULL;
    }
    const bool changed = (hash != lastListHash_) || (next.size() != records_.size());
    lastListHash_ = hash;
    records_ = std::move(next);
    return changed;
}

void DesktopItemsBridge::applyExternalSnapshot(std::vector<DesktopBridgeRecord> records) {
    records_ = std::move(records);
}

bool DesktopItemsBridge::moveRecord(int fromIndex, int toIndex) {
    const int n = static_cast<int>(records_.size());
    if (fromIndex == toIndex || fromIndex < 0 || toIndex < 0 || fromIndex >= n || toIndex >= n) {
        return false;
    }
    if (fromIndex < toIndex) {
        std::rotate(records_.begin() + fromIndex, records_.begin() + fromIndex + 1, records_.begin() + toIndex + 1);
    } else {
        std::rotate(records_.begin() + toIndex, records_.begin() + fromIndex, records_.begin() + fromIndex + 1);
    }
    return true;
}

void DesktopItemsBridge::applyCustomOrder(
    std::vector<DesktopBridgeRecord>& records,
    const std::vector<std::wstring>& orderedIds) {
    if (records.size() <= 1 || orderedIds.empty()) return;
    std::unordered_map<std::wstring, size_t> rankMap;
    rankMap.reserve(orderedIds.size());
    for (size_t i = 0; i < orderedIds.size(); ++i) {
        if (!orderedIds[i].empty()) {
            rankMap.try_emplace(toLowerCopy(orderedIds[i]), i);
        }
    }
    if (rankMap.empty()) return;
    constexpr size_t kUnorderedRank = ~static_cast<size_t>(0);
    auto rankOf = [&](const DesktopBridgeRecord& r) -> size_t {
        auto it = rankMap.find(toLowerCopy(r.item.id));
        return (it != rankMap.end()) ? it->second : kUnorderedRank;
    };
    std::stable_sort(records.begin(), records.end(), [&](const DesktopBridgeRecord& a, const DesktopBridgeRecord& b) {
        return rankOf(a) < rankOf(b);
    });
}

std::vector<core::DesktopDrawerItem> DesktopItemsBridge::coreItems() const {
    std::vector<core::DesktopDrawerItem> out;
    out.reserve(records_.size());
    for (const auto& r : records_) {
        out.push_back(r.item);
    }
    return out;
}

std::shared_ptr<const PreviewPixels> DesktopItemsBridge::extractIconForPath(const std::wstring& path) {
    if (path.empty()) return nullptr;
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    return extractShellIcon(wic.Get(), path, false);
}

bool DesktopItemsBridge::openItem(const core::DesktopDrawerItem& item) {
    if (item.parsingPath.empty()) return false;
    if (win::safe::shellExecuteDeElevated(item.parsingPath, {}, {}, L"open", SW_SHOWNORMAL)) return true;

    // Some shell links work better with default nullptr verb.
    return win::safe::shellExecuteDeElevated(item.parsingPath, {}, {}, nullptr, SW_SHOWNORMAL);
}

bool DesktopItemsBridge::revealInExplorer(const core::DesktopDrawerItem& item) {
    if (item.isRecycleBin) return openItem(item);
    if (item.parsingPath.empty()) return false;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(item.parsingPath.c_str());
    if (!pidl) return false;
    const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ILFree(pidl);
    return SUCCEEDED(hr);
}

bool DesktopItemsBridge::openDesktopFolder() {
    return openDirectoryPath(getKnownFolderString(FOLDERID_Desktop));
}

bool DesktopItemsBridge::openDirectoryPath(const std::wstring& dirPath) {
    if (dirPath.empty()) return false;
    return win::safe::shellExecuteDeElevated(dirPath, {}, {}, L"open", SW_SHOWNORMAL);
}

std::wstring DesktopItemsBridge::resolveDesktopSubfolder(const std::wstring& folderName) {
    if (folderName.empty()) return {};
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& base : { getKnownFolderString(FOLDERID_Desktop), getKnownFolderString(FOLDERID_PublicDesktop) }) {
        if (base.empty()) continue;
        fs::path direct = fs::path(base) / folderName;
        if (fs::exists(direct, ec) && fs::is_directory(direct, ec)) {
            return direct.wstring();
        }
    }
    const std::wstring userDesk = getKnownFolderString(FOLDERID_Desktop);
    return !userDesk.empty() ? (fs::path(userDesk) / folderName).wstring() : std::wstring{};
}

} // namespace stagedeck::visual
