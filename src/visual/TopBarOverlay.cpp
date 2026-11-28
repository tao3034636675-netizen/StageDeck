#include "visual/TopBarOverlay.h"

#include "common/Logger.h"
#include "visual/LiquidGlassSurface.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <highlevelmonitorconfigurationapi.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <imm.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <oleauto.h>
#include <physicalmonitorenumerationapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wbemidl.h>
#include <wincodec.h>
#include <winver.h>
#include <wlanapi.h>
#include <bluetoothapis.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

namespace stagedeck::visual {
namespace {

constexpr wchar_t kTopBarClassName[] = L"StageDeckTopBarOverlay";
constexpr wchar_t kTopBarPopupClassName[] = L"StageDeckTopBarPopupOverlay";
constexpr UINT_PTR kTimerTopBarPoll = 1;
constexpr UINT kTopBarPollIntervalMs = 950;
constexpr UINT_PTR kTimerFullscreenWatch = 2;
constexpr UINT kFullscreenWatchIntervalMs = 120;
constexpr UINT_PTR kTimerPopupOutsideWatch = 3;
constexpr UINT kPopupOutsideWatchIntervalMs = 36;
constexpr UINT kMsgAppBarCallback = WM_APP + 61;
constexpr UINT kMsgAsyncMetricsReady = WM_APP + 62;
constexpr UINT kMsgPopupAnimTick = WM_APP + 63;
constexpr UINT kMsgPopupDelayTick = WM_APP + 64;
constexpr UINT kMsgPopupBackdropFrame = WM_APP + 65;
constexpr CLSID kClsidDesktopWallpaper = { 0xC2CF3110, 0x460E, 0x4FC1, { 0xB9, 0xD0, 0x8A, 0x1C, 0x0C, 0x9C, 0xC4, 0xBD } };
constexpr CLSID kClsidWicImagingFactory = { 0xCACAF262, 0x9370, 0x4615, { 0xA1, 0x3B, 0x9F, 0x55, 0x39, 0xDA, 0x4C, 0x0A } };
constexpr GUID kWic32BppBgra = { 0x6FDDC324, 0x4E03, 0x4BFE, { 0xB1, 0x85, 0x3D, 0x77, 0x76, 0x8D, 0xC9, 0x0F } };
constexpr CLSID kClsidPolicyConfigClient = { 0x870AF99C, 0x171D, 0x4F9E, { 0xAF, 0x0D, 0xE6, 0x3D, 0xF4, 0x0C, 0x2B, 0xC9 } };
constexpr CLSID kClsidWbemLocator = { 0x4590F811, 0x1D3A, 0x11D0, { 0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24 } };
constexpr IID kIidWbemLocator = { 0xDC12A687, 0x737F, 0x11CF, { 0x88, 0x4D, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24 } };

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(LPCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(LPCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(LPCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(LPCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(LPCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(LPCWSTR, BOOL, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(LPCWSTR, BOOL, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(LPCWSTR wszDeviceId, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(LPCWSTR, INT) = 0;
};

uint64_t fileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

std::atomic<bool> g_mediaPlayingState{ false };

template <typename AsyncOp>
bool waitAsyncOpWithTimeout(const AsyncOp& op, DWORD timeoutMs) {
    if (!op) return false;
    struct WaitState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
    };
    auto st = std::make_shared<WaitState>();
    try {
        op.Completed([st](auto&&, winrt::Windows::Foundation::AsyncStatus) {
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->done = true;
            }
            st->cv.notify_one();
        });
    } catch (...) {
        return false;
    }
    std::unique_lock<std::mutex> lk(st->mu);
    if (st->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() { return st->done; })) {
        try {
            return op.Status() == winrt::Windows::Foundation::AsyncStatus::Completed;
        } catch (...) {
            return false;
        }
    }
    try {
        op.Cancel();
    } catch (...) {
    }
    return false;
}

// Single persistent WinRT MTA GSMTC coordinator:
// - Eliminates synchronous RequestAsync().get() stalls inside metricsThread_ and shutdown joins
// - Eliminates unbounded std::thread(...).detach() thread spawning
// - Applies exponential timeout backoff (5s..120s) when NPSMSvc ALPC RPC hangs
class GsmtcCoordinator {
public:
    static GsmtcCoordinator& instance() {
        static GsmtcCoordinator* s = new GsmtcCoordinator();
        return *s;
    }

    void setNotifyTarget(HWND barHwnd) {
        std::lock_guard<std::mutex> lk(mu_);
        notifyBar_ = barHwnd;
    }

    void requestRefreshIfDue(bool urgent) {
        const ULONGLONG now = GetTickCount64();
        bool wake = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!started_) ensureWorkerLocked();
            if (inCall_) return;
            if (!urgent && now < backoffUntilMs_) return;
            const ULONGLONG minInterval = urgent ? 300ull : 2000ull;
            if (!urgent && (now - lastAttemptTickMs_) < minInterval) return;
            if (!pendingRefresh_) {
                pendingRefresh_ = true;
                wake = true;
            }
        }
        if (wake) cv_.notify_one();
    }

    void requestPauseIfPlaying() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!started_) ensureWorkerLocked();
            pendingPauseIfPlaying_ = true;
        }
        cv_.notify_one();
    }

    void requestAction(core::TopBarActionId action) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!started_) ensureWorkerLocked();
            backoffUntilMs_ = 0;
            pendingAction_ = action;
        }
        cv_.notify_one();
    }

private:
    GsmtcCoordinator() = default;

    void ensureWorkerLocked() {
        if (started_) return;
        started_ = true;
        worker_ = std::thread([this]() { workerLoop(); });
    }

    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager acquireManager(
        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager& cachedMgr) {
        if (cachedMgr) return cachedMgr;
        const ULONGLONG now = GetTickCount64();
        ULONGLONG bo = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            bo = backoffUntilMs_;
        }
        if (now < bo) return nullptr;

        try {
            auto op = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
            if (waitAsyncOpWithTimeout(op, 1500)) {
                cachedMgr = op.GetResults();
                std::lock_guard<std::mutex> lk(mu_);
                consecutiveTimeouts_ = 0;
                backoffUntilMs_ = 0;
                return cachedMgr;
            }
            std::lock_guard<std::mutex> lk(mu_);
            ++consecutiveTimeouts_;
            const int shift = std::min(consecutiveTimeouts_ - 1, 5);
            const ULONGLONG backoffMs = std::min<ULONGLONG>(120000ull, 5000ull << shift);
            backoffUntilMs_ = GetTickCount64() + backoffMs;
            if (consecutiveTimeouts_ == 1 || consecutiveTimeouts_ == 3 || (consecutiveTimeouts_ % 10) == 0) {
                SD_LOG_WARN("topbar", "GSMTC RequestAsync timed out (count=%d, backoff=%llums); backing off",
                    consecutiveTimeouts_, static_cast<unsigned long long>(backoffMs));
            }
        } catch (...) {
            std::lock_guard<std::mutex> lk(mu_);
            ++consecutiveTimeouts_;
            backoffUntilMs_ = GetTickCount64() + 15000ull;
        }
        return nullptr;
    }

    void workerLoop() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (...) {
        }
        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager cachedMgr{ nullptr };

        for (;;) {
            bool doRefresh = false;
            bool doPause = false;
            std::optional<core::TopBarActionId> action;
            HWND notifyHwnd = nullptr;
            {
                std::unique_lock<std::mutex> lk(mu_);
                inCall_ = false;
                cv_.wait(lk, [&]() {
                    return pendingRefresh_ || pendingPauseIfPlaying_ || pendingAction_.has_value();
                });
                doRefresh = pendingRefresh_;
                doPause = pendingPauseIfPlaying_;
                action = pendingAction_;
                pendingRefresh_ = false;
                pendingPauseIfPlaying_ = false;
                pendingAction_.reset();
                lastAttemptTickMs_ = GetTickCount64();
                notifyHwnd = notifyBar_;
                inCall_ = true;
            }

            const bool prevPlaying = g_mediaPlayingState.load(std::memory_order_acquire);
            bool nextPlaying = prevPlaying;
            bool updatedState = false;

            auto mgr = acquireManager(cachedMgr);
            if (!mgr) {
                nextPlaying = false;
                updatedState = true;
            } else {
                try {
                    auto session = mgr.GetCurrentSession();
                    if (!session) {
                        nextPlaying = false;
                        updatedState = true;
                    } else {
                        if (doPause) {
                            auto pb = session.GetPlaybackInfo();
                            if (pb && pb.PlaybackStatus() ==
                                winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) {
                                waitAsyncOpWithTimeout(session.TryPauseAsync(), 1500);
                            }
                        }
                        if (action.has_value()) {
                            if (*action == core::TopBarActionId::MediaPrev) {
                                waitAsyncOpWithTimeout(session.TrySkipPreviousAsync(), 1500);
                            } else if (*action == core::TopBarActionId::MediaPlayPause) {
                                waitAsyncOpWithTimeout(session.TryTogglePlayPauseAsync(), 1500);
                            } else if (*action == core::TopBarActionId::MediaNext) {
                                waitAsyncOpWithTimeout(session.TrySkipNextAsync(), 1500);
                            }
                        }
                        if (doRefresh || doPause || action.has_value()) {
                            if (auto pb = session.GetPlaybackInfo()) {
                                nextPlaying = (pb.PlaybackStatus() ==
                                    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                            } else {
                                nextPlaying = false;
                            }
                            updatedState = true;
                        }
                    }
                } catch (...) {
                    cachedMgr = nullptr;
                    nextPlaying = false;
                    updatedState = true;
                }
            }

            if (updatedState) {
                g_mediaPlayingState.store(nextPlaying, std::memory_order_release);
                if (nextPlaying != prevPlaying && notifyHwnd && IsWindow(notifyHwnd)) {
                    PostMessageW(notifyHwnd, kMsgAsyncMetricsReady, 0, 0);
                }
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    bool started_ = false;
    bool inCall_ = false;
    bool pendingRefresh_ = false;
    bool pendingPauseIfPlaying_ = false;
    std::optional<core::TopBarActionId> pendingAction_;
    ULONGLONG lastAttemptTickMs_ = 0;
    ULONGLONG backoffUntilMs_ = 0;
    int consecutiveTimeouts_ = 0;
    HWND notifyBar_ = nullptr;
};

void pauseGsmtcIfPlaying() {
    GsmtcCoordinator::instance().requestPauseIfPlaying();
}

void triggerGsmtcAction(core::TopBarActionId action) {
    GsmtcCoordinator::instance().requestAction(action);
}

bool queryHibernateSupported() noexcept {
    static HMODULE hMod = LoadLibraryW(L"powrprof.dll");
    if (!hMod) return false;
    using PFN_GetPwrCaps = BOOLEAN(WINAPI*)(PSYSTEM_POWER_CAPABILITIES);
    static auto pFn = reinterpret_cast<PFN_GetPwrCaps>(GetProcAddress(hMod, "GetPwrCapabilities"));
    if (!pFn) return false;
    SYSTEM_POWER_CAPABILITIES spc{};
    return pFn(&spc) && spc.HiberFilePresent && spc.SystemS4;
}

void executeHibernateSuspend(bool hibernate) {
    static HMODULE hMod = LoadLibraryW(L"powrprof.dll");
    if (!hMod) return;
    using PFN_SetSuspendState = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
    static auto pFn = reinterpret_cast<PFN_SetSuspendState>(GetProcAddress(hMod, "SetSuspendState"));
    if (pFn) pFn(hibernate ? TRUE : FALSE, FALSE, FALSE);
}

void probeWifiSnapshot(core::TopBarMetrics& m, bool includeNetworks) {
    static HMODULE hWlan = LoadLibraryW(L"wlanapi.dll");
    if (!hWlan) { m.hasWifi = false; return; }
    using PFN_WlanOpenHandle = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
    using PFN_WlanCloseHandle = DWORD(WINAPI*)(HANDLE, PVOID);
    using PFN_WlanEnumInterfaces = DWORD(WINAPI*)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*);
    using PFN_WlanQueryInterface = DWORD(WINAPI*)(HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID, PDWORD, PVOID*, PWLAN_OPCODE_VALUE_TYPE);
    using PFN_WlanGetAvailableNetworkList = DWORD(WINAPI*)(HANDLE, const GUID*, DWORD, PVOID, PWLAN_AVAILABLE_NETWORK_LIST*);
    using PFN_WlanFreeMemory = VOID(WINAPI*)(PVOID);
    static auto pOpen = reinterpret_cast<PFN_WlanOpenHandle>(GetProcAddress(hWlan, "WlanOpenHandle"));
    static auto pClose = reinterpret_cast<PFN_WlanCloseHandle>(GetProcAddress(hWlan, "WlanCloseHandle"));
    static auto pEnum = reinterpret_cast<PFN_WlanEnumInterfaces>(GetProcAddress(hWlan, "WlanEnumInterfaces"));
    static auto pQuery = reinterpret_cast<PFN_WlanQueryInterface>(GetProcAddress(hWlan, "WlanQueryInterface"));
    static auto pAvail = reinterpret_cast<PFN_WlanGetAvailableNetworkList>(GetProcAddress(hWlan, "WlanGetAvailableNetworkList"));
    static auto pFree = reinterpret_cast<PFN_WlanFreeMemory>(GetProcAddress(hWlan, "WlanFreeMemory"));
    if (!pOpen || !pClose || !pEnum || !pQuery || !pAvail || !pFree) { m.hasWifi = false; return; }

    DWORD neg = 0;
    HANDLE client = nullptr;
    if (pOpen(2, nullptr, &neg, &client) != ERROR_SUCCESS || !client) {
        m.hasWifi = false;
        return;
    }
    PWLAN_INTERFACE_INFO_LIST ifList = nullptr;
    if (pEnum(client, nullptr, &ifList) != ERROR_SUCCESS || !ifList || ifList->dwNumberOfItems == 0) {
        if (ifList) pFree(ifList);
        pClose(client, nullptr);
        m.hasWifi = false;
        return;
    }
    m.hasWifi = true;
    m.wifiConnected = false;
    m.wifiSsid.clear();
    m.wifiSignalPercent = 0;

    // Pick the connected WLAN interface if multiple adapters exist (e.g. onboard + USB/virtual),
    // otherwise prefer the first ready interface before falling back to index 0.
    DWORD chosenIdx = 0;
    bool foundConnected = false;
    bool foundReady = false;
    for (DWORD idx = 0; idx < ifList->dwNumberOfItems; ++idx) {
        const auto st = ifList->InterfaceInfo[idx].isState;
        if (st == wlan_interface_state_connected) {
            chosenIdx = idx;
            foundConnected = true;
            break;
        }
        if (!foundReady && st != wlan_interface_state_not_ready) {
            chosenIdx = idx;
            foundReady = true;
        }
    }
    const GUID ifGuid = ifList->InterfaceInfo[chosenIdx].InterfaceGuid;
    if (foundConnected || ifList->InterfaceInfo[chosenIdx].isState == wlan_interface_state_connected) {
        DWORD sz = 0;
        PWLAN_CONNECTION_ATTRIBUTES conn = nullptr;
        if (pQuery(client, &ifGuid, wlan_intf_opcode_current_connection, nullptr, &sz,
                reinterpret_cast<PVOID*>(&conn), nullptr) == ERROR_SUCCESS && conn) {
            m.wifiConnected = true;
            const auto& ssid = conn->wlanAssociationAttributes.dot11Ssid;
            int wLen = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(ssid.ucSSID),
                static_cast<int>(ssid.uSSIDLength), nullptr, 0);
            if (wLen > 0) {
                m.wifiSsid.resize(static_cast<size_t>(wLen));
                MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(ssid.ucSSID),
                    static_cast<int>(ssid.uSSIDLength), m.wifiSsid.data(), wLen);
            }
            m.wifiSignalPercent = static_cast<int>(conn->wlanAssociationAttributes.wlanSignalQuality);
            pFree(conn);
        }
    }
    if (includeNetworks) {
        m.wifiNetworks.clear();
        PWLAN_AVAILABLE_NETWORK_LIST netList = nullptr;
        if (pAvail(client, &ifGuid, 0, nullptr, &netList) == ERROR_SUCCESS && netList) {
            for (DWORD i = 0; i < netList->dwNumberOfItems; ++i) {
                const WLAN_AVAILABLE_NETWORK& n = netList->Network[i];
                if (n.dot11Ssid.uSSIDLength == 0) continue;
                std::wstring ssidW;
                int wLen = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(n.dot11Ssid.ucSSID),
                    static_cast<int>(n.dot11Ssid.uSSIDLength), nullptr, 0);
                if (wLen <= 0) continue;
                ssidW.resize(static_cast<size_t>(wLen));
                MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(n.dot11Ssid.ucSSID),
                    static_cast<int>(n.dot11Ssid.uSSIDLength), ssidW.data(), wLen);
                std::wstring profW = n.strProfileName;
                const int sig = static_cast<int>(n.wlanSignalQuality);
                const bool sec = (n.bSecurityEnabled != FALSE);
                const bool isConn = (n.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0;
                bool merged = false;
                for (auto& ex : m.wifiNetworks) {
                    if (ex.ssid == ssidW) {
                        if (isConn && !ex.connected) {
                            ex.connected = true;
                            ex.signalPercent = sig;
                            ex.secured = sec;
                            if (!profW.empty()) ex.profileName = std::move(profW);
                        } else {
                            if (sig > ex.signalPercent) ex.signalPercent = sig;
                            if (ex.profileName.empty() && !profW.empty()) ex.profileName = std::move(profW);
                        }
                        merged = true;
                        break;
                    }
                }
                if (merged) continue;
                m.wifiNetworks.push_back(core::TopBarWifiNetwork{
                    std::move(ssidW),
                    sig,
                    sec,
                    isConn,
                    std::move(profW),
                });
            }
            std::sort(m.wifiNetworks.begin(), m.wifiNetworks.end(),
                [](const core::TopBarWifiNetwork& a, const core::TopBarWifiNetwork& b) {
                    if (a.connected != b.connected) return a.connected;
                    if (!a.profileName.empty() != !b.profileName.empty()) return !a.profileName.empty();
                    return a.signalPercent > b.signalPercent;
                });
            pFree(netList);
        }
    }
    pFree(ifList);
    pClose(client, nullptr);
}

bool executeWifiDisconnectOrConnect(bool connect, const std::wstring& targetProfile) {
    static HMODULE hWlan = LoadLibraryW(L"wlanapi.dll");
    if (!hWlan) return false;
    using PFN_WlanOpenHandle = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
    using PFN_WlanCloseHandle = DWORD(WINAPI*)(HANDLE, PVOID);
    using PFN_WlanEnumInterfaces = DWORD(WINAPI*)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*);
    using PFN_WlanConnect = DWORD(WINAPI*)(HANDLE, const GUID*, const PWLAN_CONNECTION_PARAMETERS, PVOID);
    using PFN_WlanDisconnect = DWORD(WINAPI*)(HANDLE, const GUID*, PVOID);
    using PFN_WlanFreeMemory = VOID(WINAPI*)(PVOID);
    static auto pOpen = reinterpret_cast<PFN_WlanOpenHandle>(GetProcAddress(hWlan, "WlanOpenHandle"));
    static auto pClose = reinterpret_cast<PFN_WlanCloseHandle>(GetProcAddress(hWlan, "WlanCloseHandle"));
    static auto pEnum = reinterpret_cast<PFN_WlanEnumInterfaces>(GetProcAddress(hWlan, "WlanEnumInterfaces"));
    static auto pConn = reinterpret_cast<PFN_WlanConnect>(GetProcAddress(hWlan, "WlanConnect"));
    static auto pDisc = reinterpret_cast<PFN_WlanDisconnect>(GetProcAddress(hWlan, "WlanDisconnect"));
    static auto pFree = reinterpret_cast<PFN_WlanFreeMemory>(GetProcAddress(hWlan, "WlanFreeMemory"));
    if (!pOpen || !pClose || !pEnum || !pConn || !pDisc || !pFree) return false;

    DWORD neg = 0;
    HANDLE client = nullptr;
    if (pOpen(2, nullptr, &neg, &client) != ERROR_SUCCESS || !client) return false;
    bool ok = false;
    PWLAN_INTERFACE_INFO_LIST ifList = nullptr;
    if (pEnum(client, nullptr, &ifList) == ERROR_SUCCESS && ifList && ifList->dwNumberOfItems > 0) {
        DWORD chosenIdx = 0;
        bool foundReady = false;
        for (DWORD idx = 0; idx < ifList->dwNumberOfItems; ++idx) {
            const auto st = ifList->InterfaceInfo[idx].isState;
            if (st == wlan_interface_state_connected) {
                chosenIdx = idx;
                break;
            }
            if (!foundReady && st != wlan_interface_state_not_ready) {
                chosenIdx = idx;
                foundReady = true;
            }
        }
        const GUID ifGuid = ifList->InterfaceInfo[chosenIdx].InterfaceGuid;
        if (!connect) {
            ok = (pDisc(client, &ifGuid, nullptr) == ERROR_SUCCESS);
        } else if (!targetProfile.empty()) {
            WLAN_CONNECTION_PARAMETERS cp{};
            cp.wlanConnectionMode = wlan_connection_mode_profile;
            cp.strProfile = targetProfile.c_str();
            cp.dot11BssType = dot11_BSS_type_any;
            ok = (pConn(client, &ifGuid, &cp, nullptr) == ERROR_SUCCESS);
        }
    }
    if (ifList) pFree(ifList);
    pClose(client, nullptr);
    return ok;
}

void probeBluetoothSnapshot(core::TopBarMetrics& m, bool includeDevices) {
    m.hasBluetooth = false;
    m.bluetoothEnabled = false;

    // 1. Query WinRT Radio API first: detects Bluetooth adapters even when powered OFF
    // (legacy BluetoothFindFirstRadio returns NULL when the Bluetooth radio is OFF).
    bool winrtFoundBt = false;
    try {
        auto op = winrt::Windows::Devices::Radios::Radio::GetRadiosAsync();
        if (waitAsyncOpWithTimeout(op, 1200)) {
            auto radios = op.GetResults();
            for (const auto& r : radios) {
                if (r.Kind() == winrt::Windows::Devices::Radios::RadioKind::Bluetooth) {
                    winrtFoundBt = true;
                    m.hasBluetooth = true;
                    if (r.State() == winrt::Windows::Devices::Radios::RadioState::On) {
                        m.bluetoothEnabled = true;
                    }
                }
            }
        }
    } catch (...) {
    }

    static HMODULE hBt = LoadLibraryW(L"bthprops.cpl");
    if (!hBt) return;
    using PFN_FindFirstRadio = HBLUETOOTH_RADIO_FIND(WINAPI*)(const BLUETOOTH_FIND_RADIO_PARAMS*, HANDLE*);
    using PFN_FindRadioClose = BOOL(WINAPI*)(HBLUETOOTH_RADIO_FIND);
    using PFN_IsConnectable = BOOL(WINAPI*)(HANDLE);
    using PFN_FindFirstDev = HBLUETOOTH_DEVICE_FIND(WINAPI*)(const BLUETOOTH_DEVICE_SEARCH_PARAMS*, BLUETOOTH_DEVICE_INFO*);
    using PFN_FindNextDev = BOOL(WINAPI*)(HBLUETOOTH_DEVICE_FIND, BLUETOOTH_DEVICE_INFO*);
    using PFN_FindDevClose = BOOL(WINAPI*)(HBLUETOOTH_DEVICE_FIND);
    static auto pFindRadio = reinterpret_cast<PFN_FindFirstRadio>(GetProcAddress(hBt, "BluetoothFindFirstRadio"));
    static auto pCloseRadioFind = reinterpret_cast<PFN_FindRadioClose>(GetProcAddress(hBt, "BluetoothFindRadioClose"));
    static auto pIsConn = reinterpret_cast<PFN_IsConnectable>(GetProcAddress(hBt, "BluetoothIsConnectable"));
    static auto pFindDev = reinterpret_cast<PFN_FindFirstDev>(GetProcAddress(hBt, "BluetoothFindFirstDevice"));
    static auto pNextDev = reinterpret_cast<PFN_FindNextDev>(GetProcAddress(hBt, "BluetoothFindNextDevice"));
    static auto pCloseDevFind = reinterpret_cast<PFN_FindDevClose>(GetProcAddress(hBt, "BluetoothFindDeviceClose"));

    if (!winrtFoundBt && pFindRadio && pCloseRadioFind) {
        BLUETOOTH_FIND_RADIO_PARAMS frp{ sizeof(frp) };
        HANDLE hRadio = nullptr;
        HBLUETOOTH_RADIO_FIND hFind = pFindRadio(&frp, &hRadio);
        if (hFind) {
            m.hasBluetooth = true;
            m.bluetoothEnabled = hRadio ? (!pIsConn || pIsConn(hRadio) != FALSE) : true;
            if (hRadio) CloseHandle(hRadio);
            pCloseRadioFind(hFind);
        }
    }

    if (m.hasBluetooth && m.bluetoothEnabled && includeDevices && pFindDev && pNextDev && pCloseDevFind) {
        m.bluetoothDevices.clear();
        BLUETOOTH_DEVICE_SEARCH_PARAMS dsp{};
        dsp.dwSize = sizeof(dsp);
        dsp.fReturnAuthenticated = TRUE;
        dsp.fReturnRemembered = TRUE;
        dsp.fReturnConnected = TRUE;
        dsp.fIssueInquiry = FALSE;
        BLUETOOTH_DEVICE_INFO bdi{};
        bdi.dwSize = sizeof(bdi);
        if (HBLUETOOTH_DEVICE_FIND hDevFind = pFindDev(&dsp, &bdi)) {
            do {
                if (bdi.szName[0] != L'\0') {
                    m.bluetoothDevices.push_back(core::TopBarBluetoothDevice{
                        bdi.szName, bdi.fConnected != FALSE
                    });
                }
            } while (pNextDev(hDevFind, &bdi) && m.bluetoothDevices.size() < 8);
            pCloseDevFind(hDevFind);
        }
    } else if (!m.bluetoothEnabled && includeDevices) {
        m.bluetoothDevices.clear();
    }
}

bool setBluetoothRadioOnWorker(bool targetOn) {
    try {
        auto accOp = winrt::Windows::Devices::Radios::Radio::RequestAccessAsync();
        if (!waitAsyncOpWithTimeout(accOp, 1500)) return false;
        if (accOp.GetResults() != winrt::Windows::Devices::Radios::RadioAccessStatus::Allowed) return false;
        auto getOp = winrt::Windows::Devices::Radios::Radio::GetRadiosAsync();
        if (!waitAsyncOpWithTimeout(getOp, 1500)) return false;
        auto radios = getOp.GetResults();
        bool changed = false;
        for (const auto& r : radios) {
            if (r.Kind() == winrt::Windows::Devices::Radios::RadioKind::Bluetooth) {
                auto setOp = r.SetStateAsync(targetOn
                    ? winrt::Windows::Devices::Radios::RadioState::On
                    : winrt::Windows::Devices::Radios::RadioState::Off);
                if (waitAsyncOpWithTimeout(setOp, 2000)) {
                    changed = true;
                }
            }
        }
        return changed;
    } catch (...) {
        return false;
    }
}

enum class WmiBrightnessSupport { Unknown, Supported, Unsupported };

bool probeWmiLaptopBrightness(int& outPercent) {
    IWbemLocator* locator = nullptr;
    if (FAILED(CoCreateInstance(kClsidWbemLocator, nullptr, CLSCTX_INPROC_SERVER,
            kIidWbemLocator, reinterpret_cast<void**>(&locator))) || !locator) {
        return false;
    }
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    IWbemServices* svc = nullptr;
    HRESULT hr = ns ? locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc) : E_OUTOFMEMORY;
    if (ns) SysFreeString(ns);
    locator->Release();
    if (FAILED(hr) || !svc) return false;

    CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
        RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

    BSTR lang = SysAllocString(L"WQL");
    BSTR q = SysAllocString(L"SELECT CurrentBrightness FROM WmiMonitorBrightness");
    IEnumWbemClassObject* enumerator = nullptr;
    bool ok = false;
    if (lang && q && SUCCEEDED(svc->ExecQuery(lang, q,
            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &enumerator)) && enumerator) {
        IWbemClassObject* obj = nullptr;
        ULONG ret = 0;
        if (SUCCEEDED(enumerator->Next(500, 1, &obj, &ret)) && ret == 1 && obj) {
            VARIANT vt{};
            VariantInit(&vt);
            if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &vt, nullptr, nullptr))) {
                if (vt.vt == VT_UI1) {
                    outPercent = std::clamp<int>(static_cast<int>(vt.bVal), 0, 100);
                    ok = true;
                } else if (vt.vt == VT_I4 || vt.vt == VT_UI4) {
                    outPercent = std::clamp<int>(static_cast<int>(vt.lVal), 0, 100);
                    ok = true;
                }
            }
            VariantClear(&vt);
            obj->Release();
        }
        enumerator->Release();
    }
    if (lang) SysFreeString(lang);
    if (q) SysFreeString(q);
    svc->Release();
    return ok;
}

int setWmiLaptopBrightness(int targetPercent) {
    const int clamped = std::clamp(targetPercent, 0, 100);
    IWbemLocator* locator = nullptr;
    if (FAILED(CoCreateInstance(kClsidWbemLocator, nullptr, CLSCTX_INPROC_SERVER,
            kIidWbemLocator, reinterpret_cast<void**>(&locator))) || !locator) {
        return -1;
    }
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    IWbemServices* svc = nullptr;
    HRESULT hr = ns ? locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc) : E_OUTOFMEMORY;
    if (ns) SysFreeString(ns);
    locator->Release();
    if (FAILED(hr) || !svc) return -1;

    CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
        RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

    int resultPct = -1;
    BSTR clsName = SysAllocString(L"WmiMonitorBrightnessMethods");
    IWbemClassObject* clsObj = nullptr;
    if (clsName && SUCCEEDED(svc->GetObject(clsName, 0, nullptr, &clsObj, nullptr)) && clsObj) {
        IWbemClassObject* inDef = nullptr;
        if (SUCCEEDED(clsObj->GetMethod(L"WmiSetBrightness", 0, &inDef, nullptr)) && inDef) {
            BSTR lang = SysAllocString(L"WQL");
            BSTR q = SysAllocString(L"SELECT __PATH FROM WmiMonitorBrightnessMethods");
            IEnumWbemClassObject* enumerator = nullptr;
            if (lang && q && SUCCEEDED(svc->ExecQuery(lang, q,
                    WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &enumerator)) && enumerator) {
                IWbemClassObject* inst = nullptr;
                ULONG ret = 0;
                if (SUCCEEDED(enumerator->Next(500, 1, &inst, &ret)) && ret == 1 && inst) {
                    VARIANT vtPath{};
                    VariantInit(&vtPath);
                    if (SUCCEEDED(inst->Get(L"__PATH", 0, &vtPath, nullptr, nullptr)) &&
                        vtPath.vt == VT_BSTR && vtPath.bstrVal) {
                        IWbemClassObject* inInst = nullptr;
                        if (SUCCEEDED(inDef->SpawnInstance(0, &inInst)) && inInst) {
                            VARIANT vtTimeout{};
                            VariantInit(&vtTimeout);
                            vtTimeout.vt = VT_I4;
                            vtTimeout.lVal = 1;
                            inInst->Put(L"Timeout", 0, &vtTimeout, 0);

                            VARIANT vtBrt{};
                            VariantInit(&vtBrt);
                            vtBrt.vt = VT_UI1;
                            vtBrt.bVal = static_cast<BYTE>(clamped);
                            inInst->Put(L"Brightness", 0, &vtBrt, 0);

                            BSTR methName = SysAllocString(L"WmiSetBrightness");
                            if (methName) {
                                if (SUCCEEDED(svc->ExecMethod(vtPath.bstrVal, methName, 0, nullptr, inInst, nullptr, nullptr))) {
                                    resultPct = clamped;
                                }
                                SysFreeString(methName);
                            }
                            inInst->Release();
                        }
                    }
                    VariantClear(&vtPath);
                    inst->Release();
                }
                enumerator->Release();
            }
            if (lang) SysFreeString(lang);
            if (q) SysFreeString(q);
            inDef->Release();
        }
        clsObj->Release();
    }
    if (clsName) SysFreeString(clsName);
    svc->Release();
    return resultPct;
}

void probeMonitorBrightness(HMONITOR mon, bool& outSupported, int& outPercent, WmiBrightnessSupport& wmiState) {
    outSupported = false;
    static HMODULE hDxva = LoadLibraryW(L"dxva2.dll");
    if (hDxva && mon) {
        using PFN_GetNum = BOOL(WINAPI*)(HMONITOR, LPDWORD);
        using PFN_GetMons = BOOL(WINAPI*)(HMONITOR, DWORD, LPPHYSICAL_MONITOR);
        using PFN_GetBrt = BOOL(WINAPI*)(HANDLE, LPDWORD, LPDWORD, LPDWORD);
        using PFN_DestroyMons = BOOL(WINAPI*)(DWORD, LPPHYSICAL_MONITOR);
        static auto pGetNum = reinterpret_cast<PFN_GetNum>(GetProcAddress(hDxva, "GetNumberOfPhysicalMonitorsFromHMONITOR"));
        static auto pGetMons = reinterpret_cast<PFN_GetMons>(GetProcAddress(hDxva, "GetPhysicalMonitorsFromHMONITOR"));
        static auto pGetBrt = reinterpret_cast<PFN_GetBrt>(GetProcAddress(hDxva, "GetMonitorBrightness"));
        static auto pDestroy = reinterpret_cast<PFN_DestroyMons>(GetProcAddress(hDxva, "DestroyPhysicalMonitors"));
        if (pGetNum && pGetMons && pGetBrt && pDestroy) {
            DWORD num = 0;
            if (pGetNum(mon, &num) && num > 0) {
                std::vector<PHYSICAL_MONITOR> pms(num);
                if (pGetMons(mon, num, pms.data())) {
                    DWORD minB = 0, curB = 0, maxB = 0;
                    if (pGetBrt(pms[0].hPhysicalMonitor, &minB, &curB, &maxB) && maxB > minB) {
                        outSupported = true;
                        outPercent = std::clamp<int>(static_cast<int>(((curB - minB) * 100u) / (maxB - minB)), 0, 100);
                    }
                    pDestroy(num, pms.data());
                }
            }
        }
    }
    if (!outSupported && wmiState != WmiBrightnessSupport::Unsupported) {
        int wmiPct = outPercent;
        if (probeWmiLaptopBrightness(wmiPct)) {
            wmiState = WmiBrightnessSupport::Supported;
            outSupported = true;
            outPercent = wmiPct;
        } else {
            wmiState = WmiBrightnessSupport::Unsupported;
        }
    }
}

int setMonitorBrightness(HMONITOR mon, int targetPercent, WmiBrightnessSupport& wmiState) {
    static HMODULE hDxva = LoadLibraryW(L"dxva2.dll");
    int resultPct = -1;
    if (hDxva && mon) {
        using PFN_GetNum = BOOL(WINAPI*)(HMONITOR, LPDWORD);
        using PFN_GetMons = BOOL(WINAPI*)(HMONITOR, DWORD, LPPHYSICAL_MONITOR);
        using PFN_GetBrt = BOOL(WINAPI*)(HANDLE, LPDWORD, LPDWORD, LPDWORD);
        using PFN_SetBrt = BOOL(WINAPI*)(HANDLE, DWORD);
        using PFN_DestroyMons = BOOL(WINAPI*)(DWORD, LPPHYSICAL_MONITOR);
        static auto pGetNum = reinterpret_cast<PFN_GetNum>(GetProcAddress(hDxva, "GetNumberOfPhysicalMonitorsFromHMONITOR"));
        static auto pGetMons = reinterpret_cast<PFN_GetMons>(GetProcAddress(hDxva, "GetPhysicalMonitorsFromHMONITOR"));
        static auto pGetBrt = reinterpret_cast<PFN_GetBrt>(GetProcAddress(hDxva, "GetMonitorBrightness"));
        static auto pSetBrt = reinterpret_cast<PFN_SetBrt>(GetProcAddress(hDxva, "SetMonitorBrightness"));
        static auto pDestroy = reinterpret_cast<PFN_DestroyMons>(GetProcAddress(hDxva, "DestroyPhysicalMonitors"));
        if (pGetNum && pGetMons && pGetBrt && pSetBrt && pDestroy) {
            DWORD num = 0;
            if (pGetNum(mon, &num) && num > 0) {
                std::vector<PHYSICAL_MONITOR> pms(num);
                if (pGetMons(mon, num, pms.data())) {
                    DWORD minB = 0, curB = 0, maxB = 0;
                    if (pGetBrt(pms[0].hPhysicalMonitor, &minB, &curB, &maxB) && maxB > minB) {
                        const int nextPct = std::clamp(targetPercent, 0, 100);
                        const DWORD nextVal = minB + (static_cast<DWORD>(nextPct) * (maxB - minB) + 50u) / 100u;
                        if (pSetBrt(pms[0].hPhysicalMonitor, nextVal)) {
                            resultPct = nextPct;
                        }
                    }
                    pDestroy(num, pms.data());
                }
            }
        }
    }
    if (resultPct < 0 && wmiState != WmiBrightnessSupport::Unsupported) {
        resultPct = setWmiLaptopBrightness(targetPercent);
        if (resultPct >= 0) wmiState = WmiBrightnessSupport::Supported;
    }
    return resultPct;
}

double currentQpcMs() noexcept {
    static LARGE_INTEGER freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return (freq.QuadPart > 0)
        ? (static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
        : static_cast<double>(GetTickCount64());
}

std::wstring toLowerAscii(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

std::wstring cleanCandidateAppName(std::wstring s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L'\u00AE' || ch == L'\u2122' || ch == L'\r' || ch == L'\n') continue;
        out.push_back(ch);
    }
    while (!out.empty() && (out.front() == L' ' || out.front() == L'\t')) out.erase(out.begin());
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t')) out.pop_back();
    return out;
}

bool isUsableAppLabel(const std::wstring& s) {
    if (s.size() < 2 || s.size() > 36) return false;
    if (s.find(L"...") != std::wstring::npos || s.find(L'\u2026') != std::wstring::npos) return false;
    const std::wstring low = toLowerAscii(s);
    if (low.ends_with(L".exe")) return false;
    if (low == L"microsoft windows operating system" ||
        low == L"windows operating system" ||
        low == L"electron" ||
        low == L"chromium" ||
        low == L"application frame host" ||
        low == L"host process for windows services") {
        return false;
    }
    return true;
}

std::wstring capitalizeStemClean(const std::wstring& stem) {
    std::wstring s = cleanCandidateAppName(stem);
    if (s.empty()) return {};
    bool anyUpper = false;
    for (wchar_t ch : s) {
        if (ch >= L'A' && ch <= L'Z') { anyUpper = true; break; }
    }
    if (!anyUpper) {
        bool capNext = true;
        for (wchar_t& ch : s) {
            if (ch == L'-' || ch == L'_') {
                ch = L' ';
                capNext = true;
            } else if (capNext && ch >= L'a' && ch <= L'z') {
                ch = static_cast<wchar_t>(ch - L'a' + L'A');
                capNext = false;
            } else {
                capNext = (ch == L' ');
            }
        }
    }
    return s;
}

void queryPeVersionStrings(const std::wstring& exePath, std::wstring& outProduct, std::wstring& outDesc) {
    outProduct.clear();
    outDesc.clear();
    if (exePath.empty()) return;

    struct CachedVer { std::wstring prod; std::wstring desc; };
    static std::mutex verMu;
    static std::unordered_map<std::wstring, CachedVer> verCache;
    const std::wstring key = toLowerAscii(exePath);
    {
        std::lock_guard<std::mutex> lk(verMu);
        if (auto it = verCache.find(key); it != verCache.end()) {
            outProduct = it->second.prod;
            outDesc = it->second.desc;
            return;
        }
    }

    DWORD dummy = 0;
    const DWORD sz = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
    if (sz > 0 && sz < 2 * 1024 * 1024) {
        std::vector<uint8_t> buf(sz);
        if (GetFileVersionInfoW(exePath.c_str(), 0, sz, buf.data())) {
            struct LangCp { WORD lang; WORD cp; };
            LangCp* trans = nullptr;
            UINT transBytes = 0;
            std::vector<LangCp> probes;
            if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                    reinterpret_cast<void**>(&trans), &transBytes) &&
                trans && transBytes >= sizeof(LangCp)) {
                probes.push_back(trans[0]);
            }
            probes.push_back(LangCp{ 0x0804, 1200 });
            probes.push_back(LangCp{ 0x0409, 1200 });
            probes.push_back(LangCp{ 0x0409, 1252 });

            auto queryKey = [&](const wchar_t* subName) -> std::wstring {
                for (const auto& lc : probes) {
                    wchar_t path[96]{};
                    std::swprintf(path, std::size(path), L"\\StringFileInfo\\%04x%04x\\%ls",
                        lc.lang, lc.cp, subName);
                    LPVOID rawVal = nullptr;
                    UINT valLen = 0;
                    if (VerQueryValueW(buf.data(), path, &rawVal, &valLen) &&
                        rawVal && valLen > 0) {
                        std::wstring cleaned = cleanCandidateAppName(std::wstring(static_cast<LPCWSTR>(rawVal)));
                        if (!cleaned.empty()) return cleaned;
                    }
                }
                return {};
            };
            outProduct = queryKey(L"ProductName");
            outDesc = queryKey(L"FileDescription");
        }
    }

    std::lock_guard<std::mutex> lk(verMu);
    if (verCache.size() > 512) verCache.clear();
    verCache.emplace(key, CachedVer{ outProduct, outDesc });
}

bool queryExeForPid(DWORD pid, std::wstring& outFullPath, std::wstring& outStemOrig) {
    outFullPath.clear();
    outStemOrig.clear();
    if (pid == 0) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    wchar_t pathBuf[1024]{};
    DWORD cap = static_cast<DWORD>(std::size(pathBuf));
    const BOOL ok = QueryFullProcessImageNameW(hProc, 0, pathBuf, &cap);
    CloseHandle(hProc);
    if (!ok || cap == 0) return false;
    outFullPath.assign(pathBuf, cap);
    outStemOrig = std::filesystem::path(outFullPath).stem().wstring();
    return !outStemOrig.empty();
}

std::wstring queryFriendlyAppName(HWND hw, bool& outIsDesktop) {
    outIsDesktop = false;
    if (!hw || !IsWindow(hw)) {
        outIsDesktop = true;
        return L"资源管理器";
    }
    wchar_t cls[128]{};
    GetClassNameW(hw, cls, 128);
    if (std::wcscmp(cls, L"Progman") == 0 ||
        std::wcscmp(cls, L"WorkerW") == 0 ||
        std::wcscmp(cls, L"Shell_TrayWnd") == 0) {
        outIsDesktop = true;
        return L"资源管理器";
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    std::wstring fullExePath;
    std::wstring stemOrig;
    queryExeForPid(pid, fullExePath, stemOrig);

    // Unwrap UWP ApplicationFrameHost -> CoreWindow host child PID if available
    if (toLowerAscii(stemOrig) == L"applicationframehost") {
        struct ChildSearch { DWORD hostPid; DWORD realPid; } cs{ pid, 0 };
        EnumChildWindows(hw, [](HWND ch, LPARAM lp) -> BOOL {
            auto* s = reinterpret_cast<ChildSearch*>(lp);
            DWORD cPid = 0;
            GetWindowThreadProcessId(ch, &cPid);
            if (cPid != 0 && cPid != s->hostPid) {
                s->realPid = cPid;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&cs));
        if (cs.realPid != 0) {
            std::wstring realExe, realStem;
            if (queryExeForPid(cs.realPid, realExe, realStem)) {
                fullExePath = std::move(realExe);
                stemOrig = std::move(realStem);
            }
        }
    }

    std::wstring prodName;
    std::wstring fileDesc;
    queryPeVersionStrings(fullExePath, prodName, fileDesc);

    wchar_t titleBuf[256]{};
    const int titleLen = GetWindowTextW(hw, titleBuf, static_cast<int>(std::size(titleBuf)));
    std::wstring title = (titleLen > 0) ? std::wstring(titleBuf, static_cast<size_t>(titleLen)) : L"";
    return TopBarOverlay::resolveFriendlyAppNameFromMeta(stemOrig, prodName, fileDesc, title);
}

} // namespace

struct TopBarOverlay::AudioEndpointCache {
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioEndpointVolume* epVol = nullptr;
    std::wstring cachedDeviceId;

    void releaseEndpointOnly() noexcept {
        if (epVol) { epVol->Release(); epVol = nullptr; }
        if (device) { device->Release(); device = nullptr; }
        cachedDeviceId.clear();
    }

    void release() noexcept {
        releaseEndpointOnly();
        if (enumerator) { enumerator->Release(); enumerator = nullptr; }
    }

    void refreshIfDefaultChanged() noexcept {
        if (!enumerator || !device) return;
        IMMDevice* defDev = nullptr;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) || !defDev) return;
        LPWSTR idW = nullptr;
        bool changed = false;
        if (SUCCEEDED(defDev->GetId(&idW)) && idW) {
            changed = (cachedDeviceId != idW);
            CoTaskMemFree(idW);
        }
        defDev->Release();
        if (changed) {
            releaseEndpointOnly();
        }
    }

    IAudioEndpointVolume* ensure() noexcept {
        if (epVol) return epVol;
        if (!enumerator) {
            if (FAILED(CoCreateInstance(
                    __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) || !enumerator) {
                return nullptr;
            }
        }
        if (!device) {
            if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || !device) {
                return nullptr;
            }
            LPWSTR idW = nullptr;
            if (SUCCEEDED(device->GetId(&idW)) && idW) {
                cachedDeviceId = idW;
                CoTaskMemFree(idW);
            }
        }
        if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_INPROC_SERVER,
                nullptr, reinterpret_cast<void**>(&epVol))) || !epVol) {
            epVol = nullptr;
            return nullptr;
        }
        return epVol;
    }

    bool readState(int& outPercent, bool& outMuted) noexcept {
        IAudioEndpointVolume* vol = ensure();
        if (!vol) return false;
        float level = 0.5f;
        BOOL muted = FALSE;
        const HRESULT hrL = vol->GetMasterVolumeLevelScalar(&level);
        const HRESULT hrM = vol->GetMute(&muted);
        if (FAILED(hrL) && FAILED(hrM)) {
            release();
            vol = ensure();
            if (!vol) return false;
            if (FAILED(vol->GetMasterVolumeLevelScalar(&level)) && FAILED(vol->GetMute(&muted))) return false;
        }
        outPercent = std::clamp(static_cast<int>(std::lround(level * 100.0f)), 0, 100);
        outMuted = (muted != FALSE);
        return true;
    }

    bool writeState(int newPercent, bool toggleMute, bool setMuteExplicit, bool explicitMuteVal) noexcept {
        refreshIfDefaultChanged();
        IAudioEndpointVolume* vol = ensure();
        if (!vol) return false;
        if (newPercent >= 0) {
            const float scalar = std::clamp(static_cast<float>(newPercent) / 100.0f, 0.0f, 1.0f);
            if (FAILED(vol->SetMasterVolumeLevelScalar(scalar, nullptr))) {
                release();
                vol = ensure();
                if (!vol) return false;
                vol->SetMasterVolumeLevelScalar(scalar, nullptr);
            }
        }
        if (toggleMute) {
            BOOL curMute = FALSE;
            if (SUCCEEDED(vol->GetMute(&curMute))) vol->SetMute(!curMute, nullptr);
        } else if (setMuteExplicit) {
            vol->SetMute(explicitMuteVal ? TRUE : FALSE, nullptr);
        }
        return true;
    }

    void enumerateEndpoints(EDataFlow flow, std::vector<core::TopBarAudioDevice>& out) noexcept {
        out.clear();
        if (!ensure() && !enumerator) return;
        std::wstring defId;
        IMMDevice* defDev = nullptr;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev)) && defDev) {
            LPWSTR idW = nullptr;
            if (SUCCEEDED(defDev->GetId(&idW)) && idW) {
                defId = idW;
                CoTaskMemFree(idW);
            }
            defDev->Release();
        }
        IMMDeviceCollection* coll = nullptr;
        if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll)) || !coll) return;
        UINT count = 0;
        coll->GetCount(&count);
        for (UINT i = 0; i < count && i < 8; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(coll->Item(i, &dev)) || !dev) continue;
            LPWSTR idW = nullptr;
            std::wstring devId, friendly;
            if (SUCCEEDED(dev->GetId(&idW)) && idW) {
                devId = idW;
                CoTaskMemFree(idW);
            }
            IPropertyStore* store = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
                static const PROPERTYKEY kPkeyFriendlyName = {
                    { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14
                };
                PROPVARIANT pv{};
                PropVariantInit(&pv);
                if (SUCCEEDED(store->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                    friendly = pv.pwszVal;
                }
                PropVariantClear(&pv);
                store->Release();
            }
            if (!devId.empty()) {
                out.push_back(core::TopBarAudioDevice{
                    devId,
                    friendly.empty() ? L"音频设备" : friendly,
                    !defId.empty() && devId == defId
                });
            }
            dev->Release();
        }
        coll->Release();
    }

    bool setDefaultEndpoint(const std::wstring& devId) noexcept {
        if (devId.empty()) return false;
        IPolicyConfig* policy = nullptr;
        const HRESULT hr = CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
            __uuidof(IPolicyConfig), reinterpret_cast<void**>(&policy));
        if (FAILED(hr) || !policy) return false;
        policy->SetDefaultEndpoint(devId.c_str(), eConsole);
        policy->SetDefaultEndpoint(devId.c_str(), eMultimedia);
        policy->SetDefaultEndpoint(devId.c_str(), eCommunications);
        policy->Release();
        release();
        return true;
    }
};

TopBarOverlay::TopBarOverlay() = default;

TopBarOverlay::~TopBarOverlay() {
    stop();
}

std::wstring TopBarOverlay::resolveFriendlyAppNameFromMeta(
    const std::wstring& exeStemOrig,
    const std::wstring& productName,
    const std::wstring& fileDescription,
    const std::wstring& windowTitle) {
    const std::wstring stemLower = toLowerAscii(cleanCandidateAppName(exeStemOrig));
    static constexpr std::pair<const wchar_t*, const wchar_t*> kKnownApps[] = {
        { L"antigravity",    L"Antigravity" },
        { L"code",           L"VS Code" },
        { L"cursor",         L"Cursor" },
        { L"claude",         L"Claude" },
        { L"windsurf",       L"Windsurf" },
        { L"trae",           L"Trae" },
        { L"chrome",         L"Google Chrome" },
        { L"msedge",         L"Microsoft Edge" },
        { L"firefox",        L"Firefox" },
        { L"weixin",         L"微信" },
        { L"wechat",         L"微信" },
        { L"wechatappex",    L"微信" },
        { L"qq",             L"QQ" },
        { L"qqnt",           L"QQ" },
        { L"dingtalk",       L"钉钉" },
        { L"feishu",         L"飞书" },
        { L"lark",           L"飞书" },
        { L"notepad",        L"记事本" },
        { L"notepad++",      L"Notepad++" },
        { L"explorer",       L"资源管理器" },
        { L"taskmgr",        L"任务管理器" },
        { L"cmd",            L"命令提示符" },
        { L"powershell",     L"终端" },
        { L"pwsh",           L"终端" },
        { L"windowsterminal",L"终端" },
        { L"wt",             L"终端" },
        { L"devenv",         L"Visual Studio" },
        { L"idea64",         L"IntelliJ IDEA" },
        { L"pycharm64",      L"PyCharm" },
        { L"clion64",        L"CLion" },
        { L"wps",            L"WPS Office" },
        { L"ksolaunch",      L"WPS Office" },
        { L"winword",        L"Word" },
        { L"excel",          L"Excel" },
        { L"powerpnt",       L"PowerPoint" },
        { L"obsidian",       L"Obsidian" },
        { L"notion",         L"Notion" },
        { L"spotify",        L"Spotify" },
        { L"obs64",          L"OBS Studio" },
        { L"obs32",          L"OBS Studio" },
        { L"clash-verge",    L"Clash Verge" },
        { L"clash verge",    L"Clash Verge" },
        { L"clash-nyanpasu", L"Clash Nyanpasu" },
    };
    for (const auto& kv : kKnownApps) {
        if (stemLower == kv.first) return kv.second;
    }

    const std::wstring cleanProd = cleanCandidateAppName(productName);
    if (isUsableAppLabel(cleanProd)) return cleanProd;

    const std::wstring cleanDesc = cleanCandidateAppName(fileDescription);
    if (isUsableAppLabel(cleanDesc)) return cleanDesc;

    if (!windowTitle.empty()) {
        const size_t dashPos = windowTitle.rfind(L" - ");
        if (dashPos != std::wstring::npos && dashPos + 3 < windowTitle.size()) {
            const std::wstring suffix = cleanCandidateAppName(windowTitle.substr(dashPos + 3));
            if (isUsableAppLabel(suffix)) return suffix;
        }
    }

    const std::wstring capStem = capitalizeStemClean(exeStemOrig);
    if (capStem.size() >= 2 && capStem.size() <= 36) return capStem;

    const std::wstring cleanTitle = cleanCandidateAppName(windowTitle);
    if (!cleanTitle.empty()) {
        return (cleanTitle.size() > 36) ? cleanTitle.substr(0, 36) : cleanTitle;
    }
    return L"应用程序";
}

bool TopBarOverlay::start(const RECT& monitorRect, float dpiScale, TopBarCallbacks callbacks, bool allowCapture) {
    stop();
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    comInitialized_ = SUCCEEDED(comHr);

    monitorRect_ = monitorRect;
    dpiScale_ = std::max(0.5f, dpiScale);
    callbacks_ = std::move(callbacks);
    allowCapture_ = allowCapture;
    popupExcludeFromCaptureOk_ = false;
    popupLiveBackdropOn_ = false;

    const float screenW = static_cast<float>(std::max<LONG>(640, monitorRect_.right - monitorRect_.left));
    const float screenH = static_cast<float>(std::max<LONG>(480, monitorRect_.bottom - monitorRect_.top));
    core::TopBarConfig cfg{};
    controller_.setConfig(cfg, screenW, screenH, dpiScale_);

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wcBar{};
    wcBar.cbSize = sizeof(wcBar);
    wcBar.lpfnWndProc = &TopBarOverlay::barWndProc;
    wcBar.hInstance = hInst;
    wcBar.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcBar.lpszClassName = kTopBarClassName;
    RegisterClassExW(&wcBar);

    WNDCLASSEXW wcPop{};
    wcPop.cbSize = sizeof(wcPop);
    wcPop.lpfnWndProc = &TopBarOverlay::popupWndProc;
    wcPop.hInstance = hInst;
    wcPop.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcPop.lpszClassName = kTopBarPopupClassName;
    RegisterClassExW(&wcPop);

    const int barH = static_cast<int>(std::lround(controller_.barHeightPx()));
    barHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kTopBarClassName, L"StageDeckTopBar",
        WS_POPUP,
        monitorRect_.left, monitorRect_.top,
        static_cast<int>(screenW), barH,
        nullptr, nullptr, hInst, this);
    if (!barHwnd_) {
        SD_LOG_ERROR("topbar", "Failed to create TopBar window err=%lu", GetLastError());
        stop();
        return false;
    }

    // Must specify WS_EX_NOREDIRECTIONBITMAP at CreateWindowExW time so DirectComposition SwapChain
    // composites visibly onto Windows 11 DWM; parent is nullptr so popup stays cleanly below barHwnd_.
    popupHwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kTopBarPopupClassName, L"StageDeckTopBarPopup",
        WS_POPUP,
        monitorRect_.left, monitorRect_.top + barH,
        320, 240,
        nullptr, nullptr, hInst, this);
    if (!popupHwnd_) {
        SD_LOG_ERROR("topbar", "Failed to create TopBarPopup window err=%lu", GetLastError());
        stop();
        return false;
    }

    if (!allowCapture_) {
        SetWindowDisplayAffinity(barHwnd_, WDA_EXCLUDEFROMCAPTURE);
        popupExcludeFromCaptureOk_ = (SetWindowDisplayAffinity(popupHwnd_, WDA_EXCLUDEFROMCAPTURE) != FALSE);
    }

    renderer_.initialize();
    sampleWallpaperLuminance();
    renderer_.attachWindowSurface(barHwnd_, static_cast<int>(screenW), barH, false, !controller_.useDarkForeground());
    renderer_.attachWindowSurface(popupHwnd_, 320, 240, true, !controller_.useDarkForeground());
    popupPacer_.start(popupHwnd_, kMsgPopupAnimTick, kMsgPopupDelayTick);
    GsmtcCoordinator::instance().setNotifyTarget(barHwnd_);

    lastPopupKind_ = core::TopBarPopupKind::None;
    lastCapturedPopRect_ = RECT{};
    lastPopWindowRect_ = RECT{};
    lastPopZAfter_ = nullptr;
    lastPopShown_ = false;
    popupGlintDirty_ = false;
    popupOpenSpring_.snap(0.0f);
    popupMeniscusSpring_.snap(0.0f);
    outsideWatchActive_ = false;
    wasOutsideBtnDown_ = false;
    cursorInPopX_ = -9999.0f;
    cursorInPopY_ = -9999.0f;
    cursorGlintAlpha_ = 0.0f;

    audioCache_ = new AudioEndpointCache();
    lastBarRenderKey_.clear();
    lastBarPixelsDirty_ = false;
    lastWatchedFgHwnd_ = nullptr;
    lastWatchedFgRect_ = RECT{};
    lastWatchedFgZoomed_ = false;
    lastWatchedFgRectValid_ = false;
    fsWatchTickCount_ = 0;

    onForegroundWindowChanged(GetForegroundWindow());
    sampleSystemMetrics(false);
    syncAppBarState();
    renderBar(false);
    syncWindowVisibilityAndZOrder(true);
    startMetricsWorker();
    requestMetricsPoll(false, true);
    SetTimer(barHwnd_, kTimerTopBarPoll, kTopBarPollIntervalMs, nullptr);
    SetTimer(barHwnd_, kTimerFullscreenWatch, kFullscreenWatchIntervalMs, nullptr);
    return true;
}

void TopBarOverlay::releaseAudioCache() {
    if (audioCache_) {
        audioCache_->release();
        delete audioCache_;
        audioCache_ = nullptr;
    }
}

void TopBarOverlay::setTestIsolateExternalActions(bool isolate) noexcept {
    testIsolateExternalActions_ = isolate;
    if (isolate) unregisterAppBar();
}

void TopBarOverlay::setReserveWorkArea(bool reserve) {
    if (reserveWorkArea_ == reserve) return;
    reserveWorkArea_ = reserve;
    syncAppBarState();
}

void TopBarOverlay::unregisterAppBar() {
    if (!appBarRegistered_ || !barHwnd_) {
        appBarRegistered_ = false;
        return;
    }
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = barHwnd_;
    SHAppBarMessage(ABM_REMOVE, &abd);
    appBarRegistered_ = false;
}

void TopBarOverlay::syncAppBarState() {
    const bool wantAppBar = barHwnd_ != nullptr &&
        reserveWorkArea_ &&
        !testIsolateExternalActions_ &&
        (controller_.displayMode() == core::TopBarDisplayMode::AlwaysVisible ||
         controller_.displayMode() == core::TopBarDisplayMode::HideOnFullscreen);
    if (!wantAppBar) {
        unregisterAppBar();
        return;
    }

    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = barHwnd_;
    abd.uCallbackMessage = kMsgAppBarCallback;
    abd.uEdge = ABE_TOP;
    if (!appBarRegistered_) {
        if (SHAppBarMessage(ABM_NEW, &abd)) {
            appBarRegistered_ = true;
        } else {
            return;
        }
    }
    const int barH = std::max(1, static_cast<int>(std::lround(controller_.barHeightPx())));
    abd.rc = RECT{ monitorRect_.left, monitorRect_.top, monitorRect_.right, monitorRect_.top + barH };
    SHAppBarMessage(ABM_QUERYPOS, &abd);
    abd.rc.bottom = abd.rc.top + barH;
    SHAppBarMessage(ABM_SETPOS, &abd);
}

void TopBarOverlay::updateMonitorMetrics(const RECT& monitorRect, float dpiScale) {
    const float nextDpi = std::max(0.5f, dpiScale);
    const bool rectChanged = !EqualRect(&monitorRect, &monitorRect_);
    const bool dpiChanged = std::fabs(nextDpi - dpiScale_) > 0.005f;
    if (!rectChanged && !dpiChanged) return;

    monitorRect_ = monitorRect;
    dpiScale_ = nextDpi;
    const float screenW = static_cast<float>(std::max<LONG>(640, monitorRect_.right - monitorRect_.left));
    const float screenH = static_cast<float>(std::max<LONG>(480, monitorRect_.bottom - monitorRect_.top));
    controller_.setConfig(controller_.config(), screenW, screenH, dpiScale_);

    {
        std::lock_guard<std::mutex> lk(metricsMu_);
        metricsTargetMon_ = barHwnd_
            ? MonitorFromWindow(barHwnd_, MONITOR_DEFAULTTONEAREST)
            : MonitorFromRect(&monitorRect_, MONITOR_DEFAULTTONEAREST);
    }

    if (barHwnd_) {
        const int barH = std::max(1, static_cast<int>(std::lround(controller_.barHeightPx())));
        SetWindowPos(barHwnd_, HWND_TOPMOST,
            monitorRect_.left, monitorRect_.top,
            static_cast<int>(screenW), barH,
            SWP_NOACTIVATE);
        sampleWallpaperLuminance();
        syncAppBarState();
        lastBarRenderKey_.clear();
        lastCapturedPopRect_ = RECT{};
        renderBar(false);
        if (controller_.openPopup() != core::TopBarPopupKind::None) {
            renderPopup(false);
        }
        syncWindowVisibilityAndZOrder(true);
    }
}

void TopBarOverlay::stop() {
    GsmtcCoordinator::instance().setNotifyTarget(nullptr);
    setPopupLiveBackdropEnabled(false);
    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerTopBarPoll);
        KillTimer(barHwnd_, kTimerFullscreenWatch);
        if (outsideWatchActive_) {
            KillTimer(barHwnd_, kTimerPopupOutsideWatch);
            outsideWatchActive_ = false;
        }
    }
    popupPacer_.stop();
    stopMetricsWorker();
    unregisterAppBar();
    releaseAudioCache();
    if (popupHwnd_) renderer_.detachWindowSurface(popupHwnd_);
    if (barHwnd_) renderer_.detachWindowSurface(barHwnd_);
    renderer_.shutdown();
    lastBarRenderKey_.clear();
    lastBarPixelsDirty_ = false;
    lastWatchedFgHwnd_ = nullptr;
    lastWatchedFgRect_ = RECT{};
    lastWatchedFgZoomed_ = false;
    lastWatchedFgRectValid_ = false;
    fsWatchTickCount_ = 0;
    lastPopupKind_ = core::TopBarPopupKind::None;
    lastCapturedPopRect_ = RECT{};
    lastPopWindowRect_ = RECT{};
    lastPopZAfter_ = nullptr;
    lastPopShown_ = false;
    popupGlintDirty_ = false;
    popupExcludeFromCaptureOk_ = false;
    popupLiveBackdropOn_ = false;
    if (popupHwnd_) {
        DestroyWindow(popupHwnd_);
        popupHwnd_ = nullptr;
    }
    if (barHwnd_) {
        DestroyWindow(barHwnd_);
        barHwnd_ = nullptr;
    }
    if (comInitialized_) {
        CoUninitialize();
        comInitialized_ = false;
    }
}

bool TopBarOverlay::detectForegroundFullscreenOnMonitor(HWND fg) const {
    const HMONITOR myMon = MonitorFromRect(&monitorRect_, MONITOR_DEFAULTTONEAREST);

    auto isShellOverlayClass = [](const wchar_t* cls) noexcept -> bool {
        return _wcsicmp(cls, L"Progman") == 0 ||
            _wcsicmp(cls, L"WorkerW") == 0 ||
            _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
            _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
            _wcsicmp(cls, L"MultitaskingViewFrame") == 0 ||
            _wcsicmp(cls, L"ForegroundStaging") == 0 ||
            _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
            _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
            _wcsicmp(cls, L"Shell_InputSwitchTopLevelWindow") == 0 ||
            _wcsicmp(cls, L"ControlCenterWindow") == 0 ||
            _wcsicmp(cls, L"TaskSwitcherWnd") == 0 ||
            std::wcsncmp(cls, L"StageDeck", 9) == 0;
    };

    wchar_t fgCls[128]{};
    const bool fgValid = (fg && IsWindow(fg));
    if (fgValid) {
        GetClassNameW(fg, fgCls, 128);
        if (isShellOverlayClass(fgCls)) {
            return false;
        }
    }

    // 1. Exclusive D3D game or fullscreen presentation reported by Windows shell.
    if (!testIsolateExternalActions_) {
        QUERY_USER_NOTIFICATION_STATE qns = QUNS_ACCEPTS_NOTIFICATIONS;
        if (SUCCEEDED(SHQueryUserNotificationState(&qns)) &&
            (qns == QUNS_RUNNING_D3D_FULL_SCREEN || qns == QUNS_PRESENTATION_MODE)) {
            if (!fgValid) {
                if (monitorRect_.left == 0 && monitorRect_.top == 0) return true;
            } else if (IsWindowVisible(fg) && !IsIconic(fg)) {
                const HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
                if (fgMon == myMon) {
                    RECT qr{};
                    if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &qr, sizeof(qr))) ||
                        GetWindowRect(fg, &qr)) {
                        const bool coversMon = (qr.left <= monitorRect_.left + 8 && qr.top <= monitorRect_.top + 8 &&
                            qr.right >= monitorRect_.right - 8 && qr.bottom >= monitorRect_.bottom - 8);
                        if (coversMon || qns == QUNS_RUNNING_D3D_FULL_SCREEN) return true;
                    }
                }
            }
        }
    }

    if (!fgValid || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return false;
    }

    RECT r{};
    if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))) && !GetWindowRect(fg, &r)) {
        return false;
    }

    constexpr int kTol = 4;
    const HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
    const bool coversFull = (r.left <= monitorRect_.left + kTol && r.top <= monitorRect_.top + kTol &&
                             r.right >= monitorRect_.right - kTol && r.bottom >= monitorRect_.bottom - kTol);
    if (fgMon && fgMon != myMon && !coversFull) {
        return false;
    }

    if (coversFull) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        bool workSmallerThanMonitor = false;
        if (GetMonitorInfoW(myMon, &mi)) {
            workSmallerThanMonitor =
                (mi.rcWork.top > monitorRect_.top + kTol) ||
                (mi.rcWork.bottom < monitorRect_.bottom - kTol) ||
                (mi.rcWork.left > monitorRect_.left + kTol) ||
                (mi.rcWork.right < monitorRect_.right - kTol);
        }
        // Covering the full monitor beyond the taskbar / AppBar work area -> YouTube 'F', F11, or fullscreen game.
        if (workSmallerThanMonitor) return true;
        if (!IsZoomed(fg)) return true; // Borderless windowed fullscreen without WS_MAXIMIZE.
        const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
        // On auto-hide taskbar or secondary monitors (workArea == monitorRect), normal maximized
        // custom-chrome apps (WeChat, QQ, Electron) have WS_MAXIMIZE + WS_SYSMENU + WS_MINIMIZEBOX + WS_THICKFRAME
        // while dropping WS_CAPTION. Do NOT mistake them for true fullscreen.
        const bool normalFramelessMaximized =
            ((style & (WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME)) == (WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME));
        if ((style & WS_THICKFRAME) == 0 || ((style & WS_CAPTION) != WS_CAPTION && !normalFramelessMaximized)) {
            return true; // Chrome/Edge/Electron F11 & HTML5 video fullscreen strip thickframe/window chrome.
        }
        return controller_.config().fullscreenImmersive;
    }

    return controller_.config().fullscreenImmersive && IsZoomed(fg) != FALSE;
}

void TopBarOverlay::applyForegroundWindowState(HWND fgHwnd, bool hasKnownFullscreen, bool knownFullscreen) {
    if (fgHwnd && (fgHwnd == barHwnd_ || fgHwnd == popupHwnd_)) return;

    wchar_t cls[128]{};
    if (fgHwnd && IsWindow(fgHwnd)) {
        GetClassNameW(fgHwnd, cls, 128);
        if (std::wcsncmp(cls, L"StageDeck", 9) == 0) {
            return;
        }
    }

    const HWND prevFg = lastWatchedFgHwnd_;
    lastWatchedFgHwnd_ = fgHwnd;
    if (fgHwnd && IsWindow(fgHwnd) && GetWindowRect(fgHwnd, &lastWatchedFgRect_)) {
        lastWatchedFgZoomed_ = (IsZoomed(fgHwnd) != FALSE);
        lastWatchedFgRectValid_ = true;
    } else {
        lastWatchedFgRectValid_ = false;
    }

    // Dismiss any open dropdown when user switches focus to another app (Alt-Tab / Win key / taskbar click).
    const ULONGLONG nowTick = GetTickCount64();
    if (!testIsolateExternalActions_ &&
        fgHwnd != prevFg &&
        controller_.openPopup() != core::TopBarPopupKind::None &&
        (nowTick - lastBarClickTickMs_) >= 150 &&
        (nowTick - lastPopupClickTickMs_) >= 150) {
        controller_.closePopup();
        renderPopup();
    }

    bool isDesktop = false;
    const std::wstring appName = queryFriendlyAppName(fgHwnd, isDesktop);
    const bool isFullscreen = isDesktop
        ? false
        : (hasKnownFullscreen
            ? knownFullscreen
            : ((fgHwnd && IsWindow(fgHwnd)) ? detectForegroundFullscreenOnMonitor(fgHwnd) : false));
    controller_.setForegroundContext(isDesktop, appName, isFullscreen);
    renderBar(true);
    syncWindowVisibilityAndZOrder(true);
}

void TopBarOverlay::onForegroundWindowChanged(HWND fgHwnd) {
    applyForegroundWindowState(fgHwnd, false, false);
}

void TopBarOverlay::onStageEmptied() {
    controller_.onStageEmptiedHoldAppName();
    renderBar();
    syncWindowVisibilityAndZOrder();
}

void TopBarOverlay::refreshNow() {
    sampleSystemMetrics(controller_.openPopup() == core::TopBarPopupKind::ResourceMonitor);
    syncAppBarState();
    renderBar();
    if (controller_.openPopup() != core::TopBarPopupKind::None) {
        renderPopup();
    }
    syncWindowVisibilityAndZOrder();
}

void TopBarOverlay::sampleWallpaperLuminance() {
    // 1. Try actual desktop wallpaper image on this monitor (top 24 DIP band matching TopBar area).
    std::wstring wallpaperPath;
    COLORREF solidBgRgb = 0;
    bool hasSolidBgRgb = false;
    IDesktopWallpaper* dw = nullptr;
    if (SUCCEEDED(CoCreateInstance(kClsidDesktopWallpaper, nullptr, CLSCTX_LOCAL_SERVER,
            __uuidof(IDesktopWallpaper), reinterpret_cast<void**>(&dw))) && dw) {
        UINT monCount = 0;
        LPWSTR chosenMonId = nullptr;
        if (SUCCEEDED(dw->GetMonitorDevicePathCount(&monCount)) && monCount > 0) {
            int64_t bestOverlap = -1;
            for (UINT idx = 0; idx < monCount; ++idx) {
                LPWSTR candId = nullptr;
                if (FAILED(dw->GetMonitorDevicePathAt(idx, &candId)) || !candId) continue;
                RECT rcMon{};
                if (SUCCEEDED(dw->GetMonitorRECT(candId, &rcMon))) {
                    RECT inter{};
                    if (IntersectRect(&inter, &rcMon, &monitorRect_)) {
                        const int64_t area = static_cast<int64_t>(inter.right - inter.left) *
                            static_cast<int64_t>(inter.bottom - inter.top);
                        if (area > bestOverlap) {
                            bestOverlap = area;
                            if (chosenMonId) CoTaskMemFree(chosenMonId);
                            chosenMonId = candId;
                            candId = nullptr;
                        }
                    }
                }
                if (candId) CoTaskMemFree(candId);
            }
            if (!chosenMonId) {
                dw->GetMonitorDevicePathAt(0, &chosenMonId);
            }
        }
        if (chosenMonId) {
            LPWSTR wpPath = nullptr;
            if (SUCCEEDED(dw->GetWallpaper(chosenMonId, &wpPath)) && wpPath) {
                wallpaperPath = wpPath;
                CoTaskMemFree(wpPath);
            }
            CoTaskMemFree(chosenMonId);
        }
        if (wallpaperPath.empty()) {
            COLORREF bg = 0;
            if (SUCCEEDED(dw->GetBackgroundColor(&bg))) {
                solidBgRgb = bg;
                hasSolidBgRgb = true;
            }
        }
        dw->Release();
    }
    if (wallpaperPath.empty() && !hasSolidBgRgb) {
        wchar_t regPath[1024]{};
        DWORD regBytes = sizeof(regPath);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"WallPaper",
                RRF_RT_REG_SZ, nullptr, regPath, &regBytes) == ERROR_SUCCESS) {
            wallpaperPath = regPath;
        }
    }

    std::error_code wpEc;
    if (!wallpaperPath.empty() && std::filesystem::exists(wallpaperPath, wpEc) && !wpEc) {
        IWICImagingFactory* wic = nullptr;
        if (SUCCEEDED(CoCreateInstance(kClsidWicImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                __uuidof(IWICImagingFactory), reinterpret_cast<void**>(&wic))) && wic) {
            IWICBitmapDecoder* decoder = nullptr;
            if (SUCCEEDED(wic->CreateDecoderFromFilename(wallpaperPath.c_str(), nullptr, GENERIC_READ,
                    WICDecodeMetadataCacheOnLoad, &decoder)) && decoder) {
                IWICBitmapFrameDecode* frame = nullptr;
                if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
                    IWICFormatConverter* conv = nullptr;
                    if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv) {
                        if (SUCCEEDED(conv->Initialize(frame, kWic32BppBgra,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                            UINT imgW = 0, imgH = 0;
                            if (SUCCEEDED(conv->GetSize(&imgW, &imgH)) && imgW > 0 && imgH > 0) {
                                const UINT screenH = static_cast<UINT>(std::max<LONG>(480, monitorRect_.bottom - monitorRect_.top));
                                const UINT bandH = std::clamp<UINT>((imgH * static_cast<UINT>(std::lround(controller_.barHeightPx()))) / screenH, 2u, imgH);
                                const UINT stride = imgW * 4u;
                                std::vector<uint8_t> bandBuf(static_cast<size_t>(stride) * bandH);
                                WICRect cropRc{ 0, 0, static_cast<INT>(imgW), static_cast<INT>(bandH) };
                                if (SUCCEEDED(conv->CopyPixels(&cropRc, stride, static_cast<UINT>(bandBuf.size()), bandBuf.data()))) {
                                    uint64_t sumR = 0, sumG = 0, sumB = 0, cnt = 0;
                                    const UINT stepX = std::max(1u, imgW / 64u);
                                    const UINT stepY = std::max(1u, bandH / 8u);
                                    for (UINT y = 0; y < bandH; y += stepY) {
                                        const uint8_t* row = bandBuf.data() + static_cast<size_t>(y) * stride;
                                        for (UINT x = 0; x < imgW; x += stepX) {
                                            const size_t off = static_cast<size_t>(x) * 4u;
                                            sumB += row[off + 0];
                                            sumG += row[off + 1];
                                            sumR += row[off + 2];
                                            ++cnt;
                                        }
                                    }
                                    if (cnt > 0) {
                                        controller_.setWallpaperSampleColor(
                                            static_cast<uint8_t>(sumR / cnt),
                                            static_cast<uint8_t>(sumG / cnt),
                                            static_cast<uint8_t>(sumB / cnt));
                                        conv->Release();
                                        frame->Release();
                                        decoder->Release();
                                        wic->Release();
                                        return;
                                    }
                                }
                            }
                        }
                        conv->Release();
                    }
                    frame->Release();
                }
                decoder->Release();
            }
            wic->Release();
        }
    }

    // 2. Solid desktop color / DWM colorization fallback (pure black RGB(0,0,0) is valid when solid mode)
    const COLORREF deskRgb = GetSysColor(COLOR_DESKTOP);
    DWORD colorization = 0;
    BOOL opaque = FALSE;
    const bool hasDwm = SUCCEEDED(DwmGetColorizationColor(&colorization, &opaque));
    uint8_t outR = 220, outG = 225, outB = 232;
    core::TopBarController::resolveWallpaperFallbackRgb(
        hasSolidBgRgb, static_cast<uint32_t>(solidBgRgb),
        wallpaperPath.empty(), static_cast<uint32_t>(deskRgb),
        hasDwm, static_cast<uint32_t>(colorization),
        outR, outG, outB);
    controller_.setWallpaperSampleColor(outR, outG, outB);
}

void TopBarOverlay::startMetricsWorker() {
    stopMetricsWorker();
    const HWND targetBar = barHwnd_;
    const HMONITOR initMon = barHwnd_
        ? MonitorFromWindow(barHwnd_, MONITOR_DEFAULTTONEAREST)
        : MonitorFromRect(&monitorRect_, MONITOR_DEFAULTTONEAREST);
    {
        std::lock_guard<std::mutex> lk(metricsMu_);
        metricsStop_ = false;
        metricsWake_ = false;
        metricsWantProcesses_ = false;
        metricsForceHardware_ = true;
        metricsTargetMon_ = initMon;
        hasPendingBrightnessWrite_ = false;
        hasPendingBtWrite_ = false;
        hasPendingWifiOp_ = false;
        pendingWifiProfile_.clear();
        pendingSnapshot_ = AsyncMetricsSnapshot{};
    }

    metricsThread_ = std::thread([this, targetBar]() {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        AudioEndpointCache workerAudio;
        TrayBridge workerTray;
        const bool cachedHasHibernate = queryHibernateSupported();
        WmiBrightnessSupport wmiBrtState = WmiBrightnessSupport::Unknown;
        uint64_t prevIn = 0;
        uint64_t prevOut = 0;
        ULONGLONG prevTick = 0;
        uint32_t hardwareCycle = 0;
        bool brtProbedOnce = false;
        bool lastHasBrt = false;
        int lastBrtPct = 70;
        bool netProbedOnce = false;
        bool lastHasWifi = false;
        bool lastWifiConnected = false;
        std::wstring lastWifiSsid;
        int lastWifiSig = 0;
        std::vector<core::TopBarWifiNetwork> lastWifiNets;
        bool lastHasBt = false;
        bool lastBtEnabled = true;
        std::vector<core::TopBarBluetoothDevice> lastBtDevs;
        std::vector<core::TopBarAudioDevice> lastAudioOut;
        std::vector<core::TopBarAudioDevice> lastAudioIn;
        std::vector<core::TopBarProcessEntry> lastTopProcs;
        bool lastHasProcs = false;
        bool lastHasNetSpeed = false;
        double lastNetUp = 0.0;
        double lastNetDown = 0.0;
        bool trayProbedOnce = false;
        std::unordered_set<std::wstring> lastHiddenIds;

        for (;;) {
            bool wantPollCycle = false;
            bool wantProcs = false;
            bool forceHw = false;
            bool doBrightnessWrite = false;
            int brightnessTarget = 70;
            bool doBtWrite = false;
            bool btTarget = false;
            bool doWifiOp = false;
            bool wifiConnect = false;
            std::wstring wifiProfile;
            HMONITOR targetMon = nullptr;
            core::TopBarPopupKind popKind = core::TopBarPopupKind::None;
            std::unordered_set<std::wstring> hiddenIds;
            {
                std::unique_lock<std::mutex> lk(metricsMu_);
                metricsCv_.wait(lk, [&]() {
                    return metricsStop_ || metricsWake_ || hasPendingBrightnessWrite_ ||
                        hasPendingBtWrite_ || hasPendingWifiOp_;
                });
                if (metricsStop_) break;
                targetMon = metricsTargetMon_;
                popKind = workerPopupKind_;
                if (hasPendingBrightnessWrite_) {
                    doBrightnessWrite = true;
                    brightnessTarget = pendingBrightnessTarget_;
                    hasPendingBrightnessWrite_ = false;
                }
                if (hasPendingBtWrite_) {
                    doBtWrite = true;
                    btTarget = pendingBtTarget_;
                    hasPendingBtWrite_ = false;
                }
                if (hasPendingWifiOp_) {
                    doWifiOp = true;
                    wifiConnect = pendingWifiConnect_;
                    wifiProfile = std::move(pendingWifiProfile_);
                    pendingWifiProfile_.clear();
                    hasPendingWifiOp_ = false;
                }
                if (metricsWake_) {
                    wantPollCycle = true;
                    metricsWake_ = false;
                    wantProcs = metricsWantProcesses_;
                    forceHw = metricsForceHardware_;
                    metricsWantProcesses_ = false;
                    metricsForceHardware_ = false;
                    hiddenIds = workerHiddenTrayIds_;
                }
            }

            if (doBrightnessWrite) {
                const int nextB = setMonitorBrightness(targetMon, brightnessTarget, wmiBrtState);
                if (nextB >= 0) {
                    brtProbedOnce = true;
                    lastHasBrt = true;
                    lastBrtPct = nextB;
                }
            }

            if (doBtWrite) {
                setBluetoothRadioOnWorker(btTarget);
                core::TopBarMetrics tmpBt{};
                probeBluetoothSnapshot(tmpBt, popKind == core::TopBarPopupKind::BluetoothMenu);
                lastHasBt = tmpBt.hasBluetooth;
                lastBtEnabled = tmpBt.bluetoothEnabled;
                if (popKind == core::TopBarPopupKind::BluetoothMenu) {
                    lastBtDevs = std::move(tmpBt.bluetoothDevices);
                }
            }

            if (doWifiOp) {
                executeWifiDisconnectOrConnect(wifiConnect, wifiProfile);
                core::TopBarMetrics tmpW{};
                probeWifiSnapshot(tmpW, true);
                lastHasWifi = tmpW.hasWifi;
                lastWifiConnected = tmpW.wifiConnected;
                lastWifiSsid = std::move(tmpW.wifiSsid);
                lastWifiSig = tmpW.wifiSignalPercent;
                lastWifiNets = std::move(tmpW.wifiNetworks);
            }

            if (!wantPollCycle) {
                // Publish immediately after hardware write so UI reflects the verified state without waiting 950ms.
                if (doBrightnessWrite || doBtWrite || doWifiOp) {
                    AsyncMetricsSnapshot quick{};
                    quick.valid = true;
                    quick.mediaPlaying = g_mediaPlayingState.load(std::memory_order_acquire);
                    quick.hasHibernate = cachedHasHibernate;
                    quick.hasWifi = lastHasWifi;
                    quick.wifiConnected = lastWifiConnected;
                    quick.wifiSsid = lastWifiSsid;
                    quick.wifiSignalPercent = lastWifiSig;
                    quick.wifiNetworks = lastWifiNets;
                    quick.hasBluetooth = lastHasBt;
                    quick.bluetoothEnabled = lastBtEnabled;
                    quick.bluetoothDevices = lastBtDevs;
                    quick.hasBrightness = lastHasBrt;
                    quick.brightnessPercent = lastBrtPct;
                    if (lastHasNetSpeed) {
                        quick.hasNetSpeed = true;
                        quick.netUpBytesPerSec = lastNetUp;
                        quick.netDownBytesPerSec = lastNetDown;
                    }
                    bool notify = false;
                    {
                        std::lock_guard<std::mutex> lk(metricsMu_);
                        if (!metricsStop_) {
                            if (pendingSnapshot_.valid && pendingSnapshot_.hasTrayApps) {
                                quick.hasTrayApps = true;
                                quick.trayApps = std::move(pendingSnapshot_.trayApps);
                            }
                            if (pendingSnapshot_.valid && pendingSnapshot_.hasAudio) {
                                quick.hasAudio = true;
                                quick.volumePercent = pendingSnapshot_.volumePercent;
                                quick.volumeMuted = pendingSnapshot_.volumeMuted;
                                quick.audioOutputDevices = std::move(pendingSnapshot_.audioOutputDevices);
                                quick.audioInputDevices = std::move(pendingSnapshot_.audioInputDevices);
                            }
                            pendingSnapshot_ = std::move(quick);
                            notify = true;
                        }
                    }
                    if (notify && targetBar && IsWindow(targetBar)) {
                        PostMessageW(targetBar, kMsgAsyncMetricsReady, 0, 0);
                    }
                }
                continue;
            }

            AsyncMetricsSnapshot snap{};
            snap.valid = true;
            GsmtcCoordinator::instance().requestRefreshIfDue(false);
            snap.mediaPlaying = g_mediaPlayingState.load(std::memory_order_acquire);
            snap.hasHibernate = cachedHasHibernate;

            // Audio volume & endpoints on worker COM MTA cache (refresh if default device switched)
            if (forceHw || popKind == core::TopBarPopupKind::VolumeMenu || (hardwareCycle % 4u == 0u)) {
                workerAudio.refreshIfDefaultChanged();
            }
            if (workerAudio.readState(snap.volumePercent, snap.volumeMuted)) {
                snap.hasAudio = true;
                if (popKind == core::TopBarPopupKind::VolumeMenu || forceHw || lastAudioOut.empty()) {
                    workerAudio.enumerateEndpoints(eRender, lastAudioOut);
                    workerAudio.enumerateEndpoints(eCapture, lastAudioIn);
                }
                snap.audioOutputDevices = lastAudioOut;
                snap.audioInputDevices = lastAudioIn;
            }

            // Network speed delta using 64-bit GetIfTable2 (immune to 4 GiB 32-bit counter wrap)
            PMIB_IF_TABLE2 tbl2 = nullptr;
            if (GetIfTable2(&tbl2) == NO_ERROR && tbl2) {
                uint64_t sumIn = 0;
                uint64_t sumOut = 0;
                for (ULONG i = 0; i < tbl2->NumEntries; ++i) {
                    const MIB_IF_ROW2& row = tbl2->Table[i];
                    if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                    if (row.InterfaceAndOperStatusFlags.FilterInterface) continue;
                    if (row.OperStatus != IfOperStatusUp) continue;
                    sumIn += row.InOctets;
                    sumOut += row.OutOctets;
                }
                FreeMibTable(tbl2);
                const ULONGLONG nowTick = GetTickCount64();
                if (prevTick != 0 && nowTick > prevTick && sumIn >= prevIn && sumOut >= prevOut) {
                    const double dtSec = static_cast<double>(nowTick - prevTick) / 1000.0;
                    if (dtSec > 0.05) {
                        lastHasNetSpeed = true;
                        lastNetDown = static_cast<double>(sumIn - prevIn) / dtSec;
                        lastNetUp = static_cast<double>(sumOut - prevOut) / dtSec;
                    }
                }
                prevIn = sumIn;
                prevOut = sumOut;
                prevTick = nowTick;
            }
            if (lastHasNetSpeed) {
                snap.hasNetSpeed = true;
                snap.netUpBytesPerSec = lastNetUp;
                snap.netDownBytesPerSec = lastNetDown;
            }

            // Wi-Fi & Bluetooth status: 8-cycle (~7.6s) idle cadence, immediate on forceHw or relevant popup
            const bool pollWifiNow = forceHw || !netProbedOnce ||
                popKind == core::TopBarPopupKind::WifiMenu ||
                popKind == core::TopBarPopupKind::ControlCenter ||
                (hardwareCycle % 8u == 0u);
            if (pollWifiNow) {
                core::TopBarMetrics tmpNet{};
                const bool wantNets = (popKind == core::TopBarPopupKind::WifiMenu);
                probeWifiSnapshot(tmpNet, wantNets);
                lastHasWifi = tmpNet.hasWifi;
                lastWifiConnected = tmpNet.wifiConnected;
                lastWifiSsid = std::move(tmpNet.wifiSsid);
                lastWifiSig = tmpNet.wifiSignalPercent;
                if (wantNets) lastWifiNets = std::move(tmpNet.wifiNetworks);
            }
            snap.hasWifi = lastHasWifi;
            snap.wifiConnected = lastWifiConnected;
            snap.wifiSsid = lastWifiSsid;
            snap.wifiSignalPercent = lastWifiSig;
            snap.wifiNetworks = lastWifiNets;

            const bool pollBtNow = forceHw || !netProbedOnce ||
                popKind == core::TopBarPopupKind::BluetoothMenu ||
                popKind == core::TopBarPopupKind::ControlCenter ||
                (hardwareCycle % 8u == 0u);
            if (pollBtNow) {
                core::TopBarMetrics tmpNet{};
                const bool wantDevs = (popKind == core::TopBarPopupKind::BluetoothMenu);
                probeBluetoothSnapshot(tmpNet, wantDevs);
                lastHasBt = tmpNet.hasBluetooth;
                lastBtEnabled = tmpNet.bluetoothEnabled;
                if (wantDevs) lastBtDevs = std::move(tmpNet.bluetoothDevices);
            }
            netProbedOnce = true;
            snap.hasBluetooth = lastHasBt;
            snap.bluetoothEnabled = lastBtEnabled;
            snap.bluetoothDevices = lastBtDevs;

            // DDC/CI + laptop WMI brightness: probe once on startup or when DisplayMenu/ControlCenter is open
            // (never poll slow DDC/CI I2C repeatedly when idle)
            if (!doBrightnessWrite && (forceHw || !brtProbedOnce ||
                popKind == core::TopBarPopupKind::DisplayMenu ||
                popKind == core::TopBarPopupKind::ControlCenter)) {
                probeMonitorBrightness(targetMon, lastHasBrt, lastBrtPct, wmiBrtState);
                brtProbedOnce = true;
            }
            snap.hasBrightness = lastHasBrt;
            snap.brightnessPercent = lastBrtPct;

            // Tray icons & NotifyIconSettings scan off UI thread (4-cycle ~3.8s idle cadence, immediate on tray menu/hidden change)
            const bool hiddenChanged = (hiddenIds != lastHiddenIds);
            if (hiddenChanged) {
                lastHiddenIds = hiddenIds;
                workerTray.setHiddenAppIds(std::move(hiddenIds));
            }
            const bool pollTrayNow = forceHw || !trayProbedOnce || hiddenChanged ||
                popKind == core::TopBarPopupKind::TrayOverflowMenu ||
                popKind == core::TopBarPopupKind::TrayAppMenu ||
                (hardwareCycle % 4u == 0u);
            if (pollTrayNow) {
                const bool trayChanged = workerTray.refresh(false);
                if (trayChanged || !trayProbedOnce || hiddenChanged) {
                    snap.hasTrayApps = true;
                    snap.trayApps = workerTray.apps();
                }
                trayProbedOnce = true;
            }

            // Optional top memory processes (ResourceMonitor popup open)
            if (wantProcs) {
                lastTopProcs.clear();
                lastHasProcs = true;
                HANDLE pSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                if (pSnap != INVALID_HANDLE_VALUE) {
                    PROCESSENTRY32W pe{};
                    pe.dwSize = sizeof(pe);
                    for (BOOL ok = Process32FirstW(pSnap, &pe); ok; ok = Process32NextW(pSnap, &pe)) {
                        if (pe.th32ProcessID == 0) continue;
                        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
                        if (!hProc) continue;
                        PROCESS_MEMORY_COUNTERS pmc{};
                        pmc.cb = sizeof(pmc);
                        if (GetProcessMemoryInfo(hProc, &pmc, sizeof(pmc))) {
                            lastTopProcs.push_back(core::TopBarProcessEntry{
                                pe.szExeFile,
                                pe.th32ProcessID,
                                static_cast<uint64_t>(pmc.WorkingSetSize),
                            });
                        }
                        CloseHandle(hProc);
                    }
                    CloseHandle(pSnap);
                    std::sort(lastTopProcs.begin(), lastTopProcs.end(),
                        [](const core::TopBarProcessEntry& a, const core::TopBarProcessEntry& b) {
                            return a.workingSetBytes > b.workingSetBytes;
                        });
                    if (lastTopProcs.size() > 6) {
                        lastTopProcs.resize(6);
                    }
                }
            }
            if (lastHasProcs) {
                snap.hasProcesses = true;
                snap.topProcesses = lastTopProcs;
            }

            ++hardwareCycle;
            bool shouldNotify = false;
            {
                std::lock_guard<std::mutex> lk(metricsMu_);
                if (!metricsStop_) {
                    // Preserve tray list if a newer snapshot hasn't been consumed yet and this cycle skipped tray refresh.
                    if (!snap.hasTrayApps && pendingSnapshot_.valid && pendingSnapshot_.hasTrayApps) {
                        snap.hasTrayApps = true;
                        snap.trayApps = std::move(pendingSnapshot_.trayApps);
                    }
                    pendingSnapshot_ = std::move(snap);
                    shouldNotify = true;
                }
            }
            if (shouldNotify && targetBar && IsWindow(targetBar)) {
                PostMessageW(targetBar, kMsgAsyncMetricsReady, 0, 0);
            }
        }

        workerAudio.release();
        if (SUCCEEDED(comHr)) CoUninitialize();
    });
}

void TopBarOverlay::stopMetricsWorker() {
    {
        std::lock_guard<std::mutex> lk(metricsMu_);
        metricsStop_ = true;
        metricsWake_ = false;
    }
    metricsCv_.notify_all();
    if (metricsThread_.joinable()) {
        metricsThread_.join();
    }
}

void TopBarOverlay::requestMetricsPoll(bool includeProcesses, bool forceHardware) {
    if (testIsolateExternalActions_ || !metricsThread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(metricsMu_);
        if (metricsStop_) return;
        metricsWake_ = true;
        metricsWantProcesses_ = metricsWantProcesses_ || includeProcesses;
        metricsForceHardware_ = metricsForceHardware_ || forceHardware;
        workerPopupKind_ = controller_.openPopup();
        workerHiddenTrayIds_ = trayBridge_.hiddenAppIds();
    }
    metricsCv_.notify_one();
}

void TopBarOverlay::applyAsyncMetricsIfReady() {
    if (testIsolateExternalActions_) return;
    AsyncMetricsSnapshot snap{};
    bool skipBrtOverwrite = false;
    bool skipBtOverwrite = false;
    {
        std::lock_guard<std::mutex> lk(metricsMu_);
        if (!pendingSnapshot_.valid) {
            // GSMTC coordinator posts kMsgAsyncMetricsReady directly when playback state flips.
            const bool livePlaying = g_mediaPlayingState.load(std::memory_order_acquire);
            if (controller_.metrics().mediaPlaying != livePlaying) {
                auto mOnly = controller_.metrics();
                mOnly.mediaPlaying = livePlaying;
                controller_.setMetrics(mOnly);
            }
            return;
        }
        snap = std::move(pendingSnapshot_);
        pendingSnapshot_ = AsyncMetricsSnapshot{};
        skipBrtOverwrite = hasPendingBrightnessWrite_;
        skipBtOverwrite = hasPendingBtWrite_;
    }

    const ULONGLONG nowTick = GetTickCount64();
    core::TopBarMetrics m = controller_.metrics();
    m.mediaPlaying = g_mediaPlayingState.load(std::memory_order_acquire);
    m.hasHibernate = snap.hasHibernate;
    if (snap.hasAudio) {
        if (!draggingVolumeSlider_ && nowTick >= volumeWriteHoldUntilMs_) {
            m.volumePercent = snap.volumePercent;
            m.volumeMuted = snap.volumeMuted;
        }
        if (!snap.audioOutputDevices.empty()) m.audioOutputDevices = std::move(snap.audioOutputDevices);
        if (!snap.audioInputDevices.empty()) m.audioInputDevices = std::move(snap.audioInputDevices);
    }
    m.hasWifi = snap.hasWifi;
    m.wifiConnected = snap.wifiConnected;
    m.wifiSsid = std::move(snap.wifiSsid);
    m.wifiSignalPercent = snap.wifiSignalPercent;
    if (!snap.wifiNetworks.empty() || controller_.openPopup() == core::TopBarPopupKind::WifiMenu) {
        m.wifiNetworks = std::move(snap.wifiNetworks);
    }
    m.hasBluetooth = snap.hasBluetooth;
    if (!skipBtOverwrite && nowTick >= btWriteHoldUntilMs_) {
        m.bluetoothEnabled = snap.bluetoothEnabled;
    }
    if (!snap.bluetoothDevices.empty() || controller_.openPopup() == core::TopBarPopupKind::BluetoothMenu) {
        m.bluetoothDevices = std::move(snap.bluetoothDevices);
    }
    m.hasBrightness = snap.hasBrightness;
    if (!skipBrtOverwrite && !draggingDisplaySlider_ && nowTick >= brightnessWriteHoldUntilMs_) {
        m.brightnessPercent = snap.brightnessPercent;
    }
    if (snap.hasNetSpeed) {
        m.netUpBytesPerSec = snap.netUpBytesPerSec;
        m.netDownBytesPerSec = snap.netDownBytesPerSec;
    }
    if (snap.hasProcesses) {
        m.topProcesses = std::move(snap.topProcesses);
    }
    if (snap.hasTrayApps) {
        trayBridge_.applyExternalSnapshot(std::move(snap.trayApps));
        m.trayApps.clear();
        m.trayApps.reserve(trayBridge_.apps().size());
        for (const auto& rec : trayBridge_.apps()) {
            core::TopBarTrayApp ta{};
            ta.id = rec.id;
            ta.displayName = rec.displayName;
            ta.tooltip = rec.tooltip;
            ta.exePath = rec.exePath;
            ta.pid = rec.pid;
            ta.isPromotedInTaskbar = rec.isPromotedInTaskbar;
            m.trayApps.push_back(std::move(ta));
        }
    }
    controller_.setMetrics(m);
}

void TopBarOverlay::sampleSystemMetrics(bool includeProcesses) {
    core::TopBarMetrics m = controller_.metrics();

    // 1. Local clock (non-blocking)
    SYSTEMTIME st{};
    GetLocalTime(&st);
    m.year = st.wYear;
    m.month = st.wMonth;
    m.day = st.wDay;
    m.dayOfWeek = st.wDayOfWeek;
    m.hour = st.wHour;
    m.minute = st.wMinute;
    static constexpr const wchar_t* kCnWeekdays[7] = { L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六" };
    m.weekdayDateText = std::to_wstring(st.wMonth) + L"月" + std::to_wstring(st.wDay) + L"日 " + kCnWeekdays[st.wDayOfWeek % 7];

    // 2. StageDeck callbacks
    if (callbacks_.queryStagingEnabled) {
        m.stagingEnabled = callbacks_.queryStagingEnabled();
    }
    if (callbacks_.queryStripAlwaysVisible) {
        m.stripAlwaysVisible = callbacks_.queryStripAlwaysVisible();
    }
    if (callbacks_.queryManagedGroups) {
        m.managedGroups = callbacks_.queryManagedGroups();
    }

    // 3. IME / Keyboard layout state
    if (const HWND fg = GetForegroundWindow()) {
        const DWORD tid = GetWindowThreadProcessId(fg, nullptr);
        const HKL hkl = GetKeyboardLayout(tid);
        const WORD langId = LOWORD(reinterpret_cast<uintptr_t>(hkl));
        const bool isChineseLayout = ((langId & 0xFFu) == LANG_CHINESE);
        if (!isChineseLayout) {
            m.isChineseIme = false;
        } else {
            m.isChineseIme = true;
            if (const HWND imeWnd = ImmGetDefaultIMEWnd(fg)) {
                DWORD_PTR imeRes = 0;
                if (SendMessageTimeoutW(imeWnd, WM_IME_CONTROL, 0x0005 /*IMC_GETOPENSTATUS*/, 0,
                        SMTO_ABORTIFHUNG, 12, &imeRes)) {
                    m.isChineseIme = (imeRes != 0);
                }
            }
        }
    }

    // 4. CPU usage delta
    FILETIME ftIdle{}, ftKernel{}, ftUser{};
    if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) {
        const uint64_t curIdle = fileTimeToU64(ftIdle);
        const uint64_t curKernel = fileTimeToU64(ftKernel);
        const uint64_t curUser = fileTimeToU64(ftUser);
        if (prevCpuKernel_ != 0 || prevCpuUser_ != 0) {
            const uint64_t dIdle = curIdle - prevCpuIdle_;
            const uint64_t dTotal = (curKernel - prevCpuKernel_) + (curUser - prevCpuUser_);
            if (dTotal > 0 && dTotal >= dIdle) {
                m.cpuPercent = std::clamp(static_cast<int>(((dTotal - dIdle) * 100ull) / dTotal), 0, 100);
            }
        }
        prevCpuIdle_ = curIdle;
        prevCpuKernel_ = curKernel;
        prevCpuUser_ = curUser;
    }

    // 5. Memory usage
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        m.memPercent = std::clamp(static_cast<int>(ms.dwMemoryLoad), 0, 100);
    }

    // 6. System disk (C:\) usage
    ULARGE_INTEGER freeAvail{}, totalBytes{}, totalFree{};
    if (GetDiskFreeSpaceExW(L"C:\\", &freeAvail, &totalBytes, &totalFree) && totalBytes.QuadPart > 0) {
        const uint64_t used = totalBytes.QuadPart - std::min(totalBytes.QuadPart, totalFree.QuadPart);
        m.ssdPercent = std::clamp(static_cast<int>((used * 100ull) / totalBytes.QuadPart), 0, 100);
    }

    // 7. Power / Battery status
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps)) {
        m.acOnline = (sps.ACLineStatus != 0);
        m.hasBattery = ((sps.BatteryFlag & 128) == 0 && sps.BatteryFlag != 255);
        m.batteryPercent = (sps.BatteryLifePercent <= 100) ? static_cast<int>(sps.BatteryLifePercent) : 100;
        m.batteryRemainingMinutes = (sps.BatteryLifeTime != static_cast<DWORD>(-1))
            ? static_cast<int>(sps.BatteryLifeTime / 60u)
            : -1;
    }

    controller_.setMetrics(m);

    if (testIsolateExternalActions_) {
        trayBridge_.refresh(true);
        auto mIso = controller_.metrics();
        mIso.trayApps.clear();
        mIso.trayApps.reserve(trayBridge_.apps().size());
        for (const auto& rec : trayBridge_.apps()) {
            core::TopBarTrayApp ta{};
            ta.id = rec.id;
            ta.displayName = rec.displayName;
            ta.tooltip = rec.tooltip;
            ta.exePath = rec.exePath;
            ta.pid = rec.pid;
            ta.isPromotedInTaskbar = rec.isPromotedInTaskbar;
            mIso.trayApps.push_back(std::move(ta));
        }
        if (includeProcesses) {
            mIso.topProcesses.clear();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32W pe{};
                pe.dwSize = sizeof(pe);
                for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
                    if (pe.th32ProcessID == 0) continue;
                    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
                    if (!hProc) continue;
                    PROCESS_MEMORY_COUNTERS pmc{};
                    pmc.cb = sizeof(pmc);
                    if (GetProcessMemoryInfo(hProc, &pmc, sizeof(pmc))) {
                        mIso.topProcesses.push_back(core::TopBarProcessEntry{
                            pe.szExeFile,
                            pe.th32ProcessID,
                            static_cast<uint64_t>(pmc.WorkingSetSize),
                        });
                    }
                    CloseHandle(hProc);
                }
                CloseHandle(snap);
                std::sort(mIso.topProcesses.begin(), mIso.topProcesses.end(),
                    [](const core::TopBarProcessEntry& a, const core::TopBarProcessEntry& b) {
                        return a.workingSetBytes > b.workingSetBytes;
                    });
                if (mIso.topProcesses.size() > 6) {
                    mIso.topProcesses.resize(6);
                }
            }
        }
        controller_.setMetrics(mIso);
        return;
    }

    // Apply latest cached worker results and kick next non-blocking hardware/tray poll off UI thread.
    applyAsyncMetricsIfReady();
    requestMetricsPoll(includeProcesses, false);
}

std::wstring TopBarOverlay::computeBarRenderKey() const {
    const auto& m = controller_.metrics();
    const auto& cfg = controller_.config();
    uint64_t trayHash = 14695981039346656037ull;
    for (const auto& t : m.trayApps) {
        for (wchar_t ch : t.id) trayHash = (trayHash ^ static_cast<uint64_t>(ch)) * 1099511628211ull;
        trayHash = (trayHash ^ static_cast<uint64_t>(t.pid)) * 1099511628211ull;
        trayHash = (trayHash ^ (t.isPromotedInTaskbar ? 1ull : 0ull)) * 1099511628211ull;
    }
    uint64_t cfgIconsHash = 14695981039346656037ull;
    for (const auto& id : cfg.iconOrder) {
        for (wchar_t ch : id) cfgIconsHash = (cfgIconsHash ^ static_cast<uint64_t>(ch)) * 1099511628211ull;
        cfgIconsHash = (cfgIconsHash ^ 0xFFull) * 1099511628211ull;
    }
    cfgIconsHash = (cfgIconsHash ^ 0xFEull) * 1099511628211ull;
    for (const auto& id : cfg.hiddenIcons) {
        for (wchar_t ch : id) cfgIconsHash = (cfgIconsHash ^ static_cast<uint64_t>(ch)) * 1099511628211ull;
        cfgIconsHash = (cfgIconsHash ^ 0xFDull) * 1099511628211ull;
    }
    std::wostringstream ss;
    ss << controller_.useDarkForeground() << L'|'
       << controller_.isBarVisible() << L'|'
       << controller_.foregroundIsDesktop() << L'|'
       << controller_.activeAppName() << L'|'
       << static_cast<int>(controller_.openPopup()) << L'|'
       << static_cast<int>(controller_.hoveredBarItem()) << L'|'
       << controller_.hoveredTrayIndex() << L'|'
       << controller_.trayExpanded() << L'|'
       << m.hour << L':' << m.minute << L'|'
       << m.weekdayDateText << L'|'
       << m.isChineseIme << L'|'
       << m.stagingEnabled << L'|'
       << m.cpuPercent << L',' << m.memPercent << L',' << m.ssdPercent << L'|'
       << m.acOnline << L',' << m.hasBattery << L',' << m.batteryPercent << L'|'
       << m.volumeMuted << L',' << m.volumePercent << L'|'
       << m.mediaPlaying << L',' << m.hasWifi << L',' << m.wifiConnected << L',' << m.wifiSignalPercent << L'|'
       << m.hasBluetooth << L',' << m.bluetoothEnabled << L',' << cfgIconsHash << L'|'
       << m.trayApps.size() << L':' << trayHash << L'|'
       << core::TopBarController::formatByteRate(m.netUpBytesPerSec) << L'|'
       << core::TopBarController::formatByteRate(m.netDownBytesPerSec) << L'|'
       << static_cast<int>(std::lround(controller_.screenWidthPx())) << L'x'
       << static_cast<int>(std::lround(controller_.barHeightPx()));
    return ss.str();
}

const PreviewPixels& TopBarOverlay::lastBarBitmap() const noexcept {
    if (lastBarPixelsDirty_ && barHwnd_) {
        try {
            if (renderer_.copyBarPixels(barHwnd_, lastBarPixels_)) {
                lastBarPixelsDirty_ = false;
            }
        } catch (...) {
        }
    }
    return lastBarPixels_;
}

bool TopBarOverlay::renderBar(bool skipIfUnchanged) {
    if (!barHwnd_) return false;
    const std::wstring renderKey = computeBarRenderKey();
    if (skipIfUnchanged && !lastBarRenderKey_.empty() && renderKey == lastBarRenderKey_) {
        return true;
    }

    const int w = std::max(1, static_cast<int>(std::lround(controller_.screenWidthPx())));
    const int h = std::max(1, static_cast<int>(std::lround(controller_.barHeightPx())));
    // Avoid 553 KB per-paint CPU readback copy; lastBarBitmap() populates lazily on demand.
    if (!renderer_.renderBar(barHwnd_, controller_, trayBridge_.apps(), nullptr)) {
        return false;
    }

    BOOL ok = TRUE;
    if (renderer_.isAcrylicActive(barHwnd_)) {
        SetWindowPos(barHwnd_, HWND_TOPMOST, monitorRect_.left, monitorRect_.top, w, h, SWP_NOACTIVATE);
    } else {
        HDC srcDc = renderer_.fallbackDc(barHwnd_);
        if (!srcDc) return false;
        HDC screenDc = GetDC(nullptr);
        POINT ptDst{ monitorRect_.left, monitorRect_.top };
        SIZE szWnd{ w, h };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        ok = UpdateLayeredWindow(barHwnd_, screenDc, &ptDst, &szWnd, srcDc, &ptSrc, 0, &bf, ULW_ALPHA);
        ReleaseDC(nullptr, screenDc);
    }

    if (ok) {
        ++barPaintCount_;
        lastBarRenderKey_ = renderKey;
        lastBarPixelsDirty_ = true;
    }
    return ok != FALSE;
}

int TopBarOverlay::popupPadPx() const noexcept {
    return renderer_.isAcrylicActive(popupHwnd_)
        ? std::max(12, static_cast<int>(std::lround(22.0f * dpiScale_)))
        : std::max(4, static_cast<int>(std::lround(10.0f * dpiScale_)));
}

void TopBarOverlay::onPopupAnimTick(double nowMs) {
    if (controller_.openPopup() == core::TopBarPopupKind::None) {
        popupGlintDirty_ = false;
        popupPacer_.setAnimating(false);
        return;
    }
    if (lastPopupAnimMs_ <= 0.0) lastPopupAnimMs_ = nowMs;
    const double dtSec = std::clamp((nowMs - lastPopupAnimMs_) / 1000.0, 1.0 / 240.0, 0.05);
    lastPopupAnimMs_ = nowMs;
    popupPhaseTimeSec_ += static_cast<float>(dtSec);

    const bool a1 = popupOpenSpring_.active && popupOpenSpring_.advance(dtSec);
    const bool a2 = popupMeniscusSpring_.active && popupMeniscusSpring_.advance(dtSec);
    popupGlintDirty_ = false;
    renderPopup(false);
    popupPacer_.setAnimating(a1 || a2 || popupGlintDirty_);
}

void TopBarOverlay::setPopupLiveBackdropEnabled(bool enable, int popX, int popY, int cw, int ch) {
    if (!popupHwnd_) {
        popupLiveBackdropOn_ = false;
        return;
    }
    const bool want = enable && !allowCapture_ && !testIsolateExternalActions_ &&
        popupExcludeFromCaptureOk_ && renderer_.isAcrylicActive(popupHwnd_) && cw > 0 && ch > 0;
    if (!want) {
        if (popupLiveBackdropOn_) {
            renderer_.setPopupLiveBackdrop(popupHwnd_, false, nullptr, 0, 0, 0, 0, 0);
            popupLiveBackdropOn_ = false;
        }
        return;
    }
    renderer_.setPopupLiveBackdrop(popupHwnd_, true, popupHwnd_, kMsgPopupBackdropFrame, popX, popY, cw, ch);
    popupLiveBackdropOn_ = true;
}

bool TopBarOverlay::renderPopup(bool forceSettled) {
    if (!popupHwnd_) return false;
    const auto curKind = controller_.openPopup();
    if (curKind == core::TopBarPopupKind::None) {
        setPopupLiveBackdropEnabled(false);
        draggingVolumeSlider_ = false;
        draggingDisplaySlider_ = false;
        wasOutsideBtnDown_ = false;
        popupGlintDirty_ = false;
        lastPopupKind_ = core::TopBarPopupKind::None;
        lastCapturedPopRect_ = RECT{};
        lastPopWindowRect_ = RECT{};
        lastPopZAfter_ = nullptr;
        lastPopShown_ = false;
        cursorInPopX_ = -9999.0f;
        cursorInPopY_ = -9999.0f;
        cursorGlintAlpha_ = 0.0f;
        popupOpenSpring_.snap(0.0f);
        popupMeniscusSpring_.snap(0.0f);
        popupPacer_.setAnimating(false);
        if (barHwnd_ && outsideWatchActive_) {
            KillTimer(barHwnd_, kTimerPopupOutsideWatch);
            outsideWatchActive_ = false;
        }
        if (IsWindowVisible(popupHwnd_)) {
            ShowWindow(popupHwnd_, SW_HIDE);
        }
        return true;
    }

    if (barHwnd_ && !outsideWatchActive_ && !testIsolateExternalActions_) {
        outsideWatchActive_ = true;
        wasOutsideBtnDown_ = false;
        // Flush latched key bits so clicks/Escape from before opening don't immediately self-dismiss.
        (void)GetAsyncKeyState(VK_ESCAPE);
        (void)GetAsyncKeyState(VK_LBUTTON);
        (void)GetAsyncKeyState(VK_RBUTTON);
        SetTimer(barHwnd_, kTimerPopupOutsideWatch, kPopupOutsideWatchIntervalMs, nullptr);
    }

    const auto& layout = controller_.popupLayout();
    const bool glassOn = renderer_.isAcrylicActive(popupHwnd_);
    const int pad = popupPadPx();
    const int bodyW = std::max(64, static_cast<int>(std::lround(layout.bounds.width())));
    const int bodyH = std::max(64, static_cast<int>(std::lround(layout.bounds.height())));
    const int cw = bodyW + pad * 2;
    const int ch = bodyH + pad * 2;
    const int popX = monitorRect_.left + static_cast<int>(std::lround(layout.bounds.left)) - pad;
    const int popY = monitorRect_.top + static_cast<int>(std::lround(layout.bounds.top)) - pad;
    const RECT desiredPopRect{ popX, popY, popX + cw, popY + ch };

    const bool kindChanged = (curKind != lastPopupKind_);
    const bool notVisibleYet = (IsWindowVisible(popupHwnd_) == FALSE);
    const bool boundsChanged =
        std::abs(popX - lastCapturedPopRect_.left) > 2 ||
        std::abs(popY - lastCapturedPopRect_.top) > 2 ||
        std::abs(cw - (lastCapturedPopRect_.right - lastCapturedPopRect_.left)) > 2 ||
        std::abs(ch - (lastCapturedPopRect_.bottom - lastCapturedPopRect_.top)) > 2;

    if (kindChanged) {
        if (lastPopupKind_ == core::TopBarPopupKind::None) {
            popupOpenSpring_.snap(0.42f);
            popupOpenSpring_.animateTo(1.0f, 17.5f, 0.72f);
            popupMeniscusSpring_.snap(0.0f);
            popupMeniscusSpring_.velocity = 11.5f;
            popupMeniscusSpring_.animateTo(0.0f, 15.0f, 0.56f);
        } else {
            if (popupOpenSpring_.value < 0.78f) popupOpenSpring_.snap(0.78f);
            popupOpenSpring_.animateTo(1.0f, 20.0f, 0.75f);
            popupMeniscusSpring_.velocity = 7.0f;
            popupMeniscusSpring_.animateTo(0.0f, 15.0f, 0.56f);
        }
        lastPopupAnimMs_ = currentQpcMs();
        lastPopupKind_ = curKind;
    }

    if (forceSettled) {
        popupOpenSpring_.snap(1.0f);
        popupMeniscusSpring_.snap(0.0f);
    }

    if (kindChanged || notVisibleYet || boundsChanged ||
        (glassOn && !renderer_.hasPopupBackdropForSize(popupHwnd_, cw, ch))) {
        if (allowCapture_ && IsWindowVisible(popupHwnd_)) {
            ShowWindow(popupHwnd_, SW_HIDE);
            lastPopShown_ = false;
            DwmFlush();
        }
        SetWindowPos(popupHwnd_, nullptr, popX, popY, cw, ch, SWP_NOZORDER | SWP_NOACTIVATE);
        lastPopWindowRect_ = desiredPopRect;
        if (glassOn) {
            renderer_.capturePopupBackdrop(popupHwnd_, popX, popY, cw, ch, testIsolateExternalActions_);
            setPopupLiveBackdropEnabled(true, popX, popY, cw, ch);
        }
        lastCapturedPopRect_ = desiredPopRect;
    }

    const float p = forceSettled ? 1.0f : std::clamp(popupOpenSpring_.value, 0.0f, 1.12f);
    const float scaleX = forceSettled ? 1.0f : (0.90f + 0.10f * std::min(p, 1.04f));
    const float scaleY = forceSettled ? 1.0f : (0.84f + 0.16f * p);
    const float opacity = forceSettled ? 1.0f : std::clamp(0.45f + 0.55f * p, 0.45f, 1.0f);
    const float translateY = forceSettled ? 0.0f : (-5.0f * dpiScale_ * std::max(0.0f, 1.0f - p));
    const float archPx = forceSettled ? 0.0f : (std::clamp(popupMeniscusSpring_.value, -8.0f, 12.0f) * dpiScale_);
    const float fluidEnergy = forceSettled ? 0.0f
        : std::clamp(std::fabs(popupOpenSpring_.velocity) * 0.14f + std::fabs(popupMeniscusSpring_.value) * 0.10f, 0.0f, 1.0f);

    const bool wantReadback = (forceSettled || testIsolateExternalActions_);
    if (!renderer_.renderPopupGlass(
            popupHwnd_, controller_, trayBridge_.apps(), pad,
            scaleX, scaleY, opacity, translateY, archPx, fluidEnergy, popupPhaseTimeSec_,
            cursorInPopX_, cursorInPopY_, cursorGlintAlpha_,
            wantReadback ? &lastPopupPixels_ : nullptr,
            wantReadback)) {
        return false;
    }

    BOOL ok = TRUE;
    const HWND zInsertAfter = (barHwnd_ && IsWindow(barHwnd_)) ? barHwnd_ : HWND_TOPMOST;
    const bool zWrong = (zInsertAfter != lastPopZAfter_) ||
        (zInsertAfter == barHwnd_ && !glass_ui::isWindowStrictlyAbove(barHwnd_, popupHwnd_));
    const bool needShowOrMove = !lastPopShown_ || notVisibleYet ||
        !EqualRect(&desiredPopRect, &lastPopWindowRect_) || zWrong;

    if (glassOn) {
        if (needShowOrMove) {
            ok = SetWindowPos(popupHwnd_, zInsertAfter, popX, popY, cw, ch, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (ok) {
                lastPopWindowRect_ = desiredPopRect;
                lastPopZAfter_ = zInsertAfter;
                lastPopShown_ = true;
            }
        }
    } else {
        HDC srcDc = renderer_.fallbackDc(popupHwnd_);
        if (!srcDc) return false;
        HDC screenDc = GetDC(nullptr);
        POINT ptDst{ popX, popY };
        SIZE szWnd{ cw, ch };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = static_cast<BYTE>(std::lround(std::clamp(opacity, 0.0f, 1.0f) * 255.0f));
        bf.AlphaFormat = AC_SRC_ALPHA;
        ok = UpdateLayeredWindow(popupHwnd_, screenDc, &ptDst, &szWnd, srcDc, &ptSrc, 0, &bf, ULW_ALPHA);
        ReleaseDC(nullptr, screenDc);
        if (ok && (!lastPopShown_ || notVisibleYet || zWrong)) {
            SetWindowPos(popupHwnd_, zInsertAfter, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            lastPopWindowRect_ = desiredPopRect;
            lastPopZAfter_ = zInsertAfter;
            lastPopShown_ = true;
        }
    }

    if (ok) {
        ++popupPaintCount_;
    }
    popupPacer_.setAnimating(!forceSettled && (popupOpenSpring_.active || popupMeniscusSpring_.active || popupGlintDirty_));
    return ok != FALSE;
}

void TopBarOverlay::syncWindowVisibilityAndZOrder(bool forceTopmost) {
    if (!barHwnd_) return;
    if (controller_.isBarVisible()) {
        const bool wasVisible = (IsWindowVisible(barHwnd_) != FALSE);
        if (!wasVisible) {
            ShowWindow(barHwnd_, SW_SHOWNOACTIVATE);
        }
        const bool lostTopmost = ((GetWindowLongPtrW(barHwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
        const bool popupAboveBar = popupHwnd_ && IsWindowVisible(popupHwnd_) &&
            !glass_ui::isWindowStrictlyAbove(barHwnd_, popupHwnd_);
        if (forceTopmost || !wasVisible || lostTopmost || popupAboveBar) {
            SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    } else {
        if (IsWindowVisible(barHwnd_)) {
            ShowWindow(barHwnd_, SW_HIDE);
        }
    }

    if (popupHwnd_) {
        if (controller_.openPopup() != core::TopBarPopupKind::None) {
            const HWND zInsertAfter = (barHwnd_ && IsWindow(barHwnd_) && IsWindowVisible(barHwnd_)) ? barHwnd_ : HWND_TOPMOST;
            const bool popVisible = (IsWindowVisible(popupHwnd_) != FALSE);
            const bool popAboveBar = (zInsertAfter == barHwnd_) && !glass_ui::isWindowStrictlyAbove(barHwnd_, popupHwnd_);
            if (forceTopmost || !popVisible || popAboveBar) {
                SetWindowPos(popupHwnd_, zInsertAfter, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                lastPopZAfter_ = zInsertAfter;
                lastPopShown_ = true;
            }
        } else if (IsWindowVisible(popupHwnd_)) {
            ShowWindow(popupHwnd_, SW_HIDE);
            lastPopShown_ = false;
        }
    }
}

void TopBarOverlay::executeAction(core::TopBarActionId action, int param) {
    if (action == core::TopBarActionId::None) return;
    lastExecutedAction_ = action;
    lastExecutedActionParam_ = param;

    // 1. In-process StageDeck & TopBar actions (always safe to run directly)
    switch (action) {
    case core::TopBarActionId::ToggleStageDeck:
    case core::TopBarActionId::ControlToggleStageDeck:
        if (callbacks_.onToggleStaging) callbacks_.onToggleStaging();
        sampleSystemMetrics(false);
        return;

    case core::TopBarActionId::ControlToggleStripAlwaysVisible:
        if (callbacks_.onToggleStripAlwaysVisible) callbacks_.onToggleStripAlwaysVisible();
        sampleSystemMetrics(false);
        return;

    case core::TopBarActionId::ControlCycleTopBarMode: {
        const auto cur = controller_.displayMode();
        const auto next = (cur == core::TopBarDisplayMode::AlwaysVisible)
            ? core::TopBarDisplayMode::AutoHide
            : (cur == core::TopBarDisplayMode::AutoHide)
                ? core::TopBarDisplayMode::HideOnFullscreen
                : core::TopBarDisplayMode::AlwaysVisible;
        controller_.setDisplayMode(next);
        syncAppBarState();
        if (callbacks_.onDisplayModeCycled) callbacks_.onDisplayModeCycled(next);
        return;
    }

    case core::TopBarActionId::OpenStageDeckSettings:
        if (callbacks_.onOpenStageDeckSettings) callbacks_.onOpenStageDeckSettings();
        return;

    case core::TopBarActionId::ControlRescueRestoreAll:
        if (callbacks_.onRescueRestoreAll) callbacks_.onRescueRestoreAll();
        sampleSystemMetrics(false);
        return;

    case core::TopBarActionId::SwitchManagedGroup:
        if (callbacks_.onSwitchManagedGroup && param > 0) {
            callbacks_.onSwitchManagedGroup(static_cast<uint64_t>(param));
        }
        return;

    case core::TopBarActionId::CalendarPrevMonth:
    case core::TopBarActionId::CalendarNextMonth:
    case core::TopBarActionId::CalendarToday:
        return;

    case core::TopBarActionId::TrayHideFromTopBar:
        if (param >= 0 && static_cast<size_t>(param) < trayBridge_.apps().size()) {
            trayBridge_.hideApp(trayBridge_.apps()[static_cast<size_t>(param)].id);
            sampleSystemMetrics(false);
        }
        return;

    case core::TopBarActionId::TrayOpenContextMenu:
        if (param >= 0 && static_cast<size_t>(param) < trayBridge_.apps().size()) {
            if (testIsolateExternalActions_ || !trayBridge_.tryShowNativeContextMenu(trayBridge_.apps()[static_cast<size_t>(param)])) {
                controller_.openTrayAppContextMenu(param, controller_.trayAnchorCenterX(param));
            }
        }
        return;

    default:
        break;
    }

    // 2. Volume, Brightness & IME adjustments: update metrics immediately; only touch OS audio/shell when not in isolated test mode
    auto m = controller_.metrics();
    if (action == core::TopBarActionId::ImeToggleLanguage) {
        m.isChineseIme = !m.isChineseIme;
        controller_.setMetrics(m);
        if (testIsolateExternalActions_) return;
        if (const HWND fg = GetForegroundWindow()) {
            if (const HWND imeWnd = ImmGetDefaultIMEWnd(fg)) {
                SendMessageTimeoutW(imeWnd, WM_IME_CONTROL, 0x0006 /*IMC_SETOPENSTATUS*/,
                    m.isChineseIme ? 1 : 0, SMTO_ABORTIFHUNG, 50, nullptr);
            }
        }
        return;
    }

    if (action == core::TopBarActionId::VolumeToggleMute) {
        m.volumeMuted = !m.volumeMuted;
        controller_.setMetrics(m);
        volumeWriteHoldUntilMs_ = GetTickCount64() + 1200;
        if (testIsolateExternalActions_ || !audioCache_) return;
        audioCache_->writeState(-1, false, true, m.volumeMuted);
        return;
    }
    if (action == core::TopBarActionId::VolumeDown10) {
        m.volumePercent = std::clamp(m.volumePercent - 10, 0, 100);
        controller_.setMetrics(m);
        volumeWriteHoldUntilMs_ = GetTickCount64() + 1200;
        if (testIsolateExternalActions_ || !audioCache_) return;
        audioCache_->writeState(m.volumePercent, false, false, false);
        return;
    }
    if (action == core::TopBarActionId::VolumeUp10) {
        m.volumePercent = std::clamp(m.volumePercent + 10, 0, 100);
        controller_.setMetrics(m);
        volumeWriteHoldUntilMs_ = GetTickCount64() + 1200;
        if (testIsolateExternalActions_ || !audioCache_) return;
        audioCache_->writeState(m.volumePercent, false, false, false);
        return;
    }
    if (action == core::TopBarActionId::VolumeSetLevel) {
        m.volumePercent = std::clamp(param, 0, 100);
        m.volumeMuted = false;
        controller_.setMetrics(m);
        volumeWriteHoldUntilMs_ = GetTickCount64() + 1200;
        if (testIsolateExternalActions_ || !audioCache_) return;
        audioCache_->writeState(m.volumePercent, false, true, false);
        return;
    }
    if (action == core::TopBarActionId::BrightnessSetLevel ||
        action == core::TopBarActionId::BrightnessDown10 ||
        action == core::TopBarActionId::BrightnessUp10) {
        const int targetBrt = (action == core::TopBarActionId::BrightnessSetLevel)
            ? std::clamp(param, 0, 100)
            : std::clamp(m.brightnessPercent + ((action == core::TopBarActionId::BrightnessUp10) ? 10 : -10), 0, 100);
        m.brightnessPercent = targetBrt;
        controller_.setMetrics(m);
        brightnessWriteHoldUntilMs_ = GetTickCount64() + 1800;
        if (testIsolateExternalActions_ || !m.hasBrightness) return;
        {
            std::lock_guard<std::mutex> lk(metricsMu_);
            if (!metricsStop_ && metricsThread_.joinable()) {
                pendingBrightnessTarget_ = targetBrt;
                hasPendingBrightnessWrite_ = true;
                metricsCv_.notify_one();
                return;
            }
        }
        return;
    }

    if (testIsolateExternalActions_) {
        return;
    }

    // 3. Real OS shell & system actions (only executed on real user interaction)
    switch (action) {
    case core::TopBarActionId::MediaPrev:
    case core::TopBarActionId::MediaPlayPause:
    case core::TopBarActionId::MediaNext:
        triggerGsmtcAction(action);
        break;
    case core::TopBarActionId::DesktopOpenExplorer:
        ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::DesktopRefresh:
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        break;
    case core::TopBarActionId::OpenDesktopFolder: {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
            ShellExecuteW(nullptr, L"open", p, nullptr, nullptr, SW_SHOWNORMAL);
            CoTaskMemFree(p);
        }
        break;
    }
    case core::TopBarActionId::OpenDocumentsFolder: {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p)) && p) {
            ShellExecuteW(nullptr, L"open", p, nullptr, nullptr, SW_SHOWNORMAL);
            CoTaskMemFree(p);
        }
        break;
    }
    case core::TopBarActionId::OpenThisPc:
        ShellExecuteW(nullptr, L"open", L"explorer.exe", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenRunDialog:
        ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:::{2559a1f3-21d7-11d4-bdaf-00c04f60b9f0}", nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenTaskView:
        ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:::{3080F90D-D7AD-11D9-BD98-0000947B0257}", nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::MinimizeAllWindows:
        if (HWND shellTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            PostMessageW(shellTray, WM_COMMAND, 419 /*MIN_ALL*/, 0);
        }
        break;
    case core::TopBarActionId::OpenSearch:
        ShellExecuteW(nullptr, L"open", L"search-ms:", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenAboutSystem:
        ShellExecuteW(nullptr, L"open", L"ms-settings:about", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenSystemSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenMicrosoftStore:
        ShellExecuteW(nullptr, L"open", L"ms-windows-store:", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenTaskManager:
    case core::TopBarActionId::ResourceOpenTaskManager:
        ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::ImeOpenEmojiPanel: {
        INPUT inputs[4]{};
        inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
        inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = VK_OEM_PERIOD;
        inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = VK_OEM_PERIOD; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
        inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(4, inputs, sizeof(INPUT));
        break;
    }
    case core::TopBarActionId::ImeOpenTouchKeyboard:
        ShellExecuteW(nullptr, L"open", L"osk.exe", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::ImeOpenTypingSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:typing", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::DisplayOpenSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:display", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::DisplayOpenColorsSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:colors", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::DisplayOpenNightLight:
        ShellExecuteW(nullptr, L"open", L"ms-settings:nightlight", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::DisplayOpenProject:
        ShellExecuteW(nullptr, L"open", L"DisplaySwitch.exe", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::PowerOpenSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:powersleep", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::VolumeOpenSoundSettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::LockWorkstation:
        LockWorkStation();
        break;
    case core::TopBarActionId::SleepSystem:
        ShellExecuteW(nullptr, L"open", L"rundll32.exe", L"powrprof.dll,SetSuspendState 0,1,0", nullptr, SW_HIDE);
        break;
    case core::TopBarActionId::HibernateSystem:
        executeHibernateSuspend(true);
        break;
    case core::TopBarActionId::RestartSystem:
        ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/r /t 0", nullptr, SW_HIDE);
        break;
    case core::TopBarActionId::ShutdownSystem:
        ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/s /t 0", nullptr, SW_HIDE);
        break;
    case core::TopBarActionId::SignOutUser:
        ExitWindowsEx(EWX_LOGOFF, 0);
        break;
    case core::TopBarActionId::BluetoothToggle: {
        auto m2 = controller_.metrics();
        const bool nextOn = !m2.bluetoothEnabled;
        m2.bluetoothEnabled = nextOn;
        controller_.setMetrics(m2);
        btWriteHoldUntilMs_ = GetTickCount64() + 2500;
        {
            std::lock_guard<std::mutex> lk(metricsMu_);
            if (!metricsStop_ && metricsThread_.joinable()) {
                pendingBtTarget_ = nextOn;
                hasPendingBtWrite_ = true;
                metricsCv_.notify_one();
            }
        }
        break;
    }
    case core::TopBarActionId::BluetoothOpenSettings:
    case core::TopBarActionId::ControlOpenBluetooth:
        ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::WifiDisconnect:
        {
            std::lock_guard<std::mutex> lk(metricsMu_);
            if (!metricsStop_ && metricsThread_.joinable()) {
                pendingWifiConnect_ = false;
                pendingWifiProfile_.clear();
                hasPendingWifiOp_ = true;
                metricsCv_.notify_one();
            }
        }
        break;
    case core::TopBarActionId::WifiConnectIndex: {
        const auto m2 = controller_.metrics();
        if (param >= 0 && static_cast<size_t>(param) < m2.wifiNetworks.size()) {
            const auto& net = m2.wifiNetworks[static_cast<size_t>(param)];
            if (net.profileName.empty()) {
                // Unsaved Wi-Fi requires credentials UI in Windows Settings.
                ShellExecuteW(nullptr, L"open", L"ms-settings:network-wifi", nullptr, nullptr, SW_SHOWNORMAL);
            } else {
                std::lock_guard<std::mutex> lk(metricsMu_);
                if (!metricsStop_ && metricsThread_.joinable()) {
                    pendingWifiConnect_ = true;
                    pendingWifiProfile_ = net.profileName;
                    hasPendingWifiOp_ = true;
                    metricsCv_.notify_one();
                }
            }
        }
        break;
    }
    case core::TopBarActionId::WifiOpenSettings:
    case core::TopBarActionId::ControlOpenWifi:
        ShellExecuteW(nullptr, L"open", L"ms-settings:network-wifi", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::TrayOpenApp:
        if (param >= 0 && static_cast<size_t>(param) < trayBridge_.apps().size()) {
            trayBridge_.activateApp(trayBridge_.apps()[static_cast<size_t>(param)], callbacks_.onActivateAppByPidOrExe);
        }
        break;
    case core::TopBarActionId::TrayOpenFolder:
        if (param >= 0 && static_cast<size_t>(param) < trayBridge_.apps().size()) {
            trayBridge_.openAppFolder(trayBridge_.apps()[static_cast<size_t>(param)]);
        }
        break;
    case core::TopBarActionId::TrayToggleTaskbarPromoted:
        if (param >= 0 && static_cast<size_t>(param) < trayBridge_.apps().size()) {
            const auto rec = trayBridge_.apps()[static_cast<size_t>(param)];
            trayBridge_.setTaskbarPromoted(rec, !rec.isPromotedInTaskbar);
            sampleSystemMetrics(false);
        }
        break;
    case core::TopBarActionId::TrayQuitAppProcess:
        if (param >= 0 && static_cast<size_t>(param) < trayBridge_.apps().size()) {
            trayBridge_.closeBackgroundProcess(trayBridge_.apps()[static_cast<size_t>(param)]);
            sampleSystemMetrics(false);
        }
        break;
    case core::TopBarActionId::AudioSelectOutputDevice:
    case core::TopBarActionId::AudioSelectInputDevice: {
        if (audioCache_) {
            auto m2 = controller_.metrics();
            const auto& list = (action == core::TopBarActionId::AudioSelectOutputDevice)
                ? m2.audioOutputDevices : m2.audioInputDevices;
            if (param >= 0 && static_cast<size_t>(param) < list.size()) {
                audioCache_->setDefaultEndpoint(list[static_cast<size_t>(param)].id);
                audioCache_->enumerateEndpoints(eRender, m2.audioOutputDevices);
                audioCache_->enumerateEndpoints(eCapture, m2.audioInputDevices);
                audioCache_->readState(m2.volumePercent, m2.volumeMuted);
                controller_.setMetrics(m2);
                volumeWriteHoldUntilMs_ = GetTickCount64() + 1200;
                requestMetricsPoll(false, true);
            }
        }
        break;
    }
    default:
        break;
    }
}

core::TopBarClickResult TopBarOverlay::injectTestClick(float screenXPx, float screenYPx) {
    const float localX = screenXPx - static_cast<float>(monitorRect_.left);
    const float localY = screenYPx - static_cast<float>(monitorRect_.top);
    const auto res = controller_.onMouseClick(localX, localY);
    if (res.executedAction != core::TopBarActionId::None) {
        executeAction(res.executedAction, res.actionParam);
    }
    if (controller_.openPopup() == core::TopBarPopupKind::ResourceMonitor) {
        sampleSystemMetrics(true);
    }
    renderBar();
    renderPopup(true);
    syncWindowVisibilityAndZOrder();
    return res;
}

void TopBarOverlay::injectTestCursorMove(float screenXPx, float screenYPx) {
    const float localX = screenXPx - static_cast<float>(monitorRect_.left);
    const float localY = screenYPx - static_cast<float>(monitorRect_.top);
    controller_.onCursorMove(localX, localY);
    renderBar();
    syncWindowVisibilityAndZOrder();
}

bool TopBarOverlay::injectTestEscape() {
    const bool closed = controller_.onEscapeKey();
    if (closed) {
        renderBar();
        renderPopup(true);
        syncWindowVisibilityAndZOrder();
    }
    return closed;
}

void TopBarOverlay::injectTestForeground(bool isDesktop, const std::wstring& appName, bool isFullscreen) {
    controller_.setForegroundContext(isDesktop, appName, isFullscreen);
    renderBar();
    syncWindowVisibilityAndZOrder();
}

LRESULT CALLBACK TopBarOverlay::barWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<TopBarOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handleBarMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK TopBarOverlay::popupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<TopBarOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handlePopupMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT TopBarOverlay::handleBarMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST: {
        POINT pt{ GET_X_LPARAM(lp) - monitorRect_.left, GET_Y_LPARAM(lp) - monitorRect_.top };
        const float fx = static_cast<float>(pt.x);
        const float fy = static_cast<float>(pt.y);
        if (controller_.hitTestBar(fx, fy) == core::TopBarHitId::None &&
            controller_.hitTestTrayIndex(fx, fy) < -1) {
            return HTTRANSPARENT;
        }
        return HTCLIENT;
    }
    case WM_MOUSEMOVE: {
        const float lx = static_cast<float>(GET_X_LPARAM(lp));
        const float ly = static_cast<float>(GET_Y_LPARAM(lp));
        const auto prevHover = controller_.hoveredBarItem();
        const int prevTray = controller_.hoveredTrayIndex();
        const auto prevPop = controller_.openPopup();
        const float dx = (lastBarMoveX_ > -9000.0f) ? (lx - lastBarMoveX_) : 0.0f;
        const float dy = (lastBarMoveY_ > -9000.0f) ? (ly - lastBarMoveY_) : 0.0f;
        lastBarMoveX_ = lx;
        lastBarMoveY_ = ly;
        const bool afterCooldown = (GetTickCount64() - lastBarClickTickMs_) >= 180;
        const bool horizBarScan = (ly >= 0.0f && ly < controller_.barHeightPx() * 0.80f) &&
            (std::fabs(dx) >= std::fabs(dy) * 0.85f);
        const bool allowGlide = !draggingVolumeSlider_ && !draggingDisplaySlider_ && afterCooldown && horizBarScan;
        controller_.onCursorMove(lx, ly, allowGlide);
        const bool popSwitched = (controller_.openPopup() != prevPop);
        if (controller_.hoveredBarItem() != prevHover || controller_.hoveredTrayIndex() != prevTray || popSwitched) {
            renderBar();
        }
        if (popSwitched) {
            const auto pop = controller_.openPopup();
            if (pop == core::TopBarPopupKind::ResourceMonitor) {
                if (testIsolateExternalActions_) sampleSystemMetrics(true);
                else requestMetricsPoll(true, true);
            } else if (pop == core::TopBarPopupKind::WifiMenu ||
                       pop == core::TopBarPopupKind::BluetoothMenu ||
                       pop == core::TopBarPopupKind::VolumeMenu ||
                       pop == core::TopBarPopupKind::DisplayMenu ||
                       pop == core::TopBarPopupKind::ControlCenter ||
                       pop == core::TopBarPopupKind::TrayOverflowMenu) {
                if (testIsolateExternalActions_) sampleSystemMetrics(false);
                else requestMetricsPoll(false, true);
            }
            renderPopup();
            syncWindowVisibilityAndZOrder();
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        lastBarMoveX_ = -9999.0f;
        lastBarMoveY_ = -9999.0f;
        // Because WM_NCHITTEST returns HTTRANSPARENT over the blank center of the bar,
        // moving across the bar triggers WM_MOUSELEAVE. Use the true cursor position so
        // AutoHide stays revealed while sweeping horizontally across the top bar.
        POINT cur{};
        if (GetCursorPos(&cur)) {
            controller_.onCursorMove(
                static_cast<float>(cur.x - monitorRect_.left),
                static_cast<float>(cur.y - monitorRect_.top),
                false);
        } else {
            controller_.onCursorMove(-9999.0f, controller_.barHeightPx() + 24.0f, false);
        }
        renderBar();
        return 0;
    }
    case WM_LBUTTONDOWN: {
        lastBarClickTickMs_ = GetTickCount64();
        const float lx = static_cast<float>(GET_X_LPARAM(lp));
        const float ly = static_cast<float>(GET_Y_LPARAM(lp));
        const auto res = controller_.onMouseClick(lx, ly);
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        const auto pop = controller_.openPopup();
        if (pop == core::TopBarPopupKind::ResourceMonitor) {
            if (testIsolateExternalActions_) sampleSystemMetrics(true);
            else requestMetricsPoll(true, true);
        } else if (pop == core::TopBarPopupKind::WifiMenu ||
                   pop == core::TopBarPopupKind::BluetoothMenu ||
                   pop == core::TopBarPopupKind::VolumeMenu ||
                   pop == core::TopBarPopupKind::DisplayMenu ||
                   pop == core::TopBarPopupKind::ControlCenter ||
                   pop == core::TopBarPopupKind::TrayOverflowMenu) {
            if (testIsolateExternalActions_) sampleSystemMetrics(false);
            else requestMetricsPoll(false, true);
        }
        renderBar();
        renderPopup();
        syncWindowVisibilityAndZOrder();
        return 0;
    }
    case WM_RBUTTONDOWN: {
        lastBarClickTickMs_ = GetTickCount64();
        const float lx = static_cast<float>(GET_X_LPARAM(lp));
        const float ly = static_cast<float>(GET_Y_LPARAM(lp));
        const auto res = controller_.onRightMouseClick(lx, ly);
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        renderBar();
        renderPopup();
        syncWindowVisibilityAndZOrder();
        return 0;
    }
    case kMsgAppBarCallback:
        if (wp == ABN_POSCHANGED) {
            syncAppBarState();
        } else if (wp == ABN_FULLSCREENAPP) {
            onForegroundWindowChanged(GetForegroundWindow());
        }
        return 0;
    case kMsgAsyncMetricsReady:
        applyAsyncMetricsIfReady();
        renderBar(true);
        if (controller_.openPopup() != core::TopBarPopupKind::None) {
            renderPopup();
        }
        syncWindowVisibilityAndZOrder();
        return 0;
    case WM_SETTINGCHANGE: {
        const bool isWallpaper = (wp == SPI_SETDESKWALLPAPER);
        const bool isTheme = (lp != 0 && _wcsicmp(reinterpret_cast<LPCWSTR>(lp), L"ImmersiveColorSet") == 0);
        if (isWallpaper || isTheme) {
            sampleWallpaperLuminance();
            renderBar(false);
            if (controller_.openPopup() != core::TopBarPopupKind::None) {
                renderPopup(false);
            }
        }
        return 0;
    }
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        sampleWallpaperLuminance();
        renderBar(false);
        return 0;
    case WM_DPICHANGED: {
        const UINT newDpiY = HIWORD(wp);
        if (newDpiY >= 48) {
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (mon && GetMonitorInfoW(mon, &mi)) {
                updateMonitorMetrics(mi.rcMonitor, static_cast<float>(newDpiY) / 96.0f);
            }
        }
        return 0;
    }
    case WM_DISPLAYCHANGE: {
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (mon && GetMonitorInfoW(mon, &mi)) {
            updateMonitorMetrics(mi.rcMonitor, dpiScale_);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        POINT pt{ GET_X_LPARAM(lp) - monitorRect_.left, GET_Y_LPARAM(lp) - monitorRect_.top };
        const int notches = GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
        if (notches != 0) {
            const auto res = controller_.onWheel(static_cast<float>(pt.x), static_cast<float>(pt.y), notches);
            if (res.executedAction != core::TopBarActionId::None) {
                executeAction(res.executedAction, res.actionParam);
                renderBar(false);
                if (controller_.openPopup() != core::TopBarPopupKind::None) renderPopup();
            }
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerFullscreenWatch) {
            if (!testIsolateExternalActions_) {
                if (controller_.displayMode() == core::TopBarDisplayMode::AutoHide) {
                    POINT cur{};
                    if (GetCursorPos(&cur)) {
                        const bool prevVis = controller_.isBarVisible();
                        controller_.onCursorMove(
                            static_cast<float>(cur.x - monitorRect_.left),
                            static_cast<float>(cur.y - monitorRect_.top),
                            false);
                        if (controller_.isBarVisible() != prevVis) {
                            renderBar(true);
                            syncWindowVisibilityAndZOrder(controller_.isBarVisible());
                        }
                    }
                }
                const HWND fg = GetForegroundWindow();
                if (fg != barHwnd_ && fg != popupHwnd_) {
                    ++fsWatchTickCount_;
                    const bool fgChanged = (fg != lastWatchedFgHwnd_);
                    bool needCheck = fgChanged || !lastWatchedFgRectValid_ || (fsWatchTickCount_ % 4u == 0u);
                    if (!needCheck && fg && IsWindow(fg)) {
                        RECT curRect{};
                        if (!GetWindowRect(fg, &curRect) ||
                            !EqualRect(&curRect, &lastWatchedFgRect_) ||
                            (IsZoomed(fg) != FALSE) != lastWatchedFgZoomed_) {
                            needCheck = true;
                        }
                    }
                    if (needCheck) {
                        bool isStageDeckWnd = false;
                        if (fg && IsWindow(fg)) {
                            wchar_t cls[64]{};
                            GetClassNameW(fg, cls, 64);
                            isStageDeckWnd = (std::wcsncmp(cls, L"StageDeck", 9) == 0);
                        }
                        if (!isStageDeckWnd) {
                            const bool prevFs = controller_.foregroundIsFullscreen();
                            const bool fs = detectForegroundFullscreenOnMonitor(fg);
                            if (fg && IsWindow(fg) && GetWindowRect(fg, &lastWatchedFgRect_)) {
                                lastWatchedFgZoomed_ = (IsZoomed(fg) != FALSE);
                                lastWatchedFgRectValid_ = true;
                            } else {
                                lastWatchedFgRectValid_ = false;
                            }
                            if (fs != prevFs || fgChanged) {
                                applyForegroundWindowState(fg, true, fs);
                                if (callbacks_.onForegroundWindowObserved) {
                                    callbacks_.onForegroundWindowObserved(fg);
                                }
                            }
                        }
                    }
                }
            }
            return 0;
        }
        if (wp == kTimerPopupOutsideWatch) {
            if (controller_.openPopup() == core::TopBarPopupKind::None) {
                KillTimer(barHwnd_, kTimerPopupOutsideWatch);
                outsideWatchActive_ = false;
                return 0;
            }
            if (!draggingVolumeSlider_ && !draggingDisplaySlider_ &&
                (GetTickCount64() - lastBarClickTickMs_) >= 75 &&
                (GetTickCount64() - lastPopupClickTickMs_) >= 75) {
                if ((GetAsyncKeyState(VK_ESCAPE) & 0x8001) != 0) {
                    controller_.closePopup();
                    renderBar(false);
                    renderPopup();
                    syncWindowVisibilityAndZOrder();
                    return 0;
                }
                const SHORT lState = GetAsyncKeyState(VK_LBUTTON);
                const SHORT rState = GetAsyncKeyState(VK_RBUTTON);
                const bool btnDown = ((lState | rState) & 0x8000) != 0;
                const bool fastClick = ((lState | rState) & 0x0001) != 0;
                const bool freshClick = (btnDown && !wasOutsideBtnDown_) || (!btnDown && !wasOutsideBtnDown_ && fastClick);
                wasOutsideBtnDown_ = btnDown;
                if (freshClick) {
                    POINT cur{};
                    if (GetCursorPos(&cur)) {
                        const float lx = static_cast<float>(cur.x - monitorRect_.left);
                        const float ly = static_cast<float>(cur.y - monitorRect_.top);
                        const auto& b = controller_.popupLayout().bounds;
                        const bool inBarItem = (lx >= 0.0f && lx < controller_.screenWidthPx() &&
                                                ly >= 0.0f && ly < controller_.barHeightPx()) &&
                            (controller_.hitTestBar(lx, ly) != core::TopBarHitId::None ||
                             controller_.hitTestTrayIndex(lx, ly) >= -1);
                        const bool inPop = lx >= b.left && lx < b.right && ly >= b.top && ly < b.bottom;
                        if (!inBarItem && !inPop) {
                            controller_.closePopup();
                            renderBar(false);
                            renderPopup();
                            syncWindowVisibilityAndZOrder();
                            return 0;
                        }
                    }
                }
            }
            return 0;
        }
        if (wp == kTimerTopBarPoll) {
            POINT cur{};
            if (GetCursorPos(&cur)) {
                const float lx = static_cast<float>(cur.x - monitorRect_.left);
                const float ly = static_cast<float>(cur.y - monitorRect_.top);
                controller_.onCursorMove(lx, ly);
            }
            sampleSystemMetrics(controller_.openPopup() == core::TopBarPopupKind::ResourceMonitor);
            renderBar(true);
            if (controller_.openPopup() != core::TopBarPopupKind::None) {
                renderPopup();
            }
            syncWindowVisibilityAndZOrder();
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT TopBarOverlay::handlePopupMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const int pad = popupPadPx();
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST: {
        const auto& b = controller_.popupLayout().bounds;
        const float fx = static_cast<float>(GET_X_LPARAM(lp) - monitorRect_.left);
        const float fy = static_cast<float>(GET_Y_LPARAM(lp) - monitorRect_.top);
        if (controller_.openPopup() == core::TopBarPopupKind::None ||
            fx < b.left || fx >= b.right || fy < b.top || fy >= b.bottom) {
            return HTTRANSPARENT;
        }
        return HTCLIENT;
    }
    case kMsgPopupAnimTick:
        popupPacer_.acknowledgeAnimTick();
        onPopupAnimTick(currentQpcMs());
        return 0;
    case kMsgPopupDelayTick:
        popupPacer_.acknowledgeDelayTick();
        return 0;
    case kMsgPopupBackdropFrame:
        if (controller_.openPopup() != core::TopBarPopupKind::None && IsWindowVisible(hwnd)) {
            renderer_.refreshPopupLiveBackdrop(hwnd, true);
        }
        return 0;
    case WM_MOUSEMOVE: {
        const auto& b = controller_.popupLayout().bounds;
        const float cx = static_cast<float>(GET_X_LPARAM(lp));
        const float cy = static_cast<float>(GET_Y_LPARAM(lp));
        const float lx = (b.left - static_cast<float>(pad)) + cx;
        const float ly = (b.top - static_cast<float>(pad)) + cy;
        cursorInPopX_ = cx - static_cast<float>(pad);
        cursorInPopY_ = cy - static_cast<float>(pad);
        cursorGlintAlpha_ = 1.0f;
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);

        if (draggingVolumeSlider_ && (wp & MK_LBUTTON) != 0) {
            const auto res = controller_.onVolumeSliderDrag(lx);
            if (res.executedAction != core::TopBarActionId::None) {
                executeAction(res.executedAction, res.actionParam);
                renderBar(false);
                renderPopup();
            }
            return 0;
        }
        if (draggingDisplaySlider_ && (wp & MK_LBUTTON) != 0) {
            const auto res = controller_.onDisplaySliderDrag(lx);
            if (res.executedAction != core::TopBarActionId::None) {
                executeAction(res.executedAction, res.actionParam);
                renderBar(false);
                renderPopup();
            }
            return 0;
        }
        const int prevRow = controller_.hoveredPopupRow();
        const int prevMedia = controller_.hoveredMediaBtn();
        const int prevCal = controller_.hoveredCalendarCell();
        controller_.onCursorMove(lx, ly, false);
        if (controller_.hoveredPopupRow() != prevRow ||
            controller_.hoveredMediaBtn() != prevMedia ||
            controller_.hoveredCalendarCell() != prevCal) {
            popupGlintDirty_ = false;
            renderPopup();
        } else if (renderer_.isAcrylicActive(popupHwnd_)) {
            popupGlintDirty_ = true;
            if (!popupOpenSpring_.active && !popupMeniscusSpring_.active) {
                lastPopupAnimMs_ = currentQpcMs();
            }
            popupPacer_.setAnimating(true);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        cursorInPopX_ = -9999.0f;
        cursorInPopY_ = -9999.0f;
        cursorGlintAlpha_ = 0.0f;
        popupGlintDirty_ = false;
        controller_.onCursorMove(-9999.0f, -9999.0f, false);
        renderPopup();
        return 0;
    case WM_LBUTTONUP:
        if (draggingVolumeSlider_ || draggingDisplaySlider_) {
            draggingVolumeSlider_ = false;
            draggingDisplaySlider_ = false;
            ReleaseCapture();
        }
        return 0;
    case WM_CAPTURECHANGED:
        draggingVolumeSlider_ = false;
        draggingDisplaySlider_ = false;
        return 0;
    case WM_LBUTTONDOWN: {
        lastPopupClickTickMs_ = GetTickCount64();
        const auto& b = controller_.popupLayout().bounds;
        const float lx = (b.left - static_cast<float>(pad)) + static_cast<float>(GET_X_LPARAM(lp));
        const float ly = (b.top - static_cast<float>(pad)) + static_cast<float>(GET_Y_LPARAM(lp));
        const auto kind = controller_.openPopup();
        if (kind == core::TopBarPopupKind::VolumeMenu || kind == core::TopBarPopupKind::ControlCenter) {
            const auto& vsr = controller_.popupLayout().volumeSliderRect;
            const auto& dsr = controller_.popupLayout().displaySliderRect;
            if (vsr.width() > 4.0f &&
                lx >= vsr.left && lx < vsr.right && ly >= vsr.top - 7.0f * dpiScale_ && ly < vsr.bottom + 7.0f * dpiScale_) {
                draggingVolumeSlider_ = true;
                SetCapture(hwnd);
            } else if (kind == core::TopBarPopupKind::ControlCenter &&
                       controller_.popupLayout().hasDisplaySlider && dsr.width() > 4.0f &&
                       lx >= dsr.left && lx < dsr.right && ly >= dsr.top - 7.0f * dpiScale_ && ly < dsr.bottom + 7.0f * dpiScale_) {
                draggingDisplaySlider_ = true;
                SetCapture(hwnd);
            }
        }
        const auto res = controller_.onMouseClick(lx, ly);
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        if (res.popupChanged && !testIsolateExternalActions_) {
            const auto newPop = controller_.openPopup();
            if (newPop == core::TopBarPopupKind::WifiMenu || newPop == core::TopBarPopupKind::BluetoothMenu) {
                requestMetricsPoll(false, true);
            }
        }
        renderBar(false);
        renderPopup();
        syncWindowVisibilityAndZOrder();
        return 0;
    }
    case WM_RBUTTONDOWN: {
        lastPopupClickTickMs_ = GetTickCount64();
        const auto& b = controller_.popupLayout().bounds;
        const float lx = (b.left - static_cast<float>(pad)) + static_cast<float>(GET_X_LPARAM(lp));
        const float ly = (b.top - static_cast<float>(pad)) + static_cast<float>(GET_Y_LPARAM(lp));
        const auto res = controller_.onRightMouseClick(lx, ly);
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        renderBar(false);
        renderPopup();
        syncWindowVisibilityAndZOrder();
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const auto& b = controller_.popupLayout().bounds;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        const float lx = (b.left - static_cast<float>(pad)) + static_cast<float>(pt.x);
        const float ly = (b.top - static_cast<float>(pad)) + static_cast<float>(pt.y);
        const int notches = GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
        if (notches != 0) {
            const auto res = controller_.onWheel(lx, ly, notches);
            if (res.handled) {
                if (res.executedAction != core::TopBarActionId::None) {
                    executeAction(res.executedAction, res.actionParam);
                }
                renderBar(false);
                renderPopup();
                syncWindowVisibilityAndZOrder();
            }
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && controller_.onEscapeKey()) {
            renderBar(false);
            renderPopup();
            syncWindowVisibilityAndZOrder();
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void TopBarOverlay::pauseMediaIfPlayingAsync() {
    pauseGsmtcIfPlaying();
}

} // namespace stagedeck::visual
