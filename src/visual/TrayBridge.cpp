#include "visual/TrayBridge.h"

#include "common/Logger.h"

#include <tlhelp32.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wincodec.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>

namespace stagedeck::visual {
namespace {

using Microsoft::WRL::ComPtr;

std::wstring toLowerCopy(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return s;
}

std::wstring fileNameOnlyLower(const std::wstring& path) {
    if (path.empty()) return {};
    const size_t pos = path.find_last_of(L"\\/");
    return toLowerCopy((pos == std::wstring::npos) ? path : path.substr(pos + 1));
}

std::wstring stemDisplayCase(const std::wstring& exePath) {
    std::wstring fn = exePath;
    const size_t slash = fn.find_last_of(L"\\/");
    if (slash != std::wstring::npos) fn = fn.substr(slash + 1);
    const size_t dot = fn.rfind(L'.');
    if (dot != std::wstring::npos) fn = fn.substr(0, dot);
    if (!fn.empty() && fn[0] >= L'a' && fn[0] <= L'z') {
        fn[0] = static_cast<wchar_t>(fn[0] - L'a' + L'A');
    }
    return fn;
}

uint64_t fnv1a64(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::shared_ptr<const PreviewPixels> premulWicBitmapToPreviewPixels(IWICImagingFactory* wic, IWICBitmapSource* source) {
    if (!wic || !source) return nullptr;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return nullptr;
    if (FAILED(conv->Initialize(
            source, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return nullptr;

    // Preserve high-res icons up to 96px so scaled top-bar & tray-grid icons stay crisp on 4K displays.
    ComPtr<IWICBitmapSource> finalSrc = conv;
    if (w > 128 || h > 128) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler) {
            const UINT target = 96u;
            if (SUCCEEDED(scaler->Initialize(conv.Get(), target, target, WICBitmapInterpolationModeFant))) {
                w = target;
                h = target;
                finalSrc = scaler;
            }
        }
    }

    auto px = std::make_shared<PreviewPixels>();
    px->width = w;
    px->height = h;
    const UINT stride = w * 4u;
    px->bgra.resize(static_cast<size_t>(stride) * h);
    if (FAILED(finalSrc->CopyPixels(nullptr, stride, static_cast<UINT>(px->bgra.size()), px->bgra.data()))) {
        return nullptr;
    }

    // Clamp premultiplied channels strictly to alpha <= 255 and clear fully transparent RGB.
    bool anyVisible = false;
    for (size_t i = 0; i + 3 < px->bgra.size(); i += 4) {
        const uint8_t a = px->bgra[i + 3];
        if (a == 0) {
            px->bgra[i + 0] = px->bgra[i + 1] = px->bgra[i + 2] = 0;
        } else {
            anyVisible = true;
            px->bgra[i + 0] = std::min(px->bgra[i + 0], a);
            px->bgra[i + 1] = std::min(px->bgra[i + 1], a);
            px->bgra[i + 2] = std::min(px->bgra[i + 2], a);
        }
    }
    if (!anyVisible) return nullptr;

    return px;
}

bool containsCaseInsensitive(const std::wstring& hayLower, const std::wstring& needleLower) {
    return !needleLower.empty() && hayLower.find(needleLower) != std::wstring::npos;
}

struct LiveProcInfo {
    uint32_t pid = 0;
    uint32_t parentPid = 0;
    std::wstring path;
    std::wstring pathLower;
    std::wstring fileLower;
};

std::vector<LiveProcInfo> snapshotLiveProcesses() {
    std::vector<LiveProcInfo> list;
    list.reserve(256);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return list;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID <= 4) continue;
        LiveProcInfo info{};
        info.pid = pe.th32ProcessID;
        info.parentPid = pe.th32ParentProcessID;
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (hp) {
            wchar_t buf[1024]{};
            DWORD len = static_cast<DWORD>(std::size(buf));
            if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
                info.path.assign(buf, len);
                info.pathLower = toLowerCopy(info.path);
                info.fileLower = fileNameOnlyLower(info.pathLower);
                list.push_back(std::move(info));
            }
            CloseHandle(hp);
        } else if (GetLastError() == ERROR_ACCESS_DENIED && pe.szExeFile[0] != L'\0') {
            // Protected Process Light (PPL) / antivirus tray apps: preserve filename so they aren't silently dropped.
            info.fileLower = toLowerCopy(pe.szExeFile);
            list.push_back(std::move(info));
        }
    }
    CloseHandle(snap);
    return list;
}

bool findLiveUiaTrayButton(
    const TrayAppRecord& app,
    ComPtr<IUIAutomation>& outUia,
    ComPtr<IUIAutomationElement>& outBtn) {
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IUIAutomation), reinterpret_cast<void**>(outUia.GetAddressOf()))) || !outUia) {
        return false;
    }
    // Prevent hung Explorer shell from freezing StageDeck's UI thread during UIA lookup.
    ComPtr<IUIAutomation6> uia6;
    if (SUCCEEDED(outUia.As(&uia6)) && uia6) {
        uia6->put_TransactionTimeout(250);
    }

    const std::wstring tipLower = toLowerCopy(app.tooltip);
    const std::wstring nameLower = toLowerCopy(app.displayName);
    const std::wstring stemLower = toLowerCopy(stemDisplayCase(app.exePath));

    auto scanContainer = [&](HWND containerHwnd) -> bool {
        if (!containerHwnd || !IsWindow(containerHwnd)) return false;
        ComPtr<IUIAutomationElement> root;
        if (FAILED(outUia->ElementFromHandle(containerHwnd, &root)) || !root) return false;

        VARIANT varBtn{};
        varBtn.vt = VT_I4;
        varBtn.lVal = UIA_ButtonControlTypeId;
        ComPtr<IUIAutomationCondition> cond;
        if (FAILED(outUia->CreatePropertyCondition(UIA_ControlTypePropertyId, varBtn, &cond)) || !cond) {
            return false;
        }
        ComPtr<IUIAutomationElementArray> elems;
        if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), &elems)) || !elems) {
            return false;
        }
        int count = 0;
        if (FAILED(elems->get_Length(&count))) return false;
        for (int i = 0; i < count; ++i) {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(elems->GetElement(i, &el)) || !el) continue;
            BSTR bName = nullptr;
            if (FAILED(el->get_CurrentName(&bName)) || !bName) continue;
            const std::wstring elName = toLowerCopy(std::wstring(bName, SysStringLen(bName)));
            SysFreeString(bName);
            if (elName.empty()) continue;

            const bool matched =
                (!tipLower.empty() && containsCaseInsensitive(elName, tipLower)) ||
                (!nameLower.empty() && containsCaseInsensitive(elName, nameLower)) ||
                (stemLower.size() >= 3 && containsCaseInsensitive(elName, stemLower)) ||
                (!stemLower.empty() && elName == stemLower);
            if (matched) {
                outBtn = el;
                return true;
            }
        }
        return false;
    };

    if (HWND ovOuter = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr)) {
        if (HWND ovInner = FindWindowExW(ovOuter, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr)) {
            if (scanContainer(ovInner)) return true;
        }
        if (scanContainer(ovOuter)) return true;
    }
    if (HWND trayHw = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        if (HWND notifyHw = FindWindowExW(trayHw, nullptr, L"TrayNotifyWnd", nullptr)) {
            if (scanContainer(notifyHw)) return true;
        }
    }
    return false;
}

HWND findMainWindowForApp(uint32_t pid, const std::wstring& exeNameLower) {
    struct Ctx {
        uint32_t targetPid;
        std::wstring exeNameLower;
        HWND bestPidVisible = nullptr;
        HWND bestExeVisible = nullptr;
        HWND bestPidAny = nullptr;
        HWND bestExeAny = nullptr;
    } ctx{ pid, exeNameLower, nullptr, nullptr, nullptr, nullptr };

    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (GetWindow(hw, GW_OWNER) != nullptr) return TRUE;
        DWORD wpid = 0;
        GetWindowThreadProcessId(hw, &wpid);
        if (wpid == 0) return TRUE;

        const bool exactPid = (c->targetPid != 0 && wpid == c->targetPid);
        if (!exactPid && c->exeNameLower.empty()) return TRUE;

        // Cheap window checks BEFORE calling OpenProcess + QueryFullProcessImageNameW
        const bool visible = (IsWindowVisible(hw) != FALSE);
        const LONG_PTR style = GetWindowLongPtrW(hw, GWL_STYLE);
        const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        if ((ex & WS_EX_TOOLWINDOW) && !(style & WS_VISIBLE)) return TRUE;

        const bool iconic = (IsIconic(hw) != FALSE);
        RECT rc{};
        if (iconic) {
            // Minimized windows report 160x28 from GetWindowRect; validate their restored normal rect instead.
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp);
            if (!GetWindowPlacement(hw, &wp) ||
                (wp.rcNormalPosition.right - wp.rcNormalPosition.left) < 120 ||
                (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) < 80) {
                return TRUE;
            }
        } else if (!GetWindowRect(hw, &rc) || (rc.right - rc.left) < 120 || (rc.bottom - rc.top) < 80) {
            return TRUE;
        }

        wchar_t title[128]{};
        const int tlen = GetWindowTextW(hw, title, 128);
        if (tlen <= 0 && !visible) return TRUE;

        wchar_t cls[128]{};
        GetClassNameW(hw, cls, 128);
        if (std::wcsncmp(cls, L"StageDeck", 9) == 0) return TRUE;

        if (!exactPid) {
            bool exeMatch = false;
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, wpid);
            if (hp) {
                wchar_t buf[512]{};
                DWORD len = static_cast<DWORD>(std::size(buf));
                if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
                    if (fileNameOnlyLower(std::wstring(buf, len)) == c->exeNameLower) {
                        exeMatch = true;
                    }
                }
                CloseHandle(hp);
            }
            if (!exeMatch) return TRUE;
        }

        if (exactPid) {
            if (visible) {
                c->bestPidVisible = hw;
                return FALSE;
            }
            if (!c->bestPidAny) c->bestPidAny = hw;
        } else {
            if (visible && !c->bestExeVisible) c->bestExeVisible = hw;
            if (!visible && !c->bestExeAny) c->bestExeAny = hw;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.bestPidVisible) return ctx.bestPidVisible;
    if (ctx.bestExeVisible) return ctx.bestExeVisible;
    if (ctx.bestPidAny) return ctx.bestPidAny;
    return ctx.bestExeAny;
}

} // namespace

bool TrayBridge::isSystemOrExcludedTrayExe(
    const std::wstring& exePathLower,
    const std::wstring& exeNameLower,
    const std::wstring& tooltip) noexcept {
    if (exeNameLower.empty()) return true;

    static constexpr const wchar_t* kExcludedNames[] = {
        L"stagedeck.exe",
        L"stagedecktest.exe",
        L"stagedeckwatchdog.exe",
        L"stagedeckwatchdogtest.exe",
        L"explorer.exe",
        L"securityhealthsystray.exe",
        L"monotificationux.exe",
        L"sihost.exe",
        L"searchhost.exe",
        L"searchapp.exe",
        L"startmenuexperiencehost.exe",
        L"shellexperiencehost.exe",
        L"textinputhost.exe",
        L"ctfmon.exe",
        L"lockapp.exe",
        L"dwm.exe",
        L"audiodg.exe",
        L"svchost.exe",
        L"runtimebroker.exe",
        L"applicationframehost.exe",
        L"systemsettings.exe",
        L"smartscreen.exe",
        L"taskmgr.exe",
        L"cmd.exe",
        L"conhost.exe",
        L"dllhost.exe",
        L"spoolsv.exe",
        L"winlogon.exe",
        L"csrss.exe",
        L"lsass.exe",
        L"services.exe",
        L"widgetservice.exe",
        L"widgets.exe",
        L"phoneexperiencehost.exe",
        L"screenclippinghost.exe",
        L"gamebar.exe",
        L"gamebarpresencewriter.exe",
        L"onedrivestandaloneupdater.exe",
        L"msedgewebview2.exe",
        L"crashpad_handler.exe",
    };
    for (const wchar_t* ex : kExcludedNames) {
        if (exeNameLower == ex) return true;
    }

    if (exeNameLower == L"powershell.exe" || exeNameLower == L"pwsh.exe") {
        // Keep genuine PowerShell-hosted tray utilities that advertise a tooltip (e.g. "AI Usage"), drop bare shells.
        if (tooltip.empty()) return true;
    }

    if (exePathLower.find(L"\\windows\\system32\\") != std::wstring::npos ||
        exePathLower.find(L"\\windows\\syswow64\\") != std::wstring::npos ||
        exePathLower.find(L"\\windows\\systemapps\\") != std::wstring::npos ||
        exePathLower.find(L"\\windows\\immersivecontrolpanel\\") != std::wstring::npos) {
        return true;
    }
    return false;
}

std::wstring TrayBridge::expandKnownFolderExePath(const std::wstring& rawPath) const {
    if (rawPath.empty()) return {};
    std::wstring expanded = rawPath;

    if (rawPath.size() >= 38 && rawPath[0] == L'{') {
        const size_t closePos = rawPath.find(L'}');
        if (closePos != std::wstring::npos && closePos <= 40) {
            const std::wstring guidStr = rawPath.substr(0, closePos + 1);
            KNOWNFOLDERID kfid{};
            if (SUCCEEDED(CLSIDFromString(guidStr.c_str(), &kfid))) {
                PWSTR base = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(kfid, 0, nullptr, &base)) && base) {
                    std::wstring rest = rawPath.substr(closePos + 1);
                    if (!rest.empty() && rest[0] == L'\\') rest.erase(0, 1);
                    expanded = (std::filesystem::path(base) / rest).wstring();
                    CoTaskMemFree(base);
                }
            }
        }
    }

    if (expanded.find(L'%') != std::wstring::npos) {
        wchar_t buf[1024]{};
        const DWORD n = ExpandEnvironmentStringsW(expanded.c_str(), buf, static_cast<DWORD>(std::size(buf)));
        if (n > 0 && n < std::size(buf)) {
            expanded.assign(buf);
        }
    }
    return expanded;
}

std::shared_ptr<const PreviewPixels> TrayBridge::decodePngBytesPremul(
    IWICImagingFactory* wic,
    const uint8_t* data,
    size_t len) const {
    if (!wic || !data || len < 16) return nullptr;

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!hMem) return nullptr;
    void* locked = GlobalLock(hMem);
    if (!locked) {
        GlobalFree(hMem);
        return nullptr;
    }
    std::memcpy(locked, data, len);
    GlobalUnlock(hMem);

    ComPtr<IStream> stm;
    if (FAILED(CreateStreamOnHGlobal(hMem, TRUE, &stm)) || !stm) {
        GlobalFree(hMem);
        return nullptr;
    }

    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromStream(stm.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec)) || !dec) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) {
        return nullptr;
    }
    return premulWicBitmapToPreviewPixels(wic, frame.Get());
}

std::shared_ptr<const PreviewPixels> TrayBridge::extractIconFallbackPremul(
    IWICImagingFactory* wic,
    const std::wstring& exePath) const {
    std::shared_ptr<const PreviewPixels> out;
    if (!wic || exePath.empty()) return out;

    HICON hIcon = nullptr;
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(exePath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
        hIcon = sfi.hIcon;
    } else {
        UINT iconId = 0;
        if (PrivateExtractIconsW(exePath.c_str(), 0, 48, 48, &hIcon, &iconId, 1, 0) == 0) {
            hIcon = nullptr;
        }
    }
    if (!hIcon) return out;

    ComPtr<IWICBitmap> bmp;
    if (SUCCEEDED(wic->CreateBitmapFromHICON(hIcon, &bmp)) && bmp) {
        out = premulWicBitmapToPreviewPixels(wic, bmp.Get());
    }
    DestroyIcon(hIcon);
    return out;
}

std::wstring TrayBridge::queryFriendlyDescription(const std::wstring& exePath) const {
    if (exePath.empty()) return {};
    const std::wstring key = toLowerCopy(exePath);
    if (auto it = descCache_.find(key); it != descCache_.end()) {
        return it->second;
    }

    std::wstring result;
    DWORD dummy = 0;
    const DWORD sz = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
    if (sz > 0 && sz <= 2u * 1024u * 1024u) {
        std::vector<uint8_t> buf(sz);
        if (GetFileVersionInfoW(exePath.c_str(), 0, sz, buf.data())) {
            struct LangCodePage { WORD lang; WORD cp; };
            LangCodePage* tr = nullptr;
            UINT trBytes = 0;
            if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&tr), &trBytes) &&
                tr && trBytes >= sizeof(LangCodePage)) {
                wchar_t subBlock[128]{};
                std::swprintf(subBlock, std::size(subBlock), L"\\StringFileInfo\\%04x%04x\\FileDescription",
                    tr[0].lang, tr[0].cp);
                LPWSTR val = nullptr;
                UINT valLen = 0;
                if (VerQueryValueW(buf.data(), subBlock, reinterpret_cast<LPVOID*>(&val), &valLen) && val && valLen > 1) {
                    std::wstring s(val);
                    while (!s.empty() && s.back() == L'\0') s.pop_back();
                    if (!s.empty() && s.size() <= 40) result = std::move(s);
                }
            }
        }
    }

    if (descCache_.size() > 256) descCache_.clear();
    descCache_.emplace(key, result);
    return result;
}

void TrayBridge::setHiddenAppIds(std::unordered_set<std::wstring> hiddenIds) {
    hiddenIds_ = std::move(hiddenIds);
}

void TrayBridge::hideApp(const std::wstring& appId) {
    if (!appId.empty()) hiddenIds_.insert(appId);
}

bool TrayBridge::refresh(bool testIsolatedMode) {
    if (testIsolatedMode) {
        const bool hadApps = !apps_.empty();
        apps_.clear();
        lastListHash_ = 0;
        return hadApps;
    }

    const auto liveProcs = snapshotLiveProcesses();
    // Build PID -> fileLower map so for multi-process apps (Electron/Chromium/etc.) we prefer the root/parent process
    // whose parent is NOT the same executable rather than an arbitrary renderer child PID.
    std::unordered_map<uint32_t, std::wstring> pidToFile;
    pidToFile.reserve(liveProcs.size());
    for (const auto& p : liveProcs) {
        pidToFile.emplace(p.pid, p.fileLower);
    }
    auto isRootProc = [&](const LiveProcInfo& p) -> bool {
        auto it = pidToFile.find(p.parentPid);
        return it == pidToFile.end() || it->second != p.fileLower;
    };
    auto preferProc = [&](const LiveProcInfo* cur, const LiveProcInfo& cand) -> bool {
        if (!cur) return true;
        const bool curRoot = isRootProc(*cur);
        const bool candRoot = isRootProc(cand);
        if (candRoot != curRoot) return candRoot;
        const bool curHasPath = !cur->path.empty();
        const bool candHasPath = !cand.path.empty();
        if (candHasPath != curHasPath) return candHasPath;
        return cand.pid < cur->pid;
    };
    std::unordered_map<std::wstring, const LiveProcInfo*> byFullPath;
    std::unordered_map<std::wstring, const LiveProcInfo*> byFileName;
    byFullPath.reserve(liveProcs.size());
    byFileName.reserve(liveProcs.size());
    for (const auto& p : liveProcs) {
        if (!p.pathLower.empty()) {
            auto& slot = byFullPath[p.pathLower];
            if (preferProc(slot, p)) slot = &p;
        }
        auto& fslot = byFileName[p.fileLower];
        if (preferProc(fslot, p)) fslot = &p;
    }

    HKEY hRoot = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hRoot) != ERROR_SUCCESS) {
        return false;
    }

    struct Candidate {
        TrayAppRecord rec;
        uint64_t writeTime = 0;
        uint64_t iconSig = 0;
        std::vector<uint8_t> rawPng;
    };
    std::unordered_map<std::wstring, Candidate> bestByExe;

    wchar_t subName[256]{};
    DWORD idx = 0;
    for (;; ++idx) {
        DWORD nameLen = static_cast<DWORD>(std::size(subName));
        if (RegEnumKeyExW(hRoot, idx, subName, &nameLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hRoot, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;

        auto readSz = [&](const wchar_t* valName) -> std::wstring {
            DWORD type = 0, bytes = 0;
            if (RegQueryValueExW(hSub, valName, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
                (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
                return {};
            }
            std::wstring out(bytes / sizeof(wchar_t), L'\0');
            if (RegQueryValueExW(hSub, valName, nullptr, &type, reinterpret_cast<LPBYTE>(out.data()), &bytes) != ERROR_SUCCESS) {
                return {};
            }
            while (!out.empty() && out.back() == L'\0') out.pop_back();
            return out;
        };

        // Read cheap metadata and filter excluded / dead / hidden processes BEFORE reading 512 KB IconSnapshot!
        const std::wstring rawExe = readSz(L"ExecutablePath");
        if (rawExe.empty()) {
            RegCloseKey(hSub);
            continue;
        }

        std::wstring tip = readSz(L"InitialTooltip");
        for (wchar_t& ch : tip) {
            if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
        }
        while (!tip.empty() && tip.front() == L' ') tip.erase(0, 1);
        while (!tip.empty() && tip.back() == L' ') tip.pop_back();

        std::wstring expandedExe = expandKnownFolderExePath(rawExe);
        std::wstring exeLower = toLowerCopy(expandedExe);
        std::wstring fileLower = fileNameOnlyLower(exeLower);

        if (isSystemOrExcludedTrayExe(exeLower, fileLower, tip)) {
            RegCloseKey(hSub);
            continue;
        }

        const LiveProcInfo* live = nullptr;
        if (auto it = byFullPath.find(exeLower); it != byFullPath.end()) {
            live = it->second;
        } else if (auto it2 = byFileName.find(fileLower); it2 != byFileName.end()) {
            live = it2->second;
            if (!live->path.empty()) {
                expandedExe = live->path;
                exeLower = live->pathLower;
            }
        }
        if (!live) {
            RegCloseKey(hSub);
            continue;
        }

        const std::wstring stableId = fileLower;
        if (hiddenIds_.find(stableId) != hiddenIds_.end()) {
            RegCloseKey(hSub);
            continue;
        }

        FILETIME ftWrite{};
        RegQueryInfoKeyW(hSub, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &ftWrite);
        const uint64_t writeU64 = (static_cast<uint64_t>(ftWrite.dwHighDateTime) << 32) | ftWrite.dwLowDateTime;

        DWORD isPromoted = 0;
        DWORD promSz = sizeof(isPromoted);
        RegQueryValueExW(hSub, L"IsPromoted", nullptr, nullptr, reinterpret_cast<LPBYTE>(&isPromoted), &promSz);
        DWORD uid = 0;
        DWORD uidSz = sizeof(uid);
        RegQueryValueExW(hSub, L"UID", nullptr, nullptr, reinterpret_cast<LPBYTE>(&uid), &uidSz);

        std::vector<uint8_t> snapBytes;
        DWORD snapType = 0, snapSize = 0;
        if (RegQueryValueExW(hSub, L"IconSnapshot", nullptr, &snapType, nullptr, &snapSize) == ERROR_SUCCESS &&
            snapType == REG_BINARY && snapSize > 16 && snapSize <= 512u * 1024u) {
            snapBytes.resize(snapSize);
            if (RegQueryValueExW(hSub, L"IconSnapshot", nullptr, &snapType, snapBytes.data(), &snapSize) != ERROR_SUCCESS) {
                snapBytes.clear();
            }
        }
        RegCloseKey(hSub);

        Candidate cand{};
        cand.rec.id = stableId;
        cand.rec.regSubKey = subName;
        cand.rec.exePath = expandedExe;
        cand.rec.exeNameLower = fileLower;
        cand.rec.pid = live->pid;
        cand.rec.trayUid = uid;
        cand.rec.isPromotedInTaskbar = (isPromoted != 0);
        cand.rec.tooltip = tip;
        cand.writeTime = writeU64;
        cand.iconSig = snapBytes.empty() ? 0 : fnv1a64(snapBytes.data(), snapBytes.size(), snapBytes.size());
        cand.rawPng = std::move(snapBytes);

        auto itPrev = bestByExe.find(stableId);
        if (itPrev == bestByExe.end()) {
            bestByExe.emplace(stableId, std::move(cand));
        } else {
            const bool prevHasSnap = !itPrev->second.rawPng.empty();
            const bool curHasSnap = !cand.rawPng.empty();
            const bool curPromoted = cand.rec.isPromotedInTaskbar;
            const bool prevPromoted = itPrev->second.rec.isPromotedInTaskbar;
            if ((curHasSnap && !prevHasSnap) ||
                (curHasSnap == prevHasSnap && curPromoted && !prevPromoted) ||
                (curHasSnap == prevHasSnap && curPromoted == prevPromoted && cand.writeTime > itPrev->second.writeTime)) {
                if (cand.rec.tooltip.empty()) cand.rec.tooltip = itPrev->second.rec.tooltip;
                bestByExe[stableId] = std::move(cand);
            } else if (itPrev->second.rec.tooltip.empty() && !cand.rec.tooltip.empty()) {
                itPrev->second.rec.tooltip = cand.rec.tooltip;
            }
        }
    }
    RegCloseKey(hRoot);

    ComPtr<IWICImagingFactory> sharedWic;
    auto ensureWic = [&]() -> IWICImagingFactory* {
        if (!sharedWic) {
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sharedWic));
        }
        return sharedWic.Get();
    };

    std::vector<TrayAppRecord> nextApps;
    nextApps.reserve(bestByExe.size());
    for (auto& [key, cand] : bestByExe) {
        auto itCache = iconCache_.find(key);
        const uint64_t sig = (cand.iconSig != 0) ? cand.iconSig : fnv1a64(cand.rec.exePath.data(), cand.rec.exePath.size() * sizeof(wchar_t));
        if (itCache != iconCache_.end() && itCache->second.signature == sig &&
            itCache->second.image && !itCache->second.image->bgra.empty()) {
            cand.rec.icon = itCache->second.image;
        } else if (IWICImagingFactory* wic = ensureWic()) {
            auto img = !cand.rawPng.empty()
                ? decodePngBytesPremul(wic, cand.rawPng.data(), cand.rawPng.size())
                : nullptr;
            if (!img || img->bgra.empty()) {
                img = extractIconFallbackPremul(wic, cand.rec.exePath);
            }
            if (img && !img->bgra.empty()) {
                iconCache_[key] = CachedIcon{ sig, img };
                cand.rec.icon = std::move(img);
            }
        }
        if (cand.rec.displayName.empty()) {
            cand.rec.displayName = queryFriendlyDescription(cand.rec.exePath);
            if (cand.rec.displayName.empty()) {
                cand.rec.displayName = !cand.rec.tooltip.empty() ? cand.rec.tooltip : stemDisplayCase(cand.rec.exePath);
            }
        }
        if (cand.rec.tooltip.empty()) cand.rec.tooltip = cand.rec.displayName;
        nextApps.push_back(std::move(cand.rec));
    }

    if (iconCache_.size() > 128) {
        for (auto it = iconCache_.begin(); it != iconCache_.end();) {
            if (bestByExe.find(it->first) == bestByExe.end()) {
                it = iconCache_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::sort(nextApps.begin(), nextApps.end(), [](const TrayAppRecord& a, const TrayAppRecord& b) {
        if (a.isPromotedInTaskbar != b.isPromotedInTaskbar) {
            return a.isPromotedInTaskbar < b.isPromotedInTaskbar; // Drawer apps first cleanly, stable order
        }
        return toLowerCopy(a.displayName) < toLowerCopy(b.displayName);
    });

    uint64_t nextHash = 14695981039346656037ULL;
    for (const auto& a : nextApps) {
        nextHash = fnv1a64(a.id.data(), a.id.size() * sizeof(wchar_t), nextHash);
        nextHash = fnv1a64(&a.pid, sizeof(a.pid), nextHash);
        nextHash = fnv1a64(a.tooltip.data(), a.tooltip.size() * sizeof(wchar_t), nextHash);
        const uint64_t validIcon = (a.icon && !a.icon->bgra.empty()) ? 1 : 0;
        nextHash = fnv1a64(&validIcon, sizeof(validIcon), nextHash);
        const uint8_t prom = a.isPromotedInTaskbar ? 1 : 0;
        nextHash = fnv1a64(&prom, sizeof(prom), nextHash);
    }

    const bool changed = (nextHash != lastListHash_) || (nextApps.size() != apps_.size());
    apps_ = std::move(nextApps);
    lastListHash_ = nextHash;
    return changed;
}

void TrayBridge::applyExternalSnapshot(std::vector<TrayAppRecord> apps) {
    if (!hiddenIds_.empty()) {
        apps.erase(
            std::remove_if(apps.begin(), apps.end(), [&](const TrayAppRecord& a) {
                return hiddenIds_.find(a.id) != hiddenIds_.end();
            }),
            apps.end());
    }
    apps_ = std::move(apps);
}

bool TrayBridge::activateApp(const TrayAppRecord& app, const ActivateWindowCallback& onActivateManaged) {
    if (onActivateManaged && onActivateManaged(app.pid, app.exePath)) {
        return true;
    }

    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationElement> btn;
    if (findLiveUiaTrayButton(app, uia, btn) && btn) {
        ComPtr<IUIAutomationInvokePattern> invoke;
        if (SUCCEEDED(btn->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&invoke))) && invoke) {
            if (SUCCEEDED(invoke->Invoke())) {
                return true;
            }
        }
    }

    if (HWND mainHw = findMainWindowForApp(app.pid, app.exeNameLower)) {
        AllowSetForegroundWindow(app.pid);
        if (IsIconic(mainHw)) ShowWindow(mainHw, SW_RESTORE);
        else ShowWindow(mainHw, SW_SHOW);
        SetForegroundWindow(mainHw);
        return true;
    }

    std::error_code exeEc;
    if (!app.exePath.empty() && std::filesystem::exists(app.exePath, exeEc) && !exeEc) {
        AllowSetForegroundWindow(app.pid);
        const HINSTANCE rc = ShellExecuteW(nullptr, L"open", app.exePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<intptr_t>(rc) > 32;
    }
    return false;
}

bool TrayBridge::tryShowNativeContextMenu(const TrayAppRecord& app) {
    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationElement> btn;
    if (!findLiveUiaTrayButton(app, uia, btn) || !btn) {
        return false;
    }
    ComPtr<IUIAutomationElement3> el3;
    if (SUCCEEDED(btn.As(&el3)) && el3) {
        if (SUCCEEDED(el3->ShowContextMenu())) {
            return true;
        }
    }
    return false;
}

bool TrayBridge::openAppFolder(const TrayAppRecord& app) const {
    if (app.exePath.empty()) return false;
    std::wstring args = L"/select,\"" + app.exePath + L"\"";
    const HINSTANCE rc = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(rc) > 32;
}

bool TrayBridge::setTaskbarPromoted(const TrayAppRecord& app, bool promoted) {
    if (app.regSubKey.empty()) return false;
    const std::wstring subPath = L"Control Panel\\NotifyIconSettings\\" + app.regSubKey;
    HKEY hSub = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, subPath.c_str(), 0, KEY_SET_VALUE, &hSub) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD val = promoted ? 1u : 0u;
    const LSTATUS st = RegSetValueExW(hSub, L"IsPromoted", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    RegCloseKey(hSub);
    return st == ERROR_SUCCESS;
}

bool TrayBridge::closeBackgroundProcess(const TrayAppRecord& app) {
    if (app.pid <= 4) return false;
    if (HWND hw = findMainWindowForApp(app.pid, app.exeNameLower)) {
        PostMessageW(hw, WM_CLOSE, 0, 0);
        return true;
    }
    struct PidCloseCtx {
        uint32_t pid;
        bool posted;
    } ctx{ app.pid, false };
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<PidCloseCtx*>(lp);
        DWORD wpid = 0;
        GetWindowThreadProcessId(hw, &wpid);
        if (wpid == c->pid) {
            PostMessageW(hw, WM_CLOSE, 0, 0);
            c->posted = true;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.posted) return true;

    HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, app.pid);
    if (!hp) return false;
    const BOOL ok = TerminateProcess(hp, 0);
    CloseHandle(hp);
    return ok != FALSE;
}

} // namespace stagedeck::visual
