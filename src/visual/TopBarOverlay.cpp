#include "visual/TopBarOverlay.h"

#include "common/Logger.h"
#include "common/AnimActivity.h"
#include "visual/LiquidGlassSurface.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include "window/SafeCalls.h"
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
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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
constexpr UINT kPopupOutsideWatchIntervalMs = 24;
constexpr UINT kMsgAppBarCallback = WM_APP + 61;
constexpr UINT kMsgAsyncMetricsReady = WM_APP + 62;
constexpr UINT kMsgPopupAnimTick = WM_APP + 63;
constexpr UINT kMsgPopupDelayTick = WM_APP + 64;
constexpr UINT kMsgPopupBackdropFrame = WM_APP + 65;
constexpr UINT kMsgBarAnimTick = WM_APP + 66;
constexpr UINT kMsgBarDelayTick = WM_APP + 67;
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
    sampleWallpaperLuminance(true, false, true);
    renderer_.attachWindowSurface(barHwnd_, static_cast<int>(screenW), barH, false, !controller_.useDarkForeground());
    renderer_.attachWindowSurface(popupHwnd_, 320, 240, true, !controller_.useDarkForeground());
    popupPacer_.start(popupHwnd_, kMsgPopupAnimTick, kMsgPopupDelayTick);
    barAnimPacer_.start(barHwnd_, kMsgBarAnimTick, kMsgBarDelayTick);
    GsmtcCoordinator::instance().setNotifyTarget(barHwnd_);

    mediaAnim_ = MediaAnimRuntime{};
    chromeAnim_ = ChromeAnimRuntime{};
    popupUiAnim_ = PopupUiAnimRuntime{};
    refreshReducedMotionPreference();
    lastBarAnimMs_ = 0.0;
    mediaToggleHoldUntilMs_ = 0;

    lastPopupKind_ = core::TopBarPopupKind::None;
    lastCapturedPopRect_ = RECT{};
    lastPopWindowRect_ = RECT{};
    lastPopZAfter_ = nullptr;
    lastPopShown_ = false;
    popupGlintDirty_ = false;
    popupOpenSpring_.snap(0.0f);
    popupMeniscusSpring_.snap(0.0f);
    outsideWatchActive_ = false;
    outsideWatch_ = PopupOutsideWatchState{};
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
    syncMediaPlayingMorph(controller_.metrics().mediaPlaying, true);
    syncBarChromeState(true);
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
        releaseWallpaperSampleSurface();
        sampleWallpaperLuminance(true, false, true);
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
    barAnimPacer_.stop();
    mediaAnim_ = MediaAnimRuntime{};
    chromeAnim_ = ChromeAnimRuntime{};
    popupUiAnim_ = PopupUiAnimRuntime{};
    lastBarAnimMs_ = 0.0;
    mediaToggleHoldUntilMs_ = 0;
    stopMetricsWorker();
    unregisterAppBar();
    releaseAudioCache();
    releaseWallpaperSampleSurface();
    lastWallpaperSampleTickMs_ = 0;
    lastWallpaperFilePath_.clear();
    lastWallpaperFileMtime_ = 0;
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
        (nowTick - outsideWatch_.openedTickMs) >= 200 &&
        (nowTick - lastBarClickTickMs_) >= 200 &&
        (nowTick - lastPopupClickTickMs_) >= 200) {
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "prevFg=%p newFg=%p", prevFg, fgHwnd);
        logPopupDiag("close_fg_changed", buf);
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
    const auto beforeFsPop = controller_.openPopup();
    controller_.setForegroundContext(isDesktop, appName, isFullscreen);
    if (beforeFsPop != core::TopBarPopupKind::None && controller_.openPopup() == core::TopBarPopupKind::None) {
        logPopupDiag("close_fullscreen", isFullscreen ? "fs=1" : "fs=0");
    }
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

void TopBarOverlay::setVramSleep(bool sleeping) {
    if (sleeping) {
        if (controller_.openPopup() != core::TopBarPopupKind::None) {
            logPopupDiag("close_vram_sleep");
            controller_.closePopup();
        }
        popupPacer_.setAnimating(false);
        popupPacer_.cancelDelay();
        barAnimPacer_.setAnimating(false);
        barAnimPacer_.cancelDelay();
        if (popupHwnd_) {
            renderer_.setPopupLiveBackdrop(popupHwnd_, false, nullptr, 0, 0, 0, 0, 0);
            ShowWindow(popupHwnd_, SW_HIDE);
        }
        lastPopupKind_ = core::TopBarPopupKind::None;
        lastCapturedPopRect_ = RECT{};
        renderer_.suspendGpuForSleep();
    } else {
        renderer_.resumeGpuFromSleep();
        lastBarRenderKey_.clear();
        refreshNow();
    }
}

void TopBarOverlay::releaseWallpaperSampleSurface() {
    if (wpSampleDc_) {
        if (wpSampleOldBm_) SelectObject(wpSampleDc_, wpSampleOldBm_);
        DeleteDC(wpSampleDc_);
        wpSampleDc_ = nullptr;
    }
    if (wpSampleHbm_) {
        DeleteObject(wpSampleHbm_);
        wpSampleHbm_ = nullptr;
    }
    wpSampleOldBm_ = nullptr;
    wpSampleBits_ = nullptr;
    wpSampleW_ = 0;
    wpSampleH_ = 0;
}

bool TopBarOverlay::sampleLiveTopStripLuminance(float& outLinearLum) {
    if (testIsolateExternalActions_ || !barHwnd_) return false;
    const int w = static_cast<int>(std::max<LONG>(0, monitorRect_.right - monitorRect_.left));
    const int h = std::max(2, static_cast<int>(std::lround(controller_.barHeightPx())));
    if (w < 64 || h <= 0) return false;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;

    if (!wpSampleDc_ || !wpSampleHbm_ || !wpSampleBits_ || wpSampleW_ != w || wpSampleH_ != h) {
        releaseWallpaperSampleSurface();
        wpSampleDc_ = CreateCompatibleDC(screenDc);
        if (wpSampleDc_) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            wpSampleHbm_ = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &wpSampleBits_, nullptr, 0);
            if (wpSampleHbm_ && wpSampleBits_) {
                wpSampleOldBm_ = SelectObject(wpSampleDc_, wpSampleHbm_);
                wpSampleW_ = w;
                wpSampleH_ = h;
            } else {
                releaseWallpaperSampleSurface();
            }
        }
    }

    bool ok = false;
    if (wpSampleDc_ && wpSampleBits_) {
        // SRCCOPY without CAPTUREBLT captures DWM-composited live Wallpaper Engine / desktop pixels
        // directly behind the TopBar while automatically skipping layered barHwnd_ itself.
        if (BitBlt(wpSampleDc_, 0, 0, w, h, screenDc, monitorRect_.left, monitorRect_.top, SRCCOPY)) {
            outLinearLum = core::TopBarController::computeLinearLuminanceFromBgraStrip(
                static_cast<const uint8_t*>(wpSampleBits_), w, h, w * 4);
            ok = true;
        }
    }
    ReleaseDC(nullptr, screenDc);
    return ok;
}

bool TopBarOverlay::sampleWallpaperLuminance(bool allowLiveScreen, bool useHysteresis, bool allowStaticFallback) {
    const bool prevDark = controller_.useDarkForeground();
    lastWallpaperSampleTickMs_ = GetTickCount64();

    auto finishIfChanged = [&]() -> bool {
        const bool changed = (controller_.useDarkForeground() != prevDark);
        if (changed && callbacks_.onWallpaperThemeChanged) {
            callbacks_.onWallpaperThemeChanged(controller_.useDarkForeground());
        }
        return changed;
    };

    // 1. Live top-strip desktop sample (tracks Wallpaper Engine animated/video/playlist & multi-monitor live).
    if (allowLiveScreen && !testIsolateExternalActions_) {
        float liveLum = 0.0f;
        if (sampleLiveTopStripLuminance(liveLum)) {
            controller_.setWallpaperLuminance(liveLum, useHysteresis);
            return finishIfChanged();
        }
    }

    // 2. Fallback: actual desktop wallpaper image on this monitor (top 24 DIP band matching TopBar area).
    std::wstring wallpaperPath;
    COLORREF solidBgRgb = 0;
    bool hasSolidBgRgb = false;
    if (!allowStaticFallback) {
        // Fast change check for periodic fallback (e.g. WallpaperEngineOverride_*.jpg when BitBlt is unavailable).
        wchar_t regPath[1024]{};
        DWORD regBytes = sizeof(regPath);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"WallPaper",
                RRF_RT_REG_SZ, nullptr, regPath, &regBytes) == ERROR_SUCCESS) {
            wallpaperPath = regPath;
        }
        uint64_t mtime = 0;
        if (!wallpaperPath.empty()) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(wallpaperPath.c_str(), GetFileExInfoStandard, &fad)) {
                mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                    static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
            }
        }
        if (wallpaperPath == lastWallpaperFilePath_ && mtime == lastWallpaperFileMtime_) {
            return false;
        }
    } else {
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
    }

    lastWallpaperFilePath_ = wallpaperPath;
    lastWallpaperFileMtime_ = 0;
    if (!wallpaperPath.empty()) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(wallpaperPath.c_str(), GetFileExInfoStandard, &fad)) {
            lastWallpaperFileMtime_ = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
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
                                    const float fileLum = core::TopBarController::computeLinearLuminanceFromBgraStrip(
                                        bandBuf.data(),
                                        static_cast<int>(imgW),
                                        static_cast<int>(bandH),
                                        static_cast<int>(stride));
                                    controller_.setWallpaperLuminance(fileLum, useHysteresis);
                                    conv->Release();
                                    frame->Release();
                                    decoder->Release();
                                    wic->Release();
                                    return finishIfChanged();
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

    if (!allowStaticFallback) {
        return false;
    }

    // 3. Solid desktop color / DWM colorization fallback (pure black RGB(0,0,0) is valid when solid mode)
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
    return finishIfChanged();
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
    const ULONGLONG nowTick = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(metricsMu_);
        if (!pendingSnapshot_.valid) {
            // GSMTC coordinator posts kMsgAsyncMetricsReady directly when playback state flips.
            const bool livePlaying = g_mediaPlayingState.load(std::memory_order_acquire);
            const bool curPlaying = controller_.metrics().mediaPlaying;
            if (livePlaying == curPlaying) {
                mediaToggleHoldUntilMs_ = 0;
            } else if (nowTick >= mediaToggleHoldUntilMs_) {
                auto mOnly = controller_.metrics();
                mOnly.mediaPlaying = livePlaying;
                controller_.setMetrics(mOnly);
                syncMediaPlayingMorph(livePlaying, false);
            }
            return;
        }
        snap = std::move(pendingSnapshot_);
        pendingSnapshot_ = AsyncMetricsSnapshot{};
        skipBrtOverwrite = hasPendingBrightnessWrite_;
        skipBtOverwrite = hasPendingBtWrite_;
    }

    core::TopBarMetrics m = controller_.metrics();
    const bool livePlaying = g_mediaPlayingState.load(std::memory_order_acquire);
    if (livePlaying == m.mediaPlaying) {
        mediaToggleHoldUntilMs_ = 0;
    } else if (nowTick >= mediaToggleHoldUntilMs_) {
        m.mediaPlaying = livePlaying;
        syncMediaPlayingMorph(livePlaying, false);
    }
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
    const auto beforeMetricsPop = controller_.openPopup();
    controller_.setMetrics(m);
    if (beforeMetricsPop != core::TopBarPopupKind::None && controller_.openPopup() == core::TopBarPopupKind::None) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "trayCount=%zu", m.trayApps.size());
        logPopupDiag("close_tray_missing", buf);
    }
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
       << static_cast<int>(std::lround(controller_.barHeightPx())) << L'|'
       << buildBarMediaAnimState().quantizedKey() << L'|'
       << buildChromeAnimState().quantizedKey();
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
    syncMediaPlayingMorph(controller_.metrics().mediaPlaying, !mediaAnim_.initialized);
    syncBarChromeState(!chromeAnim_.initialized);
    const std::wstring renderKey = computeBarRenderKey();
    if (skipIfUnchanged && !lastBarRenderKey_.empty() && renderKey == lastBarRenderKey_) {
        return true;
    }

    const int w = std::max(1, static_cast<int>(std::lround(controller_.screenWidthPx())));
    const int h = std::max(1, static_cast<int>(std::lround(controller_.barHeightPx())));
    const TopBarMediaAnimState mediaState = buildBarMediaAnimState();
    const TopBarChromeAnimState chromeState = buildChromeAnimState();
    // Avoid 553 KB per-paint CPU readback copy; lastBarBitmap() populates lazily on demand.
    if (!renderer_.renderBar(barHwnd_, controller_, trayBridge_.apps(), nullptr, &mediaState, &chromeState)) {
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

namespace {

constexpr float kMediaRippleDurationSec = 0.24f;

int mediaIdxFromBarHit(core::TopBarHitId id) noexcept {
    if (id == core::TopBarHitId::MediaPrev) return 0;
    if (id == core::TopBarHitId::MediaPlayPause) return 1;
    if (id == core::TopBarHitId::MediaNext) return 2;
    return -1;
}

int mediaIdxFromAction(core::TopBarActionId action) noexcept {
    if (action == core::TopBarActionId::MediaPrev) return 0;
    if (action == core::TopBarActionId::MediaPlayPause) return 1;
    if (action == core::TopBarActionId::MediaNext) return 2;
    return -1;
}

float mediaSkipHoverLean(int idx) noexcept {
    if (idx == 0) return -1.10f;
    if (idx == 2) return 1.10f;
    return 0.0f;
}

} // namespace

void TopBarOverlay::refreshReducedMotionPreference() noexcept {
    BOOL clientAnim = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &clientAnim, 0)) {
        mediaAnim_.reducedMotion = (clientAnim == FALSE);
    } else {
        mediaAnim_.reducedMotion = false;
    }
}

void TopBarOverlay::syncMediaHoverTargets() {
    const int barHov = mediaIdxFromBarHit(controller_.hoveredBarItem());
    const int popHov = (controller_.openPopup() == core::TopBarPopupKind::ControlCenter)
        ? controller_.hoveredMediaBtn()
        : -1;

    bool barWoke = false;
    bool popWoke = false;

    for (int i = 0; i < 3; ++i) {
        auto& bb = mediaAnim_.barBtns[i];
        const float targetHov = (barHov == i) ? 1.0f : 0.0f;
        const float targetLean = (barHov == i) ? mediaSkipHoverLean(i) : 0.0f;
        const float targetScale = (barHov == i) ? 1.06f : 1.00f;
        if (mediaAnim_.reducedMotion) {
            if (std::fabs(bb.hover.value - targetHov) > 1e-4f) {
                bb.hover.snap(targetHov);
                barWoke = true;
            }
            bb.scale.snap(1.0f);
            bb.kickLead.snap(0.0f);
            bb.kickTrail.snap(0.0f);
        } else {
            if (std::fabs(bb.hover.target - targetHov) > 1e-4f) {
                bb.hover.animateTo(targetHov, 24.0f, 0.88f);
                barWoke = true;
            }
            if (mediaAnim_.pressedBarIdx != i) {
                if (std::fabs(bb.scale.target - targetScale) > 1e-4f) {
                    bb.scale.animateTo(targetScale, 24.0f, 0.78f);
                    barWoke = true;
                }
            }
            if (i == 0 || i == 2) {
                if (std::fabs(bb.kickLead.target - targetLean) > 1e-4f) {
                    bb.kickLead.animateTo(targetLean, 22.0f, 0.76f);
                    barWoke = true;
                }
                if (std::fabs(bb.kickTrail.target - targetLean * 0.85f) > 1e-4f) {
                    bb.kickTrail.animateTo(targetLean * 0.85f, 20.0f, 0.80f);
                    barWoke = true;
                }
            }
        }

        auto& pb = mediaAnim_.popBtns[i];
        const float pTargetHov = (popHov == i) ? 1.0f : 0.0f;
        const float pTargetLean = (popHov == i) ? mediaSkipHoverLean(i) : 0.0f;
        const float pTargetScale = (popHov == i) ? 1.07f : 1.00f;
        if (mediaAnim_.reducedMotion) {
            if (std::fabs(pb.hover.value - pTargetHov) > 1e-4f) {
                pb.hover.snap(pTargetHov);
                popWoke = true;
            }
            pb.scale.snap(1.0f);
            pb.kickLead.snap(0.0f);
            pb.kickTrail.snap(0.0f);
        } else {
            if (std::fabs(pb.hover.target - pTargetHov) > 1e-4f) {
                pb.hover.animateTo(pTargetHov, 24.0f, 0.86f);
                popWoke = true;
            }
            if (mediaAnim_.pressedPopIdx != i) {
                if (std::fabs(pb.scale.target - pTargetScale) > 1e-4f) {
                    pb.scale.animateTo(pTargetScale, 24.0f, 0.76f);
                    popWoke = true;
                }
            }
            if (i == 0 || i == 2) {
                if (std::fabs(pb.kickLead.target - pTargetLean) > 1e-4f) {
                    pb.kickLead.animateTo(pTargetLean, 22.0f, 0.76f);
                    popWoke = true;
                }
                if (std::fabs(pb.kickTrail.target - pTargetLean * 0.85f) > 1e-4f) {
                    pb.kickTrail.animateTo(pTargetLean * 0.85f, 20.0f, 0.80f);
                    popWoke = true;
                }
            }
        }
    }

    if (barWoke && controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
        if (!hasActiveBarMediaAnim() || lastBarAnimMs_ <= 0.0) {
            lastBarAnimMs_ = currentQpcMs();
        }
        barAnimPacer_.setAnimating(hasActiveBarMediaAnim());
    }
    if (popWoke && controller_.openPopup() == core::TopBarPopupKind::ControlCenter) {
        if (!popupOpenSpring_.active && !popupMeniscusSpring_.active) {
            lastPopupAnimMs_ = currentQpcMs();
        }
        popupPacer_.setAnimating(true);
    }
}

void TopBarOverlay::syncMediaPlayingMorph(bool playing, bool instant) {
    const float target = playing ? 1.0f : 0.0f;
    if (!mediaAnim_.initialized || instant || mediaAnim_.reducedMotion) {
        mediaAnim_.initialized = true;
        mediaAnim_.playMorph.snap(target);
        mediaAnim_.playWaveMix.snap(target);
        mediaAnim_.playStartPulse = 0.0f;
        mediaAnim_.playMorphDir = playing ? 1.0f : -1.0f;
        return;
    }
    if (std::fabs(mediaAnim_.playMorph.target - target) > 1e-4f) {
        mediaAnim_.playMorphDir = playing ? 1.0f : -1.0f;
        mediaAnim_.playMorph.animateTo(target, 20.5f, 0.66f);
        mediaAnim_.playWaveMix.animateTo(target, 14.0f, 0.90f);
        if (playing) {
            mediaAnim_.playStartPulse = 1.0f;
            if (mediaAnim_.pressedBarIdx != 1) {
                mediaAnim_.barBtns[1].scale.velocity = std::clamp(mediaAnim_.barBtns[1].scale.velocity + 2.4f, -4.0f, 5.0f);
                mediaAnim_.barBtns[1].scale.animateTo(
                    (mediaIdxFromBarHit(controller_.hoveredBarItem()) == 1) ? 1.06f : 1.00f,
                    26.0f, 0.52f);
            }
        }
        if (controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
            lastBarAnimMs_ = currentQpcMs();
            barAnimPacer_.setAnimating(true);
        }
        if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter) {
            lastPopupAnimMs_ = currentQpcMs();
            popupPacer_.setAnimating(true);
        }
    }
}

void TopBarOverlay::onMediaButtonDown(int idx, bool fromPopup) {
    if (idx < 0 || idx >= 3) return;
    auto& b = fromPopup ? mediaAnim_.popBtns[idx] : mediaAnim_.barBtns[idx];
    const double nowMs = currentQpcMs();
    if (fromPopup) {
        mediaAnim_.pressedPopIdx = idx;
        mediaAnim_.pressedPopDownMs = nowMs;
    } else {
        mediaAnim_.pressedBarIdx = idx;
        mediaAnim_.pressedBarDownMs = nowMs;
    }

    if (idx == 1) {
        // Optimistic 0ms Play <-> Pause toggle so UI responds instantaneously instead of waiting on GSMTC IPC.
        core::TopBarMetrics m = controller_.metrics();
        const bool nextPlaying = !m.mediaPlaying;
        m.mediaPlaying = nextPlaying;
        controller_.setMetrics(m);
        mediaToggleHoldUntilMs_ = GetTickCount64() + 1150ULL;
        mediaAnim_.initialized = true;
        mediaAnim_.playMorphDir = nextPlaying ? 1.0f : -1.0f;
        if (mediaAnim_.reducedMotion) {
            mediaAnim_.playMorph.snap(nextPlaying ? 1.0f : 0.0f);
            mediaAnim_.playWaveMix.snap(nextPlaying ? 1.0f : 0.0f);
            mediaAnim_.playStartPulse = 0.0f;
        } else {
            mediaAnim_.playMorph.animateTo(nextPlaying ? 1.0f : 0.0f, 20.5f, 0.65f);
            mediaAnim_.playWaveMix.animateTo(nextPlaying ? 1.0f : 0.0f, 14.0f, 0.88f);
            if (nextPlaying) {
                mediaAnim_.playStartPulse = 1.0f;
            }
        }
    }

    if (!mediaAnim_.reducedMotion) {
        // Instant tactile pointer-down compression (apple-design & emil-design-eng)
        b.scale.velocity = std::min(b.scale.velocity, -3.6f);
        b.scale.animateTo(0.80f, 36.0f, 0.78f);
        b.pillScale.velocity = std::min(b.pillScale.velocity, -2.2f);
        b.pillScale.animateTo(0.89f, 34.0f, 0.80f);
        b.pressGlow = 1.0f;
        b.rippleActive = true;
        b.rippleAgeSec = 0.0f;

        if (idx == 0 || idx == 2) {
            // Staggered double-chevron elastic skip kick + stop-bar kinetic impact (boring.notch / lucide-animated).
            // Set velocity BEFORE animateTo() so ViscousSpring always activates even when value == target.
            const float dir = (idx == 2) ? 1.0f : -1.0f;
            const bool stillHov = fromPopup
                ? (controller_.hoveredMediaBtn() == idx)
                : (mediaIdxFromBarHit(controller_.hoveredBarItem()) == idx);
            const float restLean = stillHov ? mediaSkipHoverLean(idx) : 0.0f;

            b.kickLead.velocity = std::clamp(b.kickLead.velocity + dir * 78.0f, -108.0f, 108.0f);
            b.kickLead.animateTo(restLean, 26.0f, 0.48f);

            b.kickTrail.velocity = std::clamp(b.kickTrail.velocity + dir * 46.0f, -68.0f, 68.0f);
            b.kickTrail.animateTo(restLean * 0.85f, 21.0f, 0.52f);

            b.barShift.velocity = std::clamp(b.barShift.velocity + dir * 68.0f, -92.0f, 92.0f);
            b.barShift.animateTo(0.0f, 28.0f, 0.46f);

            b.barStretch.velocity = std::clamp(b.barStretch.velocity + 9.2f, -4.0f, 12.5f);
            b.barStretch.animateTo(1.0f, 26.0f, 0.46f);
        }
    }

    if (controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
        lastBarAnimMs_ = nowMs;
        barAnimPacer_.setAnimating(hasActiveBarMediaAnim());
    }
    if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter) {
        lastPopupAnimMs_ = nowMs;
        popupPacer_.setAnimating(true);
    }
}

void TopBarOverlay::releaseMediaButton(int idx, bool fromPopup) {
    if (idx < 0 || idx >= 3) return;
    if (fromPopup) {
        if (mediaAnim_.pressedPopIdx == idx) mediaAnim_.pressedPopIdx = -1;
    } else {
        if (mediaAnim_.pressedBarIdx == idx) mediaAnim_.pressedBarIdx = -1;
    }
    auto& b = fromPopup ? mediaAnim_.popBtns[idx] : mediaAnim_.barBtns[idx];
    const bool stillHov = fromPopup
        ? (controller_.hoveredMediaBtn() == idx)
        : (mediaIdxFromBarHit(controller_.hoveredBarItem()) == idx);
    const float restScale = stillHov ? (fromPopup ? 1.07f : 1.06f) : 1.00f;
    if (mediaAnim_.reducedMotion) {
        b.scale.snap(1.0f);
        b.pillScale.snap(1.0f);
        return;
    }
    // Crisp Apple elastic rebound with subtle overshoot (set velocity BEFORE animateTo so active always arms)
    b.scale.velocity = std::max(b.scale.velocity, 3.8f);
    b.scale.animateTo(restScale, 28.0f, 0.48f);
    b.pillScale.velocity = std::max(b.pillScale.velocity, 1.4f);
    b.pillScale.animateTo(1.0f, 24.0f, 0.58f);

    if (!fromPopup && controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
        lastBarAnimMs_ = currentQpcMs();
        barAnimPacer_.setAnimating(true);
    }
    if (fromPopup && controller_.openPopup() == core::TopBarPopupKind::ControlCenter) {
        lastPopupAnimMs_ = currentQpcMs();
        popupPacer_.setAnimating(true);
    }
}

bool TopBarOverlay::hasActiveBarMediaAnim() const noexcept {
    if (mediaAnim_.pressedBarIdx >= 0) return true;
    if (mediaAnim_.playMorph.active || mediaAnim_.playStartPulse > 0.004f) return true;
    for (const auto& b : mediaAnim_.barBtns) {
        if (b.hover.active || b.scale.active || b.pillScale.active ||
            b.kickLead.active || b.kickTrail.active || b.barShift.active || b.barStretch.active ||
            b.pressGlow > 0.004f || b.rippleActive) {
            return true;
        }
    }
    return false;
}

bool TopBarOverlay::hasActivePopupMediaAnim() const noexcept {
    if (controller_.openPopup() != core::TopBarPopupKind::ControlCenter) return false;
    if (mediaAnim_.pressedPopIdx >= 0) return true;
    if (mediaAnim_.playMorph.active || mediaAnim_.playWaveMix.active || mediaAnim_.playStartPulse > 0.004f) return true;
    if (controller_.metrics().mediaPlaying && !mediaAnim_.reducedMotion && !testIsolateExternalActions_) return true;
    for (const auto& b : mediaAnim_.popBtns) {
        if (b.hover.active || b.scale.active || b.pillScale.active ||
            b.kickLead.active || b.kickTrail.active || b.barShift.active || b.barStretch.active ||
            b.pressGlow > 0.004f || b.rippleActive) {
            return true;
        }
    }
    return false;
}

TopBarMediaAnimState TopBarOverlay::buildBarMediaAnimState() const noexcept {
    TopBarMediaAnimState s{};
    for (int i = 0; i < 3; ++i) {
        const auto& b = mediaAnim_.barBtns[i];
        auto& out = s.buttons[i];
        out.hover = std::clamp(b.hover.value, 0.0f, 1.0f);
        out.scale = std::clamp(b.scale.value, 0.65f, 1.32f);
        out.pillScale = std::clamp(b.pillScale.value, 0.78f, 1.12f);
        out.pressGlow = std::clamp(b.pressGlow, 0.0f, 1.0f);
        out.kickX = std::clamp(b.kickLead.value, -2.65f, 2.65f);
        out.trailKickX = std::clamp(b.kickTrail.value, -1.95f, 1.95f);
        out.barShiftX = std::clamp(b.barShift.value, -1.95f, 1.95f);
        out.barScaleY = std::clamp(b.barStretch.value, 0.88f, 1.24f);
        if (b.rippleActive && b.rippleAgeSec < kMediaRippleDurationSec) {
            const float lin = std::clamp(b.rippleAgeSec / kMediaRippleDurationSec, 0.0f, 1.0f);
            const float inv = 1.0f - lin;
            out.rippleProgress = 1.0f - inv * inv * inv; // cubic ease-out
            out.rippleAlpha = inv * inv;
        } else {
            out.rippleProgress = 1.0f;
            out.rippleAlpha = 0.0f;
        }
    }
    s.playPauseMorph = mediaAnim_.initialized
        ? std::clamp(mediaAnim_.playMorph.value, -0.05f, 1.05f)
        : (controller_.metrics().mediaPlaying ? 1.0f : 0.0f);
    const float mc = std::clamp(s.playPauseMorph, 0.0f, 1.0f);
    s.playMorphTwistDeg = mediaAnim_.reducedMotion
        ? 0.0f
        : (std::sin(3.14159265358979323846f * mc) * 13.5f * mediaAnim_.playMorphDir);
    s.playStartPulse = std::clamp(mediaAnim_.playStartPulse, 0.0f, 1.0f);
    s.playingWavePhase = mediaAnim_.playingWavePhase;
    s.playingWaveMix = mediaAnim_.initialized
        ? std::clamp(mediaAnim_.playWaveMix.value, 0.0f, 1.0f)
        : (controller_.metrics().mediaPlaying ? 1.0f : 0.0f);
    return s;
}

TopBarMediaAnimState TopBarOverlay::buildPopupMediaAnimState() const noexcept {
    TopBarMediaAnimState s = buildBarMediaAnimState();
    for (int i = 0; i < 3; ++i) {
        const auto& b = mediaAnim_.popBtns[i];
        auto& out = s.buttons[i];
        out.hover = std::clamp(b.hover.value, 0.0f, 1.0f);
        out.scale = std::clamp(b.scale.value, 0.65f, 1.32f);
        out.pillScale = std::clamp(b.pillScale.value, 0.78f, 1.12f);
        out.pressGlow = std::clamp(b.pressGlow, 0.0f, 1.0f);
        out.kickX = std::clamp(b.kickLead.value, -2.65f, 2.65f);
        out.trailKickX = std::clamp(b.kickTrail.value, -1.95f, 1.95f);
        out.barShiftX = std::clamp(b.barShift.value, -1.95f, 1.95f);
        out.barScaleY = std::clamp(b.barStretch.value, 0.88f, 1.24f);
        if (b.rippleActive && b.rippleAgeSec < kMediaRippleDurationSec) {
            const float lin = std::clamp(b.rippleAgeSec / kMediaRippleDurationSec, 0.0f, 1.0f);
            const float inv = 1.0f - lin;
            out.rippleProgress = 1.0f - inv * inv * inv;
            out.rippleAlpha = inv * inv;
        } else {
            out.rippleProgress = 1.0f;
            out.rippleAlpha = 0.0f;
        }
    }
    return s;
}

bool TopBarOverlay::advanceMediaAnim(
    double dtSec,
    double nowMs,
    bool allowAutoRelease,
    bool& outBarChanged,
    bool& outPopChanged) {
    outBarChanged = false;
    outPopChanged = false;
    dtSec = std::clamp(dtSec, 0.0, 0.05);
    if (dtSec <= 1e-6) return false;

    if (allowAutoRelease) {
        const bool lDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (mediaAnim_.pressedBarIdx >= 0 && !lDown && (nowMs - mediaAnim_.pressedBarDownMs) >= 85.0) {
            releaseMediaButton(mediaAnim_.pressedBarIdx, false);
            outBarChanged = true;
        }
        if (mediaAnim_.pressedPopIdx >= 0 && !lDown && (nowMs - mediaAnim_.pressedPopDownMs) >= 85.0) {
            releaseMediaButton(mediaAnim_.pressedPopIdx, true);
            outPopChanged = true;
        }
    }

    auto stepBtn = [dtSec](MediaButtonPhysics& b) -> bool {
        bool ch = false;
        if (b.hover.active) ch = b.hover.advance(dtSec) || ch;
        if (b.scale.active) ch = b.scale.advance(dtSec) || ch;
        if (b.pillScale.active) ch = b.pillScale.advance(dtSec) || ch;
        if (b.kickLead.active) ch = b.kickLead.advance(dtSec) || ch;
        if (b.kickTrail.active) ch = b.kickTrail.advance(dtSec) || ch;
        if (b.barShift.active) ch = b.barShift.advance(dtSec) || ch;
        if (b.barStretch.active) ch = b.barStretch.advance(dtSec) || ch;
        if (b.pressGlow > 0.0f) {
            b.pressGlow = std::max(0.0f, b.pressGlow - static_cast<float>(dtSec) / 0.16f);
            ch = true;
        }
        if (b.rippleActive) {
            b.rippleAgeSec += static_cast<float>(dtSec);
            if (b.rippleAgeSec >= kMediaRippleDurationSec) {
                b.rippleActive = false;
                b.rippleAgeSec = kMediaRippleDurationSec;
            }
            ch = true;
        }
        return ch;
    };

    for (int i = 0; i < 3; ++i) {
        if (stepBtn(mediaAnim_.barBtns[i])) outBarChanged = true;
        if (stepBtn(mediaAnim_.popBtns[i])) outPopChanged = true;
    }

    if (mediaAnim_.playMorph.active && mediaAnim_.playMorph.advance(dtSec)) {
        outBarChanged = true;
        outPopChanged = true;
    }
    if (mediaAnim_.playWaveMix.active && mediaAnim_.playWaveMix.advance(dtSec)) {
        outPopChanged = true;
    }
    if (mediaAnim_.playStartPulse > 0.0f) {
        mediaAnim_.playStartPulse = std::max(0.0f, mediaAnim_.playStartPulse - static_cast<float>(dtSec) / 0.34f);
        outBarChanged = true;
        outPopChanged = true;
    }
    if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter &&
        controller_.metrics().mediaPlaying && !mediaAnim_.reducedMotion) {
        mediaAnim_.playingWavePhase += static_cast<float>(dtSec) * 5.6f;
        if (mediaAnim_.playingWavePhase > 628.3185f) {
            mediaAnim_.playingWavePhase -= 628.3185f;
        }
        mediaAnim_.popWaveAccumSec += static_cast<float>(dtSec);
        // Throttle Control Center equalizer UI re-rasterization to ~30 Hz for minimal CPU footprint.
        if (mediaAnim_.popWaveAccumSec >= 0.032f) {
            mediaAnim_.popWaveAccumSec = 0.0f;
            outPopChanged = true;
        }
    }
    return outBarChanged || outPopChanged;
}

bool TopBarOverlay::findBarTargetRect(core::TopBarHitId hitId, int trayIdx, RectF& outRect) const noexcept {
    if (trayIdx >= -1) {
        for (const auto& tb : controller_.trayItems()) {
            const int tk = tb.isOverflowToggle ? -1 : tb.trayIndex;
            if (tk == trayIdx) {
                outRect = tb.rect;
                return true;
            }
        }
    }
    if (hitId != core::TopBarHitId::None) {
        for (const auto& it : controller_.leftItems()) {
            if (it.id == hitId) {
                outRect = it.rect;
                return true;
            }
        }
        for (const auto& it : controller_.rightItems()) {
            if (it.id == hitId) {
                outRect = it.rect;
                return true;
            }
        }
        if (hitId == core::TopBarHitId::TrayOverflowToggle) {
            for (const auto& tb : controller_.trayItems()) {
                if (tb.isOverflowToggle) {
                    outRect = tb.rect;
                    return true;
                }
            }
        }
    }
    return false;
}

void TopBarOverlay::syncBarChromeState(bool instant) {
    auto& c = chromeAnim_;
    const auto& m = controller_.metrics();
    const bool rm = mediaAnim_.reducedMotion;
    bool woke = false;

    const float resTargets[3] = {
        std::clamp(static_cast<float>(m.ssdPercent) / 100.0f, 0.16f, 1.0f),
        std::clamp(static_cast<float>(m.memPercent) / 100.0f, 0.16f, 1.0f),
        std::clamp(static_cast<float>(m.cpuPercent) / 100.0f, 0.16f, 1.0f),
    };

    if (!c.initialized || instant) {
        c.initialized = true;
        c.stageActiveMorph.snap(m.stagingEnabled ? 1.0f : 0.0f);
        c.imeFlipScaleX.snap(1.0f);
        c.sunAngle.snap(0.0f);
        c.sunRayExpand.snap(0.0f);
        c.volumeMuteShake.snap(0.0f);
        c.searchNudge.snap(0.0f);
        c.controlKnobMix.snap(controller_.openPopup() == core::TopBarPopupKind::ControlCenter ? 1.0f : 0.0f);
        c.stageHoverSlide.snap(0.0f);
        c.trayDotsSpread.snap(controller_.openPopup() == core::TopBarPopupKind::TrayOverflowMenu ? 1.0f : 0.0f);
        for (int i = 0; i < 3; ++i) c.resourceBars[i].snap(resTargets[i]);
        c.lastStagingEnabled = m.stagingEnabled;
        c.lastChineseIme = m.isChineseIme;
        c.lastVolumeMuted = m.volumeMuted;
        c.lastVolumePercent = m.volumePercent;
        c.lastBrightnessPercent = m.brightnessPercent;
        c.lastBtEnabled = m.bluetoothEnabled;
        return;
    }

    // 1. State-change triggered icon micro-animations
    if (m.stagingEnabled != c.lastStagingEnabled) {
        c.lastStagingEnabled = m.stagingEnabled;
        if (rm) {
            c.stageActiveMorph.snap(m.stagingEnabled ? 1.0f : 0.0f);
        } else {
            c.stageActiveMorph.animateTo(m.stagingEnabled ? 1.0f : 0.0f, 22.0f, 0.68f);
            c.stageHoverSlide.velocity = std::clamp(c.stageHoverSlide.velocity + 5.5f, -4.0f, 9.0f);
            c.stageHoverSlide.animateTo(
                controller_.hoveredBarItem() == core::TopBarHitId::StageDeckToggle ? 1.0f : 0.0f, 22.0f, 0.62f);
            woke = true;
        }
    }
    if (m.isChineseIme != c.lastChineseIme) {
        c.lastChineseIme = m.isChineseIme;
        if (!rm) {
            c.imeFlipScaleX.snap(0.24f);
            c.imeFlipScaleX.velocity = 4.2f;
            c.imeFlipScaleX.animateTo(1.0f, 26.0f, 0.54f);
            woke = true;
        }
    }
    if (m.volumeMuted != c.lastVolumeMuted) {
        c.lastVolumeMuted = m.volumeMuted;
        if (!rm) {
            if (m.volumeMuted) {
                // macOS damped horizontal mute wiggle
                c.volumeMuteShake.velocity = 64.0f;
                c.volumeMuteShake.animateTo(0.0f, 36.0f, 0.36f);
            } else {
                c.volumeWaveActive = true;
                c.volumeWaveAgeSec = 0.0f;
            }
            woke = true;
        }
    } else if (m.volumePercent != c.lastVolumePercent) {
        c.lastVolumePercent = m.volumePercent;
        if (!rm && !m.volumeMuted && m.volumePercent > 0) {
            c.volumeWaveActive = true;
            c.volumeWaveAgeSec = 0.0f;
            woke = true;
        }
    }
    if (m.brightnessPercent != c.lastBrightnessPercent) {
        const int delta = m.brightnessPercent - c.lastBrightnessPercent;
        c.lastBrightnessPercent = m.brightnessPercent;
        if (!rm) {
            c.sunAngle.animateTo(c.sunAngle.target + (delta >= 0 ? 30.0f : -30.0f), 20.0f, 0.66f);
            c.sunRayExpand.velocity = std::clamp(c.sunRayExpand.velocity + 4.5f, -3.0f, 7.0f);
            c.sunRayExpand.animateTo(controller_.hoveredBarItem() == core::TopBarHitId::DisplayMenu ? 0.65f : 0.0f, 22.0f, 0.64f);
            woke = true;
        }
    }
    if (m.bluetoothEnabled != c.lastBtEnabled) {
        c.lastBtEnabled = m.bluetoothEnabled;
        if (!rm) {
            c.btPulseActive = true;
            c.btPulseAgeSec = 0.0f;
            woke = true;
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(c.resourceBars[i].target - resTargets[i]) > 0.015f) {
            if (rm) c.resourceBars[i].snap(resTargets[i]);
            else {
                c.resourceBars[i].animateTo(resTargets[i], 16.0f, 0.86f);
                woke = true;
            }
        }
    }

    // 2. Fluid sliding hover pill across all non-media TopBar items
    const auto hovId = controller_.hoveredBarItem();
    const int hovTray = controller_.hoveredTrayIndex();
    const bool isMedia = (mediaIdxFromBarHit(hovId) >= 0);
    const core::TopBarHitId nonMediaId = isMedia ? core::TopBarHitId::None : hovId;
    const int nonMediaTray = (hovTray >= -1) ? hovTray : -2;

    RectF targetRc{};
    const bool hasNonMediaHover = (nonMediaId != core::TopBarHitId::None || nonMediaTray >= -1) &&
        findBarTargetRect(nonMediaId, nonMediaTray, targetRc);
    const bool hoverTargetChanged = (nonMediaId != c.lastHoverId || nonMediaTray != c.lastHoverTray);

    if (hasNonMediaHover) {
        const float curCx = (c.hoverLeft.value + c.hoverRight.value) * 0.5f;
        const float tgtCx = (targetRc.left + targetRc.right) * 0.5f;
        const bool snapPos = rm || !c.hasHoverTarget || c.hoverAlpha.value < 0.08f ||
            std::fabs(tgtCx - curCx) > 220.0f * dpiScale_;
        if (snapPos) {
            c.hoverLeft.snap(targetRc.left);
            c.hoverTop.snap(targetRc.top);
            c.hoverRight.snap(targetRc.right);
            c.hoverBottom.snap(targetRc.bottom);
        } else if (std::fabs(c.hoverLeft.target - targetRc.left) > 0.25f ||
                   std::fabs(c.hoverRight.target - targetRc.right) > 0.25f) {
            c.hoverLeft.animateTo(targetRc.left, 28.0f, 0.86f);
            c.hoverTop.animateTo(targetRc.top, 28.0f, 0.86f);
            c.hoverRight.animateTo(targetRc.right, 28.0f, 0.86f);
            c.hoverBottom.animateTo(targetRc.bottom, 28.0f, 0.86f);
            woke = true;
        }
        c.hasHoverTarget = true;
        if (rm) {
            c.hoverAlpha.snap(1.0f);
            c.hoverLift.snap(0.0f);
        } else {
            if (std::fabs(c.hoverAlpha.target - 1.0f) > 1e-4f) {
                c.hoverAlpha.animateTo(1.0f, 24.0f, 0.88f);
                woke = true;
            }
            if (hoverTargetChanged) {
                c.hoverLift.snap(0.0f);
                c.hoverLift.animateTo(1.0f, 24.0f, 0.78f);
                woke = true;
            } else if (std::fabs(c.hoverLift.target - 1.0f) > 1e-4f) {
                c.hoverLift.animateTo(1.0f, 24.0f, 0.78f);
                woke = true;
            }
        }
    } else {
        if (rm) {
            c.hoverAlpha.snap(0.0f);
            c.hoverLift.snap(0.0f);
        } else {
            if (std::fabs(c.hoverAlpha.target) > 1e-4f) {
                c.hoverAlpha.animateTo(0.0f, 24.0f, 0.90f);
                woke = true;
            }
            if (std::fabs(c.hoverLift.target) > 1e-4f) {
                c.hoverLift.animateTo(0.0f, 24.0f, 0.86f);
                woke = true;
            }
        }
    }

    // 3. Per-icon hover-enter & open-state signature choreography (pqoqubbw/icons + Apple macOS)
    if (hoverTargetChanged && !rm) {
        if (nonMediaId == core::TopBarHitId::WifiMenu) {
            c.wifiWaveActive = true;
            c.wifiWaveAgeSec = 0.0f;
            woke = true;
        } else if (nonMediaId == core::TopBarHitId::BluetoothMenu) {
            c.btPulseActive = true;
            c.btPulseAgeSec = 0.0f;
            woke = true;
        } else if (nonMediaId == core::TopBarHitId::DisplayMenu) {
            c.sunAngle.animateTo(c.sunAngle.target + 45.0f, 19.0f, 0.64f);
            woke = true;
        } else if (nonMediaId == core::TopBarHitId::VolumeMenu) {
            if (!m.volumeMuted && m.volumePercent > 0) {
                c.volumeWaveActive = true;
                c.volumeWaveAgeSec = 0.0f;
            } else {
                c.volumeMuteShake.velocity = 42.0f;
                c.volumeMuteShake.animateTo(0.0f, 36.0f, 0.40f);
            }
            woke = true;
        }
    }

    const float sunExpTgt = (!rm && (nonMediaId == core::TopBarHitId::DisplayMenu || controller_.openPopup() == core::TopBarPopupKind::DisplayMenu)) ? 0.68f : 0.0f;
    if (std::fabs(c.sunRayExpand.target - sunExpTgt) > 1e-4f) {
        if (rm) c.sunRayExpand.snap(0.0f);
        else { c.sunRayExpand.animateTo(sunExpTgt, 22.0f, 0.72f); woke = true; }
    }

    const float searchTgt = (!rm && nonMediaId == core::TopBarHitId::SearchAction) ? 0.85f : 0.0f;
    if (std::fabs(c.searchNudge.target - searchTgt) > 1e-4f) {
        if (rm) c.searchNudge.snap(0.0f);
        else { c.searchNudge.animateTo(searchTgt, 24.0f, 0.62f); woke = true; }
    }

    const float ccKnobTgt = (nonMediaId == core::TopBarHitId::ControlCenter || controller_.openPopup() == core::TopBarPopupKind::ControlCenter) ? 1.0f : 0.0f;
    if (std::fabs(c.controlKnobMix.target - ccKnobTgt) > 1e-4f) {
        if (rm) c.controlKnobMix.snap(ccKnobTgt);
        else { c.controlKnobMix.animateTo(ccKnobTgt, 24.0f, 0.58f); woke = true; }
    }

    const float stageSlideTgt = (!rm && nonMediaId == core::TopBarHitId::StageDeckToggle) ? 0.90f : 0.0f;
    if (std::fabs(c.stageHoverSlide.target - stageSlideTgt) > 1e-4f) {
        if (rm) c.stageHoverSlide.snap(0.0f);
        else { c.stageHoverSlide.animateTo(stageSlideTgt, 22.0f, 0.70f); woke = true; }
    }

    const bool overTrayDots = (nonMediaTray == -1 || nonMediaId == core::TopBarHitId::TrayOverflowToggle ||
        controller_.openPopup() == core::TopBarPopupKind::TrayOverflowMenu);
    const float dotsTgt = (!rm && overTrayDots) ? 1.0f : 0.0f;
    if (std::fabs(c.trayDotsSpread.target - dotsTgt) > 1e-4f) {
        if (rm) c.trayDotsSpread.snap(0.0f);
        else { c.trayDotsSpread.animateTo(dotsTgt, 24.0f, 0.60f); woke = true; }
    }

    c.lastHoverId = nonMediaId;
    c.lastHoverTray = nonMediaTray;

    if (woke && controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
        if (!hasActiveBarMediaAnim() && !hasActiveBarChromeAnim()) {
            lastBarAnimMs_ = currentQpcMs();
        } else if (lastBarAnimMs_ <= 0.0) {
            lastBarAnimMs_ = currentQpcMs();
        }
        barAnimPacer_.setAnimating(hasActiveBarMediaAnim() || hasActiveBarChromeAnim());
    }
}

void TopBarOverlay::onBarChromeButtonDown(core::TopBarHitId hitId, int trayIdx, const RectF& hitRect) {
    auto& c = chromeAnim_;
    const double nowMs = currentQpcMs();
    c.pressedId = hitId;
    c.pressedTray = trayIdx;
    c.isPressedHeld = true;
    c.pressedDownMs = nowMs;

    if (mediaAnim_.reducedMotion) return;

    c.pressedScale.velocity = std::min(c.pressedScale.velocity, -3.6f);
    c.pressedScale.animateTo(0.84f, 36.0f, 0.78f);
    c.hoverPillScale.velocity = std::min(c.hoverPillScale.velocity, -2.0f);
    c.hoverPillScale.animateTo(0.91f, 34.0f, 0.80f);
    c.pressGlow = 1.0f;
    c.rippleRect = hitRect;
    c.rippleAgeSec = 0.0f;
    c.rippleActive = true;

    // Extra click-specific micro-flourishes per icon
    if (hitId == core::TopBarHitId::WifiMenu) {
        c.wifiWaveActive = true;
        c.wifiWaveAgeSec = 0.0f;
    } else if (hitId == core::TopBarHitId::BluetoothMenu) {
        c.btPulseActive = true;
        c.btPulseAgeSec = 0.0f;
    } else if (hitId == core::TopBarHitId::DisplayMenu) {
        c.sunAngle.animateTo(c.sunAngle.target + 45.0f, 22.0f, 0.58f);
        c.sunRayExpand.velocity = std::clamp(c.sunRayExpand.velocity + 5.0f, -3.0f, 8.0f);
        c.sunRayExpand.animateTo(0.75f, 24.0f, 0.60f);
    } else if (hitId == core::TopBarHitId::VolumeMenu) {
        if (!controller_.metrics().volumeMuted) {
            c.volumeWaveActive = true;
            c.volumeWaveAgeSec = 0.0f;
        } else {
            c.volumeMuteShake.velocity = 60.0f;
            c.volumeMuteShake.animateTo(0.0f, 36.0f, 0.36f);
        }
    } else if (hitId == core::TopBarHitId::SearchAction) {
        c.searchNudge.velocity = std::clamp(c.searchNudge.velocity + 7.5f, -4.0f, 12.0f);
        c.searchNudge.animateTo(0.85f, 24.0f, 0.54f);
    } else if (hitId == core::TopBarHitId::ImeIndicator) {
        c.imeFlipScaleX.snap(0.28f);
        c.imeFlipScaleX.velocity = 4.0f;
        c.imeFlipScaleX.animateTo(1.0f, 26.0f, 0.54f);
    } else if (hitId == core::TopBarHitId::StageDeckToggle) {
        c.stageHoverSlide.velocity = std::clamp(c.stageHoverSlide.velocity + 6.5f, -4.0f, 10.0f);
        c.stageHoverSlide.animateTo(0.90f, 22.0f, 0.56f);
    } else if (trayIdx == -1 || hitId == core::TopBarHitId::TrayOverflowToggle) {
        c.trayDotsSpread.velocity = std::clamp(c.trayDotsSpread.velocity + 5.5f, -3.0f, 9.0f);
        c.trayDotsSpread.animateTo(1.0f, 24.0f, 0.54f);
    }

    if (controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
        lastBarAnimMs_ = nowMs;
        barAnimPacer_.setAnimating(true);
    }
}

void TopBarOverlay::releaseBarChromeButton() {
    auto& c = chromeAnim_;
    if (!c.isPressedHeld) return;
    c.isPressedHeld = false;
    if (mediaAnim_.reducedMotion) {
        c.pressedScale.snap(1.0f);
        c.hoverPillScale.snap(1.0f);
        c.pressedId = core::TopBarHitId::None;
        c.pressedTray = -2;
        return;
    }
    const bool stillHov = (c.pressedTray >= -1)
        ? (controller_.hoveredTrayIndex() == c.pressedTray)
        : (c.pressedId != core::TopBarHitId::None && controller_.hoveredBarItem() == c.pressedId);
    c.pressedScale.velocity = std::max(c.pressedScale.velocity, 3.4f);
    c.pressedScale.animateTo(stillHov ? 1.06f : 1.00f, 28.0f, 0.50f);
    c.hoverPillScale.velocity = std::max(c.hoverPillScale.velocity, 1.4f);
    c.hoverPillScale.animateTo(1.0f, 24.0f, 0.60f);

    if (controller_.isBarVisible() && (!barHwnd_ || IsWindowVisible(barHwnd_))) {
        lastBarAnimMs_ = currentQpcMs();
        barAnimPacer_.setAnimating(true);
    }
}

void TopBarOverlay::syncPopupUiAnimTargets(bool resetLayout) {
    auto& p = popupUiAnim_;
    const auto kind = controller_.openPopup();
    if (kind == core::TopBarPopupKind::None) {
        p = PopupUiAnimRuntime{};
        return;
    }
    const auto& layout = controller_.popupLayout();
    const bool rm = mediaAnim_.reducedMotion;
    const bool kindChanged = (kind != p.trackedKind) || resetLayout;
    if (kindChanged) {
        p.trackedKind = kind;
        p.initialized = true;
        p.hasRowTarget = false;
        p.rowAlpha.snap(0.0f);
        p.hasCalTarget = false;
        p.calAlpha.snap(0.0f);
        p.pressedRow = -1;
        p.isRowHeld = false;
        p.pressedRowScale.snap(1.0f);
        p.pressedRowGlow = 0.0f;
        p.bouncedBadgeRow = -1;
        p.bouncedBadgeScale.snap(1.0f);
        p.slidersInitialized = false;
    }

    bool woke = false;

    // 1. Sliding hover pill for standard menu rows & Control Center left connectivity rows (0..2)
    const int hovRow = controller_.hoveredPopupRow();
    const bool validMenuRow = (hovRow >= 0 && static_cast<size_t>(hovRow) < layout.rows.size()) &&
        layout.rows[static_cast<size_t>(hovRow)].style != core::TopBarRowStyle::TrayGridTile &&
        (kind != core::TopBarPopupKind::ControlCenter || hovRow <= 2);
    if (validMenuRow) {
        const RectF tr = layout.rows[static_cast<size_t>(hovRow)].rect;
        const bool snap = rm || !p.hasRowTarget || p.rowAlpha.value < 0.08f || resetLayout;
        if (snap) {
            p.rowLeft.snap(tr.left);
            p.rowTop.snap(tr.top);
            p.rowRight.snap(tr.right);
            p.rowBottom.snap(tr.bottom);
        } else if (std::fabs(p.rowTop.target - tr.top) > 0.25f ||
                   std::fabs(p.rowBottom.target - tr.bottom) > 0.25f ||
                   std::fabs(p.rowLeft.target - tr.left) > 0.25f) {
            p.rowLeft.animateTo(tr.left, 30.0f, 0.86f);
            p.rowTop.animateTo(tr.top, 30.0f, 0.86f);
            p.rowRight.animateTo(tr.right, 30.0f, 0.86f);
            p.rowBottom.animateTo(tr.bottom, 30.0f, 0.86f);
            woke = true;
        }
        p.hasRowTarget = true;
        if (rm || resetLayout) {
            p.rowAlpha.snap(1.0f);
        } else if (std::fabs(p.rowAlpha.target - 1.0f) > 1e-4f) {
            p.rowAlpha.animateTo(1.0f, 26.0f, 0.88f);
            woke = true;
        }
    } else {
        if (rm || resetLayout) {
            p.rowAlpha.snap(0.0f);
        } else if (std::fabs(p.rowAlpha.target) > 1e-4f) {
            p.rowAlpha.animateTo(0.0f, 26.0f, 0.90f);
            woke = true;
        }
    }

    // 2. 2D sliding hover squircle for Calendar cells
    const int hovCal = (kind == core::TopBarPopupKind::Calendar) ? controller_.hoveredCalendarCell() : -1;
    const bool validCal = (hovCal >= 0 && static_cast<size_t>(hovCal) < layout.calendarCells.size() &&
        layout.calendarCells[static_cast<size_t>(hovCal)].day > 0 &&
        !layout.calendarCells[static_cast<size_t>(hovCal)].isToday);
    if (validCal) {
        const RectF cr = layout.calendarCells[static_cast<size_t>(hovCal)].rect;
        const bool snap = rm || !p.hasCalTarget || p.calAlpha.value < 0.08f || resetLayout;
        if (snap) {
            p.calLeft.snap(cr.left);
            p.calTop.snap(cr.top);
            p.calRight.snap(cr.right);
            p.calBottom.snap(cr.bottom);
        } else if (std::fabs(p.calLeft.target - cr.left) > 0.25f || std::fabs(p.calTop.target - cr.top) > 0.25f) {
            p.calLeft.animateTo(cr.left, 28.0f, 0.84f);
            p.calTop.animateTo(cr.top, 28.0f, 0.84f);
            p.calRight.animateTo(cr.right, 28.0f, 0.84f);
            p.calBottom.animateTo(cr.bottom, 28.0f, 0.84f);
            woke = true;
        }
        p.hasCalTarget = true;
        if (rm || resetLayout) p.calAlpha.snap(1.0f);
        else if (std::fabs(p.calAlpha.target - 1.0f) > 1e-4f) {
            p.calAlpha.animateTo(1.0f, 24.0f, 0.88f);
            woke = true;
        }
    } else {
        if (rm || resetLayout) p.calAlpha.snap(0.0f);
        else if (std::fabs(p.calAlpha.target) > 1e-4f) {
            p.calAlpha.animateTo(0.0f, 24.0f, 0.90f);
            woke = true;
        }
    }

    // 3. Smooth viscous sliders for ControlCenter & VolumeMenu
    const float tgtDisp = layout.hasDisplaySlider ? static_cast<float>(layout.displaySliderPercent) : 0.0f;
    const float tgtVol = static_cast<float>(layout.volumeSliderPercent);
    if (!p.slidersInitialized || rm || resetLayout) {
        p.slidersInitialized = true;
        p.displaySlider.snap(tgtDisp);
        p.volumeSlider.snap(tgtVol);
    } else {
        if (draggingDisplaySlider_) {
            p.displaySlider.snap(tgtDisp);
        } else if (std::fabs(p.displaySlider.target - tgtDisp) > 0.1f) {
            p.displaySlider.animateTo(tgtDisp, 26.0f, 0.84f);
            woke = true;
        }
        if (draggingVolumeSlider_) {
            p.volumeSlider.snap(tgtVol);
        } else if (std::fabs(p.volumeSlider.target - tgtVol) > 0.1f) {
            p.volumeSlider.animateTo(tgtVol, 26.0f, 0.84f);
            woke = true;
        }
    }
    const float dispActTgt = (!rm && draggingDisplaySlider_) ? 1.0f : 0.0f;
    const float volActTgt = (!rm && draggingVolumeSlider_) ? 1.0f : 0.0f;
    if (std::fabs(p.displaySliderActive.target - dispActTgt) > 1e-4f) {
        if (rm || resetLayout) p.displaySliderActive.snap(dispActTgt);
        else { p.displaySliderActive.animateTo(dispActTgt, 26.0f, 0.78f); woke = true; }
    }
    if (std::fabs(p.volumeSliderActive.target - volActTgt) > 1e-4f) {
        if (rm || resetLayout) p.volumeSliderActive.snap(volActTgt);
        else { p.volumeSliderActive.animateTo(volActTgt, 26.0f, 0.78f); woke = true; }
    }

    if (woke && !resetLayout) {
        if (!popupOpenSpring_.active && !popupMeniscusSpring_.active) {
            lastPopupAnimMs_ = currentQpcMs();
        }
        popupPacer_.setAnimating(true);
    }
}

void TopBarOverlay::onPopupRowButtonDown(int rowIdx, core::TopBarActionId action) {
    if (rowIdx < 0 || mediaAnim_.reducedMotion) return;
    auto& p = popupUiAnim_;
    const double nowMs = currentQpcMs();
    p.pressedRow = rowIdx;
    p.isRowHeld = true;
    p.pressedRowDownMs = nowMs;
    p.pressedRowScale.velocity = std::min(p.pressedRowScale.velocity, -1.6f);
    p.pressedRowScale.animateTo(0.955f, 34.0f, 0.80f);
    p.pressedRowGlow = 1.0f;

    if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter && rowIdx <= 4) {
        p.bouncedBadgeRow = rowIdx;
        p.bouncedBadgeScale.snap(0.84f);
        p.bouncedBadgeScale.velocity = 4.8f;
        p.bouncedBadgeScale.animateTo(1.0f, 26.0f, 0.50f);
        if (rowIdx == 0 || action == core::TopBarActionId::ControlOpenWifi) {
            chromeAnim_.wifiWaveActive = true;
            chromeAnim_.wifiWaveAgeSec = 0.0f;
        } else if (rowIdx == 1 || action == core::TopBarActionId::BluetoothToggle) {
            chromeAnim_.btPulseActive = true;
            chromeAnim_.btPulseAgeSec = 0.0f;
        }
    }

    lastPopupAnimMs_ = nowMs;
    popupPacer_.setAnimating(true);
}

void TopBarOverlay::releasePopupRowButton() {
    auto& p = popupUiAnim_;
    if (!p.isRowHeld) return;
    p.isRowHeld = false;
    if (mediaAnim_.reducedMotion) {
        p.pressedRowScale.snap(1.0f);
        p.pressedRow = -1;
        return;
    }
    p.pressedRowScale.velocity = std::max(p.pressedRowScale.velocity, 1.5f);
    p.pressedRowScale.animateTo(1.0f, 26.0f, 0.58f);
    if (controller_.openPopup() != core::TopBarPopupKind::None) {
        lastPopupAnimMs_ = currentQpcMs();
        popupPacer_.setAnimating(true);
    }
}

bool TopBarOverlay::hasActiveBarChromeAnim() const noexcept {
    const auto& c = chromeAnim_;
    if (c.isPressedHeld) return true;
    if (c.hoverLeft.active || c.hoverTop.active || c.hoverRight.active || c.hoverBottom.active ||
        c.hoverAlpha.active || c.hoverPillScale.active || c.hoverLift.active ||
        c.pressedScale.active || c.pressGlow > 0.004f || c.rippleActive ||
        c.wifiWaveActive || c.btPulseActive || c.sunAngle.active || c.sunRayExpand.active ||
        c.volumeWaveActive || c.volumeMuteShake.active || c.searchNudge.active ||
        c.controlKnobMix.active || c.stageActiveMorph.active || c.stageHoverSlide.active ||
        c.imeFlipScaleX.active || c.trayDotsSpread.active ||
        c.resourceBars[0].active || c.resourceBars[1].active || c.resourceBars[2].active) {
        return true;
    }
    return false;
}

bool TopBarOverlay::hasActivePopupUiAnim() const noexcept {
    if (controller_.openPopup() == core::TopBarPopupKind::None) return false;
    const auto& p = popupUiAnim_;
    if (p.isRowHeld) return true;
    if (p.rowLeft.active || p.rowTop.active || p.rowRight.active || p.rowBottom.active || p.rowAlpha.active ||
        p.calLeft.active || p.calTop.active || p.calRight.active || p.calBottom.active || p.calAlpha.active ||
        p.pressedRowScale.active || p.pressedRowGlow > 0.004f || p.bouncedBadgeScale.active ||
        p.displaySlider.active || p.volumeSlider.active ||
        p.displaySliderActive.active || p.volumeSliderActive.active) {
        return true;
    }
    if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter &&
        (chromeAnim_.wifiWaveActive || chromeAnim_.sunAngle.active || chromeAnim_.volumeWaveActive)) {
        return true;
    }
    return false;
}

TopBarChromeAnimState TopBarOverlay::buildChromeAnimState() const noexcept {
    TopBarChromeAnimState s{};
    const auto& c = chromeAnim_;
    s.hasHoverPill = c.hasHoverTarget;
    s.hoverPillRect = RectF{ c.hoverLeft.value, c.hoverTop.value, c.hoverRight.value, c.hoverBottom.value };
    s.hoverPillAlpha = std::clamp(c.hoverAlpha.value, 0.0f, 1.0f);
    s.hoverPillScale = std::clamp(c.hoverPillScale.value, 0.80f, 1.12f);

    s.pressedItemId = (c.isPressedHeld || c.pressedScale.active) ? c.pressedId : core::TopBarHitId::None;
    s.pressedTrayIndex = (c.isPressedHeld || c.pressedScale.active) ? c.pressedTray : -2;
    s.pressedItemScale = std::clamp(c.pressedScale.value, 0.72f, 1.18f);
    s.pressedPressGlow = std::clamp(c.pressGlow, 0.0f, 1.0f);
    s.rippleTargetRect = c.rippleRect;
    if (c.rippleActive && c.rippleAgeSec < kMediaRippleDurationSec) {
        const float lin = std::clamp(c.rippleAgeSec / kMediaRippleDurationSec, 0.0f, 1.0f);
        const float inv = 1.0f - lin;
        s.rippleProgress = 1.0f - inv * inv * inv;
        s.rippleAlpha = inv * inv;
    } else {
        s.rippleProgress = 1.0f;
        s.rippleAlpha = 0.0f;
    }

    s.hoveredItemId = c.lastHoverId;
    s.hoveredTrayIndex = c.lastHoverTray;
    s.hoveredLift = std::clamp(c.hoverLift.value, 0.0f, 1.0f);

    s.wifiWaveProgress = c.wifiWaveActive ? std::clamp(c.wifiWaveAgeSec / 0.42f, 0.0f, 1.0f) : 1.0f;
    s.bluetoothPulse = c.btPulseActive ? std::clamp(c.btPulseAgeSec / 0.26f, 0.0f, 1.0f) : 0.0f;
    s.sunAngleDeg = c.sunAngle.value;
    s.sunRayExpand = std::clamp(c.sunRayExpand.value, -0.3f, 1.2f);
    s.volumeWaveProgress = c.volumeWaveActive ? std::clamp(c.volumeWaveAgeSec / 0.36f, 0.0f, 1.0f) : 1.0f;
    s.volumeMuteShakeDip = std::clamp(c.volumeMuteShake.value, -3.2f, 3.2f);
    s.searchNudge = std::clamp(c.searchNudge.value, -0.4f, 1.3f);
    s.controlKnobMix = std::clamp(c.controlKnobMix.value, -0.18f, 1.18f);
    s.stageActiveMorph = c.initialized ? std::clamp(c.stageActiveMorph.value, 0.0f, 1.0f) : (controller_.metrics().stagingEnabled ? 1.0f : 0.0f);
    s.stageHoverSlide = std::clamp(c.stageHoverSlide.value, -0.3f, 1.2f);
    s.imeFlipScaleX = std::clamp(c.imeFlipScaleX.value, 0.18f, 1.15f);
    s.trayDotsSpread = std::clamp(c.trayDotsSpread.value, -0.2f, 1.3f);
    s.hasResourceSprings = c.initialized;
    for (int i = 0; i < 3; ++i) {
        s.resourceBars[i] = std::clamp(c.resourceBars[i].value, 0.16f, 1.0f);
    }
    return s;
}

TopBarPopupAnimState TopBarOverlay::buildPopupUiAnimState() const noexcept {
    TopBarPopupAnimState s{};
    const auto& p = popupUiAnim_;
    s.hasSlidingRow = p.hasRowTarget;
    s.slidingRowRect = RectF{ p.rowLeft.value, p.rowTop.value, p.rowRight.value, p.rowBottom.value };
    s.slidingRowAlpha = std::clamp(p.rowAlpha.value, 0.0f, 1.0f);

    s.hasSlidingCal = p.hasCalTarget;
    s.slidingCalRect = RectF{ p.calLeft.value, p.calTop.value, p.calRight.value, p.calBottom.value };
    s.slidingCalAlpha = std::clamp(p.calAlpha.value, 0.0f, 1.0f);

    s.pressedRowIndex = (p.isRowHeld || p.pressedRowScale.active) ? p.pressedRow : -1;
    s.pressedRowScale = std::clamp(p.pressedRowScale.value, 0.90f, 1.06f);
    s.pressedRowGlow = std::clamp(p.pressedRowGlow, 0.0f, 1.0f);

    s.bouncedBadgeRow = p.bouncedBadgeScale.active ? p.bouncedBadgeRow : -1;
    s.bouncedBadgeScale = std::clamp(p.bouncedBadgeScale.value, 0.76f, 1.18f);

    s.hasSliderSprings = p.slidersInitialized;
    s.displaySliderValue = std::clamp(p.displaySlider.value, 0.0f, 100.0f);
    s.volumeSliderValue = std::clamp(p.volumeSlider.value, 0.0f, 100.0f);
    s.displaySliderActive = std::clamp(p.displaySliderActive.value, 0.0f, 1.0f);
    s.volumeSliderActive = std::clamp(p.volumeSliderActive.value, 0.0f, 1.0f);

    s.wifiWaveProgress = chromeAnim_.wifiWaveActive ? std::clamp(chromeAnim_.wifiWaveAgeSec / 0.42f, 0.0f, 1.0f) : 1.0f;
    s.sunAngleDeg = chromeAnim_.sunAngle.value;
    s.volumeWaveProgress = chromeAnim_.volumeWaveActive ? std::clamp(chromeAnim_.volumeWaveAgeSec / 0.36f, 0.0f, 1.0f) : 1.0f;
    return s;
}

bool TopBarOverlay::advanceChromeAndPopupAnim(
    double dtSec,
    double nowMs,
    bool allowAutoRelease,
    bool& outBarChanged,
    bool& outPopChanged) {
    outBarChanged = false;
    outPopChanged = false;
    dtSec = std::clamp(dtSec, 0.0, 0.05);
    if (dtSec <= 1e-6) return false;

    if (allowAutoRelease) {
        const bool lDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (chromeAnim_.isPressedHeld && !lDown && (nowMs - chromeAnim_.pressedDownMs) >= 85.0) {
            releaseBarChromeButton();
            outBarChanged = true;
        }
        if (popupUiAnim_.isRowHeld && !lDown && (nowMs - popupUiAnim_.pressedRowDownMs) >= 85.0) {
            releasePopupRowButton();
            outPopChanged = true;
        }
    }

    auto adv = [dtSec](core::ViscousSpring& sp) -> bool {
        return sp.active && sp.advance(dtSec);
    };

    auto& c = chromeAnim_;
    bool bc = false;
    bc = adv(c.hoverLeft) || bc;
    bc = adv(c.hoverTop) || bc;
    bc = adv(c.hoverRight) || bc;
    bc = adv(c.hoverBottom) || bc;
    bc = adv(c.hoverAlpha) || bc;
    bc = adv(c.hoverPillScale) || bc;
    bc = adv(c.hoverLift) || bc;
    bc = adv(c.pressedScale) || bc;
    if (c.pressGlow > 0.0f) {
        c.pressGlow = std::max(0.0f, c.pressGlow - static_cast<float>(dtSec) / 0.16f);
        bc = true;
    }
    if (c.rippleActive) {
        c.rippleAgeSec += static_cast<float>(dtSec);
        if (c.rippleAgeSec >= kMediaRippleDurationSec) {
            c.rippleActive = false;
            c.rippleAgeSec = kMediaRippleDurationSec;
        }
        bc = true;
    }
    if (c.wifiWaveActive) {
        c.wifiWaveAgeSec += static_cast<float>(dtSec);
        if (c.wifiWaveAgeSec >= 0.42f) {
            c.wifiWaveActive = false;
            c.wifiWaveAgeSec = 0.42f;
        }
        bc = true;
        if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter) outPopChanged = true;
    }
    if (c.btPulseActive) {
        c.btPulseAgeSec += static_cast<float>(dtSec);
        if (c.btPulseAgeSec >= 0.26f) {
            c.btPulseActive = false;
            c.btPulseAgeSec = 0.26f;
        }
        bc = true;
    }
    if (adv(c.sunAngle)) {
        bc = true;
        if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter) outPopChanged = true;
    }
    bc = adv(c.sunRayExpand) || bc;
    if (c.volumeWaveActive) {
        c.volumeWaveAgeSec += static_cast<float>(dtSec);
        if (c.volumeWaveAgeSec >= 0.36f) {
            c.volumeWaveActive = false;
            c.volumeWaveAgeSec = 0.36f;
        }
        bc = true;
        if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter ||
            controller_.openPopup() == core::TopBarPopupKind::VolumeMenu) {
            outPopChanged = true;
        }
    }
    bc = adv(c.volumeMuteShake) || bc;
    bc = adv(c.searchNudge) || bc;
    bc = adv(c.controlKnobMix) || bc;
    bc = adv(c.stageActiveMorph) || bc;
    bc = adv(c.stageHoverSlide) || bc;
    bc = adv(c.imeFlipScaleX) || bc;
    bc = adv(c.trayDotsSpread) || bc;
    for (int i = 0; i < 3; ++i) bc = adv(c.resourceBars[i]) || bc;
    if (bc) outBarChanged = true;

    if (controller_.openPopup() != core::TopBarPopupKind::None) {
        auto& p = popupUiAnim_;
        bool pc = false;
        pc = adv(p.rowLeft) || pc;
        pc = adv(p.rowTop) || pc;
        pc = adv(p.rowRight) || pc;
        pc = adv(p.rowBottom) || pc;
        pc = adv(p.rowAlpha) || pc;
        pc = adv(p.calLeft) || pc;
        pc = adv(p.calTop) || pc;
        pc = adv(p.calRight) || pc;
        pc = adv(p.calBottom) || pc;
        pc = adv(p.calAlpha) || pc;
        pc = adv(p.pressedRowScale) || pc;
        if (p.pressedRowGlow > 0.0f) {
            p.pressedRowGlow = std::max(0.0f, p.pressedRowGlow - static_cast<float>(dtSec) / 0.16f);
            pc = true;
        }
        pc = adv(p.bouncedBadgeScale) || pc;
        pc = adv(p.displaySlider) || pc;
        pc = adv(p.volumeSlider) || pc;
        pc = adv(p.displaySliderActive) || pc;
        pc = adv(p.volumeSliderActive) || pc;
        if (pc) outPopChanged = true;
    }

    return outBarChanged || outPopChanged;
}

void TopBarOverlay::onBarAnimTick(double nowMs) {
    if (!barHwnd_ || !controller_.isBarVisible() || !IsWindowVisible(barHwnd_)) {
        barAnimPacer_.setAnimating(false);
        return;
    }
    if (lastBarAnimMs_ <= 0.0) lastBarAnimMs_ = nowMs;
    const double dtSec = std::clamp((nowMs - lastBarAnimMs_) / 1000.0, 1.0 / 240.0, 0.05);
    lastBarAnimMs_ = nowMs;

    bool barChanged = false;
    bool popChanged = false;
    bool barChromeCh = false;
    bool popUiCh = false;
    advanceMediaAnim(dtSec, nowMs, true, barChanged, popChanged);
    advanceChromeAndPopupAnim(dtSec, nowMs, true, barChromeCh, popUiCh);
    barChanged = barChanged || barChromeCh;
    popChanged = popChanged || popUiCh;

    if (barChanged) {
        renderBar(true);
    }
    if (popChanged && controller_.openPopup() != core::TopBarPopupKind::None) {
        renderPopup(false);
    }
    barAnimPacer_.setAnimating(hasActiveBarMediaAnim() || hasActiveBarChromeAnim());
}

void TopBarOverlay::stepMediaAnimForTest(double dtSec) {
    syncMediaPlayingMorph(controller_.metrics().mediaPlaying, !mediaAnim_.initialized);
    syncBarChromeState(!chromeAnim_.initialized);
    if (controller_.openPopup() != core::TopBarPopupKind::None) {
        syncPopupUiAnimTargets(false);
    }
    const double step = std::clamp(dtSec, 0.001, 0.05);
    if (lastBarAnimMs_ <= 0.0) lastBarAnimMs_ = currentQpcMs();
    lastBarAnimMs_ += step * 1000.0;
    bool barChanged = false;
    bool popChanged = false;
    bool barChromeCh = false;
    bool popUiCh = false;
    advanceMediaAnim(step, lastBarAnimMs_, false, barChanged, popChanged);
    advanceChromeAndPopupAnim(step, lastBarAnimMs_, false, barChromeCh, popUiCh);
    barChanged = barChanged || barChromeCh;
    popChanged = popChanged || popUiCh;
    if (barHwnd_ && barChanged) {
        renderBar(false);
    }
    if (popupHwnd_ && popChanged && controller_.openPopup() != core::TopBarPopupKind::None) {
        renderPopup(false);
    }
    barAnimPacer_.setAnimating(false);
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
    bool barMediaChanged = false;
    bool popMediaChanged = false;
    bool barChromeCh = false;
    bool popUiCh = false;
    if (controller_.openPopup() == core::TopBarPopupKind::ControlCenter) {
        advanceMediaAnim(dtSec, nowMs, true, barMediaChanged, popMediaChanged);
    }
    advanceChromeAndPopupAnim(dtSec, nowMs, true, barChromeCh, popUiCh);
    const bool hadGlint = popupGlintDirty_;
    popupGlintDirty_ = false;
    if (a1 || a2 || popMediaChanged || popUiCh || hadGlint) {
        renderPopup(false);
    }
    if ((barMediaChanged || barChromeCh) && controller_.isBarVisible()) {
        renderBar(true);
    }
    popupPacer_.setAnimating(a1 || a2 || popupGlintDirty_ || hasActivePopupMediaAnim() || hasActivePopupUiAnim());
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

void TopBarOverlay::armPopupOutsideWatchState(
    PopupOutsideWatchState& state,
    ULONGLONG nowTickMs,
    bool escapeDownNow,
    bool mouseBtnDownNow) noexcept {
    state.openedTickMs = nowTickMs;
    state.wasEscapeDown = escapeDownNow;
    state.wasBtnDown = mouseBtnDownNow;
    state.sawBtnRelease = !mouseBtnDownNow;
    state.btnReleasedTickMs = mouseBtnDownNow ? 0ULL : nowTickMs;
}

TopBarOverlay::PopupOutsideWatchDecision TopBarOverlay::evaluatePopupOutsideWatch(
    PopupOutsideWatchState& state,
    ULONGLONG nowTickMs,
    ULONGLONG lastBarClickTickMs,
    ULONGLONG lastPopupClickTickMs,
    bool draggingSlider,
    bool escapeDownNow,
    bool mouseBtnDownNow,
    bool mouseFastClickLatch,
    bool cursorInSafeRegion,
    bool* outNeedFlushMouseLatch) noexcept {
    if (outNeedFlushMouseLatch) *outNeedFlushMouseLatch = false;

    const bool prevEscDown = state.wasEscapeDown;
    state.wasEscapeDown = escapeDownNow;
    const bool escRisingEdge = escapeDownNow && !prevEscDown;

    // Track release of the opening (or prior) button press even during the grace window,
    // and instruct caller to flush stale 0x0001 mouse latches upon release.
    if (state.wasBtnDown && !mouseBtnDownNow) {
        state.wasBtnDown = false;
        state.sawBtnRelease = true;
        state.btnReleasedTickMs = nowTickMs;
        if (outNeedFlushMouseLatch) *outNeedFlushMouseLatch = true;
        return PopupOutsideWatchDecision::KeepOpen;
    }

    if (draggingSlider) {
        state.wasBtnDown = mouseBtnDownNow;
        if (!mouseBtnDownNow && !state.sawBtnRelease) {
            state.sawBtnRelease = true;
            state.btnReleasedTickMs = nowTickMs;
        }
        return PopupOutsideWatchDecision::KeepOpen;
    }

    const ULONGLONG sinceOpen = (nowTickMs >= state.openedTickMs) ? (nowTickMs - state.openedTickMs) : 0ULL;
    const ULONGLONG sinceBar = (nowTickMs >= lastBarClickTickMs) ? (nowTickMs - lastBarClickTickMs) : 0ULL;
    const ULONGLONG sincePop = (nowTickMs >= lastPopupClickTickMs) ? (nowTickMs - lastPopupClickTickMs) : 0ULL;
    if (sinceOpen < 120ULL || sinceBar < 120ULL || sincePop < 120ULL) {
        state.wasBtnDown = mouseBtnDownNow;
        return PopupOutsideWatchDecision::KeepOpen;
    }

    if (escRisingEdge) {
        state.wasBtnDown = mouseBtnDownNow;
        return PopupOutsideWatchDecision::DismissEscape;
    }

    const bool risingClick = mouseBtnDownNow && !state.wasBtnDown && state.sawBtnRelease;
    const bool latchedTap = !mouseBtnDownNow && !state.wasBtnDown && state.sawBtnRelease &&
        mouseFastClickLatch &&
        state.btnReleasedTickMs > 0ULL &&
        nowTickMs >= state.btnReleasedTickMs &&
        (nowTickMs - state.btnReleasedTickMs) >= 80ULL &&
        sinceOpen >= 200ULL;
    state.wasBtnDown = mouseBtnDownNow;

    if ((risingClick || latchedTap) && !cursorInSafeRegion) {
        return PopupOutsideWatchDecision::DismissOutsideClick;
    }
    return PopupOutsideWatchDecision::KeepOpen;
}

void TopBarOverlay::armPopupOutsideWatch() {
    if (!barHwnd_ || testIsolateExternalActions_) return;
    const ULONGLONG nowTick = GetTickCount64();
    const SHORT escState = GetAsyncKeyState(VK_ESCAPE);
    const SHORT lState = GetAsyncKeyState(VK_LBUTTON);
    const SHORT rState = GetAsyncKeyState(VK_RBUTTON);
    const bool escDown = (escState & 0x8000) != 0;
    const bool btnDown = ((lState | rState) & 0x8000) != 0;
    armPopupOutsideWatchState(outsideWatch_, nowTick, escDown, btnDown);
    if (!outsideWatchActive_) {
        outsideWatchActive_ = true;
        SetTimer(barHwnd_, kTimerPopupOutsideWatch, kPopupOutsideWatchIntervalMs, nullptr);
    }
}

void TopBarOverlay::logPopupDiag(const char* event, const char* detail) const {
    if (testIsolateExternalActions_ || allowCapture_ || !event) return;
    static std::filesystem::path diagPath = []() -> std::filesystem::path {
        PWSTR localAppData = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
            std::filesystem::path dir = std::filesystem::path(localAppData) / L"StageDeck";
            CoTaskMemFree(localAppData);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            return dir / L"topbar_popup_diag.log";
        }
        return {};
    }();
    if (diagPath.empty()) return;

    std::error_code ec;
    const auto sz = std::filesystem::file_size(diagPath, ec);
    const auto mode = (!ec && sz > 65536u) ? (std::ios::out | std::ios::trunc) : (std::ios::out | std::ios::app);
    std::ofstream ofs(diagPath, mode);
    if (!ofs) return;

    const ULONGLONG nowMs = GetTickCount64();
    const ULONGLONG elapsedMs = (outsideWatch_.openedTickMs > 0ULL && nowMs >= outsideWatch_.openedTickMs)
        ? (nowMs - outsideWatch_.openedTickMs) : 0ULL;
    POINT cur{};
    const bool hasCur = (GetCursorPos(&cur) != FALSE);
    const int lx = hasCur ? static_cast<int>(cur.x - monitorRect_.left) : -9999;
    const int ly = hasCur ? static_cast<int>(cur.y - monitorRect_.top) : -9999;
    const auto& b = controller_.popupLayout().bounds;
    const unsigned escLive = static_cast<unsigned>(static_cast<uint16_t>(GetKeyState(VK_ESCAPE)));
    const unsigned lLive = static_cast<unsigned>(static_cast<uint16_t>(GetKeyState(VK_LBUTTON)));
    const unsigned rLive = static_cast<unsigned>(static_cast<uint16_t>(GetKeyState(VK_RBUTTON)));

    char line[384]{};
    std::snprintf(line, sizeof(line),
        "t=%llu dt=%llu ev=%s kind=%d cur=(%d,%d) barH=%.0f pop=(%.0f,%.0f,%.0f,%.0f) key=(E:%04X,L:%04X,R:%04X) fg=%p%s%s\n",
        static_cast<unsigned long long>(nowMs),
        static_cast<unsigned long long>(elapsedMs),
        event,
        static_cast<int>(controller_.openPopup()),
        lx, ly,
        controller_.barHeightPx(),
        b.left, b.top, b.right, b.bottom,
        escLive, lLive, rLive,
        GetForegroundWindow(),
        (detail && detail[0]) ? " " : "",
        (detail && detail[0]) ? detail : "");
    ofs << line;
}

bool TopBarOverlay::renderPopup(bool forceSettled) {
    if (!popupHwnd_) return false;
    const auto curKind = controller_.openPopup();
    if (curKind == core::TopBarPopupKind::None) {
        setPopupLiveBackdropEnabled(false);
        draggingVolumeSlider_ = false;
        draggingDisplaySlider_ = false;
        outsideWatch_ = PopupOutsideWatchState{};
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
        popupUiAnim_ = PopupUiAnimRuntime{};
        popupPacer_.setAnimating(false);
        syncBarChromeState(false);
        if (barHwnd_ && outsideWatchActive_) {
            KillTimer(barHwnd_, kTimerPopupOutsideWatch);
            outsideWatchActive_ = false;
        }
        if (IsWindowVisible(popupHwnd_)) {
            ShowWindow(popupHwnd_, SW_HIDE);
        }
        return true;
    }

    const bool kindChanged = (curKind != lastPopupKind_);
    if (barHwnd_ && (!outsideWatchActive_ || kindChanged) && !testIsolateExternalActions_) {
        armPopupOutsideWatch();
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
    syncMediaPlayingMorph(controller_.metrics().mediaPlaying, !mediaAnim_.initialized);
    syncPopupUiAnimTargets(kindChanged || forceSettled);
    const TopBarMediaAnimState popMediaState = buildPopupMediaAnimState();
    const TopBarPopupAnimState popUiState = buildPopupUiAnimState();
    if (!renderer_.renderPopupGlass(
            popupHwnd_, controller_, trayBridge_.apps(), pad,
            scaleX, scaleY, opacity, translateY, archPx, fluidEnergy, popupPhaseTimeSec_,
            cursorInPopX_, cursorInPopY_, cursorGlintAlpha_,
            wantReadback ? &lastPopupPixels_ : nullptr,
            wantReadback,
            &popMediaState,
            &popUiState)) {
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
    popupPacer_.setAnimating(!forceSettled && (popupOpenSpring_.active || popupMeniscusSpring_.active || popupGlintDirty_ || hasActivePopupMediaAnim() || hasActivePopupUiAnim()));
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
        win::safe::shellExecuteDeElevated(L"explorer.exe", {}, {}, L"open", SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::DesktopRefresh:
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        break;
    case core::TopBarActionId::OpenDesktopFolder: {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
            win::safe::shellExecuteDeElevated(p, {}, {}, L"open", SW_SHOWNORMAL);
            CoTaskMemFree(p);
        }
        break;
    }
    case core::TopBarActionId::OpenDocumentsFolder: {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p)) && p) {
            win::safe::shellExecuteDeElevated(p, {}, {}, L"open", SW_SHOWNORMAL);
            CoTaskMemFree(p);
        }
        break;
    }
    case core::TopBarActionId::OpenThisPc:
        win::safe::shellExecuteDeElevated(L"explorer.exe", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", {}, L"open", SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenRunDialog:
        win::safe::shellExecuteDeElevated(L"explorer.exe", L"shell:::{2559a1f3-21d7-11d4-bdaf-00c04f60b9f0}", {}, L"open", SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::OpenTaskView:
        win::safe::shellExecuteDeElevated(L"explorer.exe", L"shell:::{3080F90D-D7AD-11D9-BD98-0000947B0257}", {}, L"open", SW_SHOWNORMAL);
        break;
    case core::TopBarActionId::MinimizeAllWindows:
        if (HWND shellTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            PostMessageW(shellTray, WM_COMMAND, 419 /*MIN_ALL*/, 0);
        }
        break;
    case core::TopBarActionId::OpenSearch:
        win::safe::shellExecuteDeElevated(L"search-ms:", {}, {}, L"open", SW_SHOWNORMAL);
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
        syncMediaHoverTargets();
        syncBarChromeState(false);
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
        syncMediaHoverTargets();
        syncBarChromeState(false);
        renderBar();
        return 0;
    }
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED: {
        bool anyRel = false;
        if (mediaAnim_.pressedBarIdx >= 0) {
            releaseMediaButton(mediaAnim_.pressedBarIdx, false);
            anyRel = true;
        }
        if (chromeAnim_.isPressedHeld) {
            releaseBarChromeButton();
            anyRel = true;
        }
        if (anyRel) renderBar();
        return 0;
    }
    case WM_LBUTTONDOWN: {
        lastBarClickTickMs_ = GetTickCount64();
        const float lx = static_cast<float>(GET_X_LPARAM(lp));
        const float ly = static_cast<float>(GET_Y_LPARAM(lp));
        const auto hitBarId = controller_.hitTestBar(lx, ly);
        const int hitTrayIdx = controller_.hitTestTrayIndex(lx, ly);
        const int hitMediaIdx = mediaIdxFromBarHit(hitBarId);
        if (hitMediaIdx >= 0) {
            onMediaButtonDown(hitMediaIdx, false);
        } else if (hitBarId != core::TopBarHitId::None || hitTrayIdx >= -1) {
            RectF hitRc{};
            if (findBarTargetRect(hitBarId, hitTrayIdx, hitRc)) {
                onBarChromeButtonDown(hitBarId, hitTrayIdx, hitRc);
            }
        }
        const auto prevPop = controller_.openPopup();
        const auto res = controller_.onMouseClick(lx, ly);
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        syncBarChromeState(false);
        const auto pop = controller_.openPopup();
        if (pop != prevPop) {
            lastBarClickTickMs_ = GetTickCount64();
            logPopupDiag(pop != core::TopBarPopupKind::None ? "open_bar_lclick" : "close_bar_lclick");
        }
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
        const auto prevPop = controller_.openPopup();
        const auto res = controller_.onRightMouseClick(lx, ly);
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        if (controller_.openPopup() != core::TopBarPopupKind::None) {
            // Refresh after executeAction (tryShowNativeContextMenu UIA probe can take 20-50ms).
            lastBarClickTickMs_ = GetTickCount64();
            if (controller_.openPopup() != prevPop) {
                logPopupDiag("open_bar_rclick");
            }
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
    case kMsgBarAnimTick:
        barAnimPacer_.acknowledgeAnimTick();
        onBarAnimTick(currentQpcMs());
        return 0;
    case kMsgBarDelayTick:
        barAnimPacer_.acknowledgeDelayTick();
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
        refreshReducedMotionPreference();
        const bool isWallpaper = (wp == SPI_SETDESKWALLPAPER);
        const bool isTheme = (lp != 0 && _wcsicmp(reinterpret_cast<LPCWSTR>(lp), L"ImmersiveColorSet") == 0);
        if (isWallpaper || isTheme) {
            sampleWallpaperLuminance(true, false, true);
            lastBarRenderKey_.clear();
            renderBar(false);
            if (controller_.openPopup() != core::TopBarPopupKind::None) {
                renderPopup(false);
            }
        }
        return 0;
    }
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        sampleWallpaperLuminance(true, false, true);
        lastBarRenderKey_.clear();
        renderBar(false);
        if (controller_.openPopup() != core::TopBarPopupKind::None) {
            renderPopup(false);
        }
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
            const ULONGLONG nowTick = GetTickCount64();
            const SHORT escState = GetAsyncKeyState(VK_ESCAPE);
            const SHORT lState = GetAsyncKeyState(VK_LBUTTON);
            const SHORT rState = GetAsyncKeyState(VK_RBUTTON);
            const bool escDown = (escState & 0x8000) != 0;
            const bool btnDown = ((lState | rState) & 0x8000) != 0;
            const bool fastClick = ((lState | rState) & 0x0001) != 0;

            bool cursorSafe = true;
            POINT cur{};
            if (GetCursorPos(&cur)) {
                const float lx = static_cast<float>(cur.x - monitorRect_.left);
                const float ly = static_cast<float>(cur.y - monitorRect_.top);
                const auto& b = controller_.popupLayout().bounds;
                const float barH = controller_.barHeightPx();
                const float tol = 4.0f * dpiScale_;
                auto hitsBarAt = [&](float testX) -> bool {
                    const float clampedY = std::clamp(ly, 1.0f, std::max(1.0f, barH - 1.0f));
                    return controller_.hitTestBar(testX, clampedY) != core::TopBarHitId::None ||
                           controller_.hitTestTrayIndex(testX, clampedY) >= -1;
                };
                const bool inBarItem = (lx >= 0.0f && lx < controller_.screenWidthPx() &&
                                        ly >= 0.0f && ly < barH + tol) &&
                    (hitsBarAt(lx) || hitsBarAt(lx - tol) || hitsBarAt(lx + tol));
                const bool inPop = lx >= b.left - 2.0f && lx < b.right + 2.0f &&
                                   ly >= b.top - 2.0f && ly < b.bottom + 2.0f;
                const bool inBridge = lx >= b.left - tol && lx <= b.right + tol &&
                                      ly >= 0.0f && ly <= b.top + 2.0f;
                cursorSafe = (inBarItem || inPop || inBridge);
            }

            bool needFlushMouse = false;
            const auto decision = evaluatePopupOutsideWatch(
                outsideWatch_,
                nowTick,
                lastBarClickTickMs_,
                lastPopupClickTickMs_,
                draggingVolumeSlider_ || draggingDisplaySlider_,
                escDown,
                btnDown,
                fastClick,
                cursorSafe,
                &needFlushMouse);
            if (needFlushMouse) {
                (void)GetAsyncKeyState(VK_LBUTTON);
                (void)GetAsyncKeyState(VK_RBUTTON);
            }
            if (decision != PopupOutsideWatchDecision::KeepOpen) {
                char buf[128]{};
                std::snprintf(buf, sizeof(buf), "esc=%04X l=%04X r=%04X safe=%d",
                    static_cast<unsigned>(static_cast<uint16_t>(escState)),
                    static_cast<unsigned>(static_cast<uint16_t>(lState)),
                    static_cast<unsigned>(static_cast<uint16_t>(rState)),
                    cursorSafe ? 1 : 0);
                logPopupDiag(
                    decision == PopupOutsideWatchDecision::DismissEscape
                        ? "close_outside_esc"
                        : "close_outside_click",
                    buf);
                controller_.closePopup();
                renderBar(false);
                renderPopup();
                syncWindowVisibilityAndZOrder();
                return 0;
            }
            return 0;
        }
        if (wp == kTimerTopBarPoll) {
            // This poll costs ~10ms on the shared UI thread (wallpaper sampling + metrics + bar redraw). While the
            // drawer, card strip or a window flight is animating, skip this round so motion keeps every frame.
            if (anim_activity::busyWithin(250)) {
                return 0;
            }
            POINT cur{};
            if (GetCursorPos(&cur)) {
                const float lx = static_cast<float>(cur.x - monitorRect_.left);
                const float ly = static_cast<float>(cur.y - monitorRect_.top);
                controller_.onCursorMove(lx, ly);
                syncMediaHoverTargets();
                syncBarChromeState(false);
            }
            bool themeFlipped = false;
            if (!testIsolateExternalActions_ && controller_.isBarVisible() &&
                (GetTickCount64() - lastWallpaperSampleTickMs_) >= 1200ULL) {
                themeFlipped = sampleWallpaperLuminance(true, true, false);
                if (themeFlipped) {
                    lastBarRenderKey_.clear();
                }
            }
            sampleSystemMetrics(controller_.openPopup() == core::TopBarPopupKind::ResourceMonitor);
            renderBar(!themeFlipped);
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
        syncMediaHoverTargets();
        syncPopupUiAnimTargets(false);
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
        syncMediaHoverTargets();
        syncPopupUiAnimTargets(false);
        renderPopup();
        return 0;
    case WM_LBUTTONUP: {
        bool anyRel = false;
        if (draggingVolumeSlider_ || draggingDisplaySlider_) {
            draggingVolumeSlider_ = false;
            draggingDisplaySlider_ = false;
            ReleaseCapture();
            syncPopupUiAnimTargets(false);
            anyRel = true;
        }
        if (mediaAnim_.pressedPopIdx >= 0) {
            releaseMediaButton(mediaAnim_.pressedPopIdx, true);
            anyRel = true;
        }
        if (popupUiAnim_.isRowHeld) {
            releasePopupRowButton();
            anyRel = true;
        }
        if (anyRel) renderPopup();
        return 0;
    }
    case WM_CAPTURECHANGED: {
        bool anyRel = (draggingVolumeSlider_ || draggingDisplaySlider_);
        draggingVolumeSlider_ = false;
        draggingDisplaySlider_ = false;
        if (anyRel) syncPopupUiAnimTargets(false);
        if (mediaAnim_.pressedPopIdx >= 0) {
            releaseMediaButton(mediaAnim_.pressedPopIdx, true);
            anyRel = true;
        }
        if (popupUiAnim_.isRowHeld) {
            releasePopupRowButton();
            anyRel = true;
        }
        if (anyRel) renderPopup();
        return 0;
    }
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
        const int preClickRow = controller_.hoveredPopupRow();
        const auto res = controller_.onMouseClick(lx, ly);
        const bool popupKindSwitched = (controller_.openPopup() != kind);
        const int popMediaIdx = mediaIdxFromAction(res.executedAction);
        if (popMediaIdx >= 0) {
            onMediaButtonDown(popMediaIdx, true);
        } else if (preClickRow >= 0 && !draggingVolumeSlider_ && !draggingDisplaySlider_ && !popupKindSwitched) {
            onPopupRowButtonDown(preClickRow, res.executedAction);
        }
        if (res.executedAction != core::TopBarActionId::None) {
            executeAction(res.executedAction, res.actionParam);
        }
        syncBarChromeState(false);
        syncPopupUiAnimTargets(popupKindSwitched);
        if (res.popupChanged) {
            lastPopupClickTickMs_ = GetTickCount64();
            logPopupDiag(controller_.openPopup() == core::TopBarPopupKind::None ? "close_popup_lclick" : "switch_popup_lclick");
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
                syncBarChromeState(false);
                syncPopupUiAnimTargets(false);
                renderBar(false);
                renderPopup();
                syncWindowVisibilityAndZOrder();
            }
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && controller_.onEscapeKey()) {
            logPopupDiag("close_wm_keydown_esc");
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
