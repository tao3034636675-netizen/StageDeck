#include "visual/SettingsWindow.h"

#include "common/Utf8.h"

#include <commctrl.h>
#include <commdlg.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace stagedeck::visual {
namespace {

constexpr wchar_t kSettingsWndClass[] = L"StageDeckSettingsWindow";
constexpr UINT_PTR kTimerSliderDebounce = 51;

enum ControlId : int {
    kIdTab = 3001,
    kIdBtnApply = 3002,
    kIdBtnClose = 3003,
    kIdChkStaging = 3010,
    kIdCmbStripSide = 3011,
    kIdCmbStripMode = 3012,
    kIdCmbMultiMon = 3013,
    kIdChkAutoStart = 3014,
    kIdChkAlignTop = 3020,
    kIdChkHoverTitle = 3021,
    kIdChkBlurBg = 3022,
    kIdChkHoverPreview = 3023,
    kIdCmbReduced = 3024,
    kIdChkClickDesktop = 3030,
    kIdChkOnlyList = 3031,
    kIdChkPauseMedia = 3032,
    kIdChkDisableSnap = 3033,
    kIdChkSmoothGap = 3034,
    kIdCmbDesktopIcons = 3035,
    kIdChkDesktopDrawer = 3041,
    kIdChkRightDock = 3042,
    kIdEdtToggleHk = 3036,
    kIdEdtRescueHk = 3037,
    kIdBtnExAdd = 3038,
    kIdBtnExPick = 3039,
    kIdBtnExDel = 3040,
    kIdCmbTopBarMode = 3050,
    kIdChkReserveWorkArea = 3051,
    kIdChkShowLunar = 3052,
    kIdChkShowHoliday = 3053,
    kIdChkLockOrder = 3054,
    kIdBtnTbToggle = 3055,
    kIdBtnTbUp = 3056,
    kIdBtnTbDown = 3057,
    kIdChkFullscreenImmersive = 3058,
    kIdBtnExportJson = 3060,
    kIdBtnImportJson = 3061,
    kIdBtnResetDefaults = 3062,
};

std::wstring iconDisplayName(const std::wstring& key) {
    if (key == L"media") return L"媒体控制 (⏮ ⏯ ⏭)";
    if (key == L"stage") return L"台前调度开关";
    if (key == L"ime") return L"输入法指示器 (中/英)";
    if (key == L"net") return L"实时网速 (↑/↓)";
    if (key == L"resource") return L"系统资源 (SSD/MEM/CPU)";
    if (key == L"bluetooth") return L"蓝牙设备与开关";
    if (key == L"wifi") return L"Wi-Fi 网络与信号";
    if (key == L"display") return L"显示器与亮度调节";
    if (key == L"power") return L"电池与电源状态";
    if (key == L"volume") return L"音量与音频输入输出";
    if (key == L"search") return L"系统搜索";
    if (key == L"control") return L"控制中心";
    if (key == L"clock") return L"时钟与农历日历";
    return key;
}

std::wstring readControlText(HWND h) {
    if (!h) return {};
    const int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len + 1), L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    return buf;
}

} // namespace

SettingsWindow::~SettingsWindow() {
    close();
}

void SettingsWindow::show(const config::AppSettings& current, SettingsCallbacks callbacks) {
    settings_ = current;
    settings_.clampAll();
    callbacks_ = std::move(callbacks);

    if (hwnd_ && IsWindow(hwnd_)) {
        populateFromSettings();
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd_);
        return;
    }

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &SettingsWindow::wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kSettingsWndClass;
    RegisterClassExW(&wc);

    const UINT sysDpi = GetDpiForSystem();
    dpiScale_ = std::max(1.0f, static_cast<float>(sysDpi) / 96.0f);
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int waW = std::max<int>(480, static_cast<int>(wa.right - wa.left));
    const int waH = std::max<int>(420, static_cast<int>(wa.bottom - wa.top));
    const int winW = std::min(static_cast<int>(std::lround(680.0f * dpiScale_)), std::max(480, waW - 16));
    const int winH = std::min(static_cast<int>(std::lround(600.0f * dpiScale_)), std::max(420, waH - 16));
    const int posX = std::max<int>(static_cast<int>(wa.left), static_cast<int>(wa.left) + (waW - winW) / 2);
    const int posY = std::max<int>(static_cast<int>(wa.top), static_cast<int>(wa.top) + (waH - winH) / 2);

    hwnd_ = CreateWindowExW(
        0,
        kSettingsWndClass,
        L"StageDeck 偏好设置",
        WS_OVERLAPPEDWINDOW & ~(WS_MAXIMIZEBOX | WS_THICKFRAME),
        posX, posY, winW, winH,
        nullptr, nullptr, hInst, this);
    if (!hwnd_) return;

    ShowWindow(hwnd_, SW_SHOWNORMAL);
    UpdateWindow(hwnd_);
}

void SettingsWindow::cleanupResources() {
    if (fontUi_) { DeleteObject(fontUi_); fontUi_ = nullptr; }
    if (fontBold_) { DeleteObject(fontBold_); fontBold_ = nullptr; }
    for (auto& v : tabCtrls_) v.clear();
}

void SettingsWindow::close() {
    if (hwnd_ && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    cleanupResources();
}

void SettingsWindow::syncExternalSettings(const config::AppSettings& current) {
    settings_ = current;
    settings_.clampAll();
    if (hwnd_ && IsWindow(hwnd_)) {
        populateFromSettings();
    }
}

LRESULT CALLBACK SettingsWindow::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        auto* self = reinterpret_cast<SettingsWindow*>(cs->lpCreateParams);
        if (self) self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void SettingsWindow::createControls() {
    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    const auto px = [this](float dip) -> int {
        return static_cast<int>(std::lround(dip * dpiScale_));
    };

    const int fH = -px(13.5f);
    fontUi_ = CreateFontW(fH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    fontBold_ = CreateFontW(fH, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    RECT cl{};
    GetClientRect(hwnd_, &cl);
    const int cw = cl.right - cl.left;
    const int ch = cl.bottom - cl.top;
    const int margin = px(14);
    const int footerH = px(44);

    tabCtrl_ = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        margin, margin, cw - margin * 2, ch - margin * 2 - footerH,
        hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdTab)), hInst, nullptr);
    SendMessageW(tabCtrl_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);

    const wchar_t* kTabs[5] = { L"通用与触发", L"外观与动效", L"窗口与快捷键", L"顶部菜单栏", L"配置导入与重置" };
    for (int i = 0; i < 5; ++i) {
        TCITEMW tie{};
        tie.mask = TCIF_TEXT;
        tie.pszText = const_cast<LPWSTR>(kTabs[i]);
        TabCtrl_InsertItem(tabCtrl_, i, &tie);
    }

    auto makeLbl = [&](int tab, int x, int y, int w, int h, const wchar_t* txt, bool bold = false) -> HWND {
        HWND c = CreateWindowExW(0, L"STATIC", txt, WS_CHILD | WS_CLIPSIBLINGS, x, y, w, h, hwnd_, nullptr, hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? fontBold_ : fontUi_), TRUE);
        tabCtrls_[tab].push_back(c);
        return c;
    };
    auto makeChk = [&](int tab, int id, int x, int y, int w, int h, const wchar_t* txt) -> HWND {
        HWND c = CreateWindowExW(0, L"BUTTON", txt, WS_CHILD | WS_CLIPSIBLINGS | BS_AUTOCHECKBOX | WS_TABSTOP,
            x, y, w, h, hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
        tabCtrls_[tab].push_back(c);
        return c;
    };
    auto makeCmb = [&](int tab, int id, int x, int y, int w, int h, const std::vector<const wchar_t*>& items) -> HWND {
        HWND c = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_CLIPSIBLINGS | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            x, y, w, h + px(140), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
        for (const wchar_t* it : items) SendMessageW(c, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it));
        tabCtrls_[tab].push_back(c);
        return c;
    };
    auto makeSliderRow = [&](int tab, int x, int y, const wchar_t* title, int minV, int maxV, HWND& outLbl) -> HWND {
        makeLbl(tab, x, y + px(4), px(185), px(22), title);
        HWND s = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_CLIPSIBLINGS | TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
            x + px(190), y, px(260), px(28), hwnd_, nullptr, hInst, nullptr);
        SendMessageW(s, TBM_SETRANGE, TRUE, MAKELONG(minV, maxV));
        tabCtrls_[tab].push_back(s);
        outLbl = makeLbl(tab, x + px(460), y + px(4), px(120), px(22), L"");
        return s;
    };

    const int cx0 = margin + px(18);
    const int cy0 = margin + px(42);
    const int stepY = px(36);

    // Tab 0: 通用与触发
    int y = cy0;
    chkStaging_ = makeChk(0, kIdChkStaging, cx0, y, px(360), px(24), L"启用 StageDeck 台前调度"); y += stepY;
    makeLbl(0, cx0, y + px(4), px(185), px(22), L"卡片列停靠边：");
    cmbStripSide_ = makeCmb(0, kIdCmbStripSide, cx0 + px(190), y, px(220), px(26), { L"左侧屏幕边缘", L"右侧屏幕边缘" }); y += stepY;
    makeLbl(0, cx0, y + px(4), px(185), px(22), L"卡片列显示模式：");
    cmbStripMode_ = makeCmb(0, kIdCmbStripMode, cx0 + px(190), y, px(220), px(26),
        { L"靠边悬停唤出 (AutoHide)", L"始终显示 (AlwaysVisible)", L"仅桌面空屏时显示", L"仅热键显隐 (不自动触发)" }); y += stepY;
    sldEdgeDelay_ = makeSliderRow(0, cx0, y, L"靠边唤出停留延时：", 0, 500, lblEdgeDelay_); y += stepY;
    sldLeaveHold_ = makeSliderRow(0, cx0, y, L"离开后倾斜保留延时：", 0, 2000, lblLeaveHold_); y += stepY;
    sldZoneW_ = makeSliderRow(0, cx0, y, L"列区交互宽度 (DIP)：", 160, 480, lblZoneW_); y += stepY;
    makeLbl(0, cx0, y + px(4), px(185), px(22), L"多显示器行为：");
    cmbMultiMon_ = makeCmb(0, kIdCmbMultiMon, cx0 + px(190), y, px(260), px(26),
        { L"仅主显示器启用调度", L"所有显示器分别独立调度" }); y += stepY;
    chkAutoStart_ = makeChk(0, kIdChkAutoStart, cx0, y, px(380), px(24), L"登录 Windows 时自动启动 StageDeck (Startup 快捷方式)");

    // Tab 1: 外观与动效
    y = cy0;
    const int s2 = px(32);
    sldCardH_ = makeSliderRow(1, cx0, y, L"卡片最大高度 (DIP)：", 80, 260, lblCardH_); y += s2;
    sldCardGap_ = makeSliderRow(1, cx0, y, L"卡片间距 (DIP)：", 16, 120, lblCardGap_); y += s2;
    sldMaxCards_ = makeSliderRow(1, cx0, y, L"单屏最多显示张数：", 1, 12, lblMaxCards_); y += s2;
    sldHoverScale_ = makeSliderRow(1, cx0, y, L"悬停放大倍数 (%)：", 100, 140, lblHoverScale_); y += s2;
    sldTiltAngle_ = makeSliderRow(1, cx0, y, L"离开后 3D 倾斜角度：", 0, 60, lblTiltAngle_); y += s2;
    sldPerspDist_ = makeSliderRow(1, cx0, y, L"3D 透视视距 (DIP)：", 600, 4000, lblPerspDist_); y += s2;
    sldSpeed_ = makeSliderRow(1, cx0, y, L"动画播放速度 (%)：", 25, 300, lblSpeed_); y += s2 + px(6);
    chkAlignTop_ = makeChk(1, kIdChkAlignTop, cx0, y, px(290), px(22), L"多窗口堆叠上层顶部对齐");
    chkHoverTitle_ = makeChk(1, kIdChkHoverTitle, cx0 + px(300), y, px(290), px(22), L"悬停卡片显示窗口标题气泡"); y += px(28);
    chkBlurBg_ = makeChk(1, kIdChkBlurBg, cx0, y, px(290), px(22), L"模糊未悬停的背景收纳卡片");
    chkHoverPreview_ = makeChk(1, kIdChkHoverPreview, cx0 + px(300), y, px(290), px(22), L"悬停时半透明预览卡片窗口"); y += px(32);
    makeLbl(1, cx0, y + px(4), px(185), px(22), L"减少动态效果模式：");
    cmbReducedMotion_ = makeCmb(1, kIdCmbReduced, cx0 + px(190), y, px(260), px(26),
        { L"跟随 Windows 系统设置", L"始终开启 (120 ms 温和淡入)", L"始终关闭 (完整 3D 飞行)" });

    // Tab 2: 窗口与快捷键
    y = cy0;
    const int s3 = px(28);
    chkClickDesktop_ = makeChk(2, kIdChkClickDesktop, cx0, y, px(310), px(22), L"点击桌面空白处收起当前舞台");
    chkOnlyList_ = makeChk(2, kIdChkOnlyList, cx0 + px(315), y, px(290), px(22), L"仅展示卡片列不隐藏后台窗口"); y += s3;
    chkPauseMedia_ = makeChk(2, kIdChkPauseMedia, cx0, y, px(310), px(22), L"后台媒体切出时暂停控制");
    chkDisableSnap_ = makeChk(2, kIdChkDisableSnap, cx0 + px(315), y, px(290), px(22), L"拖入列区时临时禁用系统贴靠"); y += s3;
    chkSmoothGap_ = makeChk(2, kIdChkSmoothGap, cx0, y, px(560), px(22), L"拖放至任意卡片间隙时平滑让位并原地建卡（关闭则总是插到顶部槽位 0）"); y += s3 + px(4);
    makeLbl(2, cx0, y + px(4), px(155), px(22), L"桌面图标显隐策略：");
    cmbDesktopIcons_ = makeCmb(2, kIdCmbDesktopIcons, cx0 + px(160), y, px(340), px(26),
        { L"始终隐藏", L"自动 (隐藏原生图标，无弹窗时底部弹出抽屉)", L"始终保持显示" }); y += px(30);
    chkDesktopDrawer_ = makeChk(2, kIdChkDesktopDrawer, cx0, y, px(520), px(22),
        L"调度且前台无弹窗时，从底部弹出苹果大圆角桌面文件窗"); y += px(26);
    chkRightDock_ = makeChk(2, kIdChkRightDock, cx0, y, px(560), px(22),
        L"右侧贴边常驻「微信 + 隔空传送」液态玻璃快捷坞（点击旁侧空白不覆盖）"); y += px(28);
    makeLbl(2, cx0, y + px(4), px(120), px(22), L"切换卡片列热键：");
    edtToggleHk_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
        cx0 + px(125), y, px(155), px(24), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdEdtToggleHk)), hInst, nullptr);
    SendMessageW(edtToggleHk_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
    tabCtrls_[2].push_back(edtToggleHk_);
    makeLbl(2, cx0 + px(295), y + px(4), px(105), px(22), L"全局救援热键：");
    edtRescueHk_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
        cx0 + px(405), y, px(155), px(24), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdEdtRescueHk)), hInst, nullptr);
    SendMessageW(edtRescueHk_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
    tabCtrls_[2].push_back(edtRescueHk_);
    y += px(28);
    lblHkWarn_ = makeLbl(2, cx0, y, px(560), px(20), L""); y += px(24);
    makeLbl(2, cx0, y, px(260), px(20), L"不纳管（排除）的进程列表 (.exe)：", true); y += px(22);
    lstExclude_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | LBS_NOTIFY | WS_VSCROLL | WS_TABSTOP,
        cx0, y, px(360), px(110), hwnd_, nullptr, hInst, nullptr);
    SendMessageW(lstExclude_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
    tabCtrls_[2].push_back(lstExclude_);
    edtExclude_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
        cx0 + px(375), y, px(205), px(24), hwnd_, nullptr, hInst, nullptr);
    SendMessageW(edtExclude_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
    tabCtrls_[2].push_back(edtExclude_);
    btnExAdd_ = CreateWindowExW(0, L"BUTTON", L"手动添加输入进程", WS_CHILD | WS_TABSTOP,
        cx0 + px(375), y + px(30), px(205), px(26), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnExAdd)), hInst, nullptr);
    btnExPick_ = CreateWindowExW(0, L"BUTTON", L"选择运行中的进程...", WS_CHILD | WS_TABSTOP,
        cx0 + px(375), y + px(60), px(205), px(26), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnExPick)), hInst, nullptr);
    btnExDel_ = CreateWindowExW(0, L"BUTTON", L"移除选中项", WS_CHILD | WS_TABSTOP,
        cx0 + px(375), y + px(90), px(205), px(26), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnExDel)), hInst, nullptr);
    for (HWND b : { btnExAdd_, btnExPick_, btnExDel_ }) {
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
        tabCtrls_[2].push_back(b);
    }

    // Tab 3: 顶部菜单栏
    y = cy0;
    makeLbl(3, cx0, y + px(4), px(185), px(22), L"顶部菜单栏显示模式：");
    cmbTopBarMode_ = makeCmb(3, kIdCmbTopBarMode, cx0 + px(190), y, px(230), px(26),
        { L"始终显示", L"自动隐藏 (鼠标靠顶唤出)", L"全屏时自动隐藏" }); y += stepY;
    chkReserveWorkArea_ = makeChk(3, kIdChkReserveWorkArea, cx0, y, px(540), px(22),
        L"始终显示时保留顶部 24 DIP 工作区（避免最大化窗口顶边被遮挡）"); y += px(26);
    chkFullscreenImmersive_ = makeChk(3, kIdChkFullscreenImmersive, cx0, y, px(440), px(22),
        L"窗口最大化时进入沉浸模式（自动隐藏顶部菜单栏）"); y += px(26);
    chkShowLunar_ = makeChk(3, kIdChkShowLunar, cx0, y, px(240), px(22), L"日历弹窗显示中国农历");
    chkShowHoliday_ = makeChk(3, kIdChkShowHoliday, cx0 + px(260), y, px(280), px(22), L"日历高亮显示节气与法定节日"); y += px(26);
    chkLockOrder_ = makeChk(3, kIdChkLockOrder, cx0, y, px(360), px(22), L"锁定菜单栏右侧图标顺序"); y += px(28);
    makeLbl(3, cx0, y, px(380), px(20), L"右侧功能图标显隐与排列顺序（无硬件不渲染）：", true); y += px(22);
    lstTopBarIcons_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | LBS_NOTIFY | WS_VSCROLL | WS_TABSTOP,
        cx0, y, px(380), px(175), hwnd_, nullptr, hInst, nullptr);
    SendMessageW(lstTopBarIcons_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
    tabCtrls_[3].push_back(lstTopBarIcons_);
    btnTbToggle_ = CreateWindowExW(0, L"BUTTON", L"切换显示 / 隐藏", WS_CHILD | WS_TABSTOP,
        cx0 + px(395), y, px(165), px(30), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnTbToggle)), hInst, nullptr);
    btnTbUp_ = CreateWindowExW(0, L"BUTTON", L"上移 (向左)", WS_CHILD | WS_TABSTOP,
        cx0 + px(395), y + px(38), px(165), px(30), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnTbUp)), hInst, nullptr);
    btnTbDown_ = CreateWindowExW(0, L"BUTTON", L"下移 (向右)", WS_CHILD | WS_TABSTOP,
        cx0 + px(395), y + px(76), px(165), px(30), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnTbDown)), hInst, nullptr);
    for (HWND b : { btnTbToggle_, btnTbUp_, btnTbDown_ }) {
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
        tabCtrls_[3].push_back(b);
    }

    // Tab 4: 配置导入导出与恢复默认
    y = cy0;
    makeLbl(4, cx0, y, px(560), px(40), L"所有设置以 UTF-8 JSON 格式保存在本地配置目录。您可以随时导出备份、从文件恢复或一键还原全部默认参数。");
    y += px(52);
    btnExportJson_ = CreateWindowExW(0, L"BUTTON", L"导出配置到 JSON 文件...", WS_CHILD | WS_TABSTOP,
        cx0, y, px(240), px(32), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnExportJson)), hInst, nullptr);
    btnImportJson_ = CreateWindowExW(0, L"BUTTON", L"从 JSON 文件导入并应用...", WS_CHILD | WS_TABSTOP,
        cx0, y + px(44), px(240), px(32), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnImportJson)), hInst, nullptr);
    btnResetDefaults_ = CreateWindowExW(0, L"BUTTON", L"恢复全部默认设置", WS_CHILD | WS_TABSTOP,
        cx0, y + px(88), px(240), px(32), hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnResetDefaults)), hInst, nullptr);
    for (HWND b : { btnExportJson_, btnImportJson_, btnResetDefaults_ }) {
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
        tabCtrls_[4].push_back(b);
    }
    lblBackupStatus_ = makeLbl(4, cx0, y + px(136), px(560), px(24), L"");

    // Footer buttons
    btnApply_ = CreateWindowExW(0, L"BUTTON", L"保存并应用", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
        cw - margin - px(220), ch - margin - px(32), px(110), px(30),
        hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnApply)), hInst, nullptr);
    btnClose_ = CreateWindowExW(0, L"BUTTON", L"关闭", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        cw - margin - px(100), ch - margin - px(32), px(100), px(30),
        hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kIdBtnClose)), hInst, nullptr);
    SendMessageW(btnApply_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);
    SendMessageW(btnClose_, WM_SETFONT, reinterpret_cast<WPARAM>(fontUi_), TRUE);

    // Ensure sibling controls stay above tabCtrl_ in child Z-order so the tab background never paints over them.
    for (int t = 0; t < 5; ++t) {
        for (HWND c : tabCtrls_[t]) {
            if (!c) continue;
            const LONG_PTR st = GetWindowLongPtrW(c, GWL_STYLE);
            if ((st & WS_CLIPSIBLINGS) == 0) {
                SetWindowLongPtrW(c, GWL_STYLE, st | WS_CLIPSIBLINGS);
            }
        }
    }
    if (tabCtrl_) {
        SetWindowPos(tabCtrl_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void SettingsWindow::switchTab(int tabIndex) {
    activeTab_ = std::clamp(tabIndex, 0, 4);
    for (int t = 0; t < 5; ++t) {
        const int cmd = (t == activeTab_) ? SW_SHOW : SW_HIDE;
        for (HWND c : tabCtrls_[t]) {
            if (c) ShowWindow(c, cmd);
        }
    }
    if (tabCtrl_) {
        SetWindowPos(tabCtrl_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, TRUE);
    }
}

void SettingsWindow::updateSliderReadouts() {
    auto setNum = [](HWND lbl, const wchar_t* fmt, auto val) {
        if (!lbl) return;
        wchar_t buf[64]{};
        std::swprintf(buf, std::size(buf), fmt, val);
        SetWindowTextW(lbl, buf);
    };
    setNum(lblEdgeDelay_, L"%d ms", static_cast<int>(SendMessageW(sldEdgeDelay_, TBM_GETPOS, 0, 0)));
    setNum(lblLeaveHold_, L"%d ms", static_cast<int>(SendMessageW(sldLeaveHold_, TBM_GETPOS, 0, 0)));
    setNum(lblZoneW_, L"%d DIP", static_cast<int>(SendMessageW(sldZoneW_, TBM_GETPOS, 0, 0)));
    setNum(lblCardH_, L"%d DIP", static_cast<int>(SendMessageW(sldCardH_, TBM_GETPOS, 0, 0)));
    setNum(lblCardGap_, L"%d DIP", static_cast<int>(SendMessageW(sldCardGap_, TBM_GETPOS, 0, 0)));
    setNum(lblMaxCards_, L"%d 张", static_cast<int>(SendMessageW(sldMaxCards_, TBM_GETPOS, 0, 0)));
    setNum(lblHoverScale_, L"%.2fx", static_cast<double>(SendMessageW(sldHoverScale_, TBM_GETPOS, 0, 0)) / 100.0);
    setNum(lblTiltAngle_, L"%d°", static_cast<int>(SendMessageW(sldTiltAngle_, TBM_GETPOS, 0, 0)));
    setNum(lblPerspDist_, L"%d DIP", static_cast<int>(SendMessageW(sldPerspDist_, TBM_GETPOS, 0, 0)));
    setNum(lblSpeed_, L"%.2fx", static_cast<double>(SendMessageW(sldSpeed_, TBM_GETPOS, 0, 0)) / 100.0);
}

void SettingsWindow::updateHotkeyConflictBanner() {
    if (!lblHkWarn_) return;
    const std::wstring a = readControlText(edtToggleHk_);
    const std::wstring b = readControlText(edtRescueHk_);
    unsigned int m1 = 0, v1 = 0, m2 = 0, v2 = 0;
    const bool okA = config::parseSettingsHotkey(a, m1, v1);
    const bool okB = config::parseSettingsHotkey(b, m2, v2);
    if (!okA || !okB) {
        SetWindowTextW(lblHkWarn_, L"提示：热键格式示例 Ctrl+Alt+Shift+S（必须含修饰键 + 字符键）");
    } else if (config::hotkeysConflict(a, b)) {
        SetWindowTextW(lblHkWarn_, L"⚠ 警告：切换热键与全局救援热键冲突，已自动屏蔽冲突注册！");
    } else {
        SetWindowTextW(lblHkWarn_, L"✓ 两组快捷键无冲突");
    }
}

void SettingsWindow::refreshExcludedList() {
    if (!lstExclude_) return;
    SendMessageW(lstExclude_, LB_RESETCONTENT, 0, 0);
    for (const auto& p : settings_.excludedProcesses) {
        SendMessageW(lstExclude_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(p.c_str()));
    }
}

void SettingsWindow::refreshTopBarList() {
    if (!lstTopBarIcons_) return;
    const int prevSel = static_cast<int>(SendMessageW(lstTopBarIcons_, LB_GETCURSEL, 0, 0));
    SendMessageW(lstTopBarIcons_, LB_RESETCONTENT, 0, 0);
    for (const auto& key : settings_.topBarIconOrder) {
        const bool vis = settings_.isTopBarIconVisible(key);
        const std::wstring row = (vis ? L"[显示]  " : L"[隐藏]  ") + iconDisplayName(key);
        SendMessageW(lstTopBarIcons_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
    }
    if (prevSel >= 0 && prevSel < static_cast<int>(settings_.topBarIconOrder.size())) {
        SendMessageW(lstTopBarIcons_, LB_SETCURSEL, static_cast<WPARAM>(prevSel), 0);
    }
}

void SettingsWindow::populateFromSettings() {
    populating_ = true;
    auto setChk = [](HWND h, bool on) {
        if (h) SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    };
    auto setCmb = [](HWND h, int idx) {
        if (h) SendMessageW(h, CB_SETCURSEL, static_cast<WPARAM>(idx), 0);
    };

    setChk(chkStaging_, settings_.enableStaging);
    setCmb(cmbStripSide_, static_cast<int>(settings_.stripSide));
    setCmb(cmbStripMode_, static_cast<int>(settings_.stripMode));
    SendMessageW(sldEdgeDelay_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.edgeTriggerDelayMs)));
    SendMessageW(sldLeaveHold_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.leaveHoldDelayMs)));
    SendMessageW(sldZoneW_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.stripZoneWidthDip)));
    setCmb(cmbMultiMon_, static_cast<int>(settings_.multiMonitorMode));
    setChk(chkAutoStart_, settings_.autoStart);

    SendMessageW(sldCardH_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.cardMaxHeightDip)));
    SendMessageW(sldCardGap_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.cardGapDip)));
    SendMessageW(sldMaxCards_, TBM_SETPOS, TRUE, static_cast<LPARAM>(settings_.maxVisibleCards));
    SendMessageW(sldHoverScale_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.hoverScale * 100.0f)));
    SendMessageW(sldTiltAngle_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.tiltAngleDeg)));
    SendMessageW(sldPerspDist_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.perspectiveDistanceDip)));
    SendMessageW(sldSpeed_, TBM_SETPOS, TRUE, static_cast<LPARAM>(std::lround(settings_.animationSpeed * 100.0f)));
    setChk(chkAlignTop_, settings_.upperLayersAlignTop);
    setChk(chkHoverTitle_, settings_.hoverShowTitle);
    setChk(chkBlurBg_, settings_.blurBackgroundCards);
    setChk(chkHoverPreview_, settings_.hoverFullscreenPreview);
    setCmb(cmbReducedMotion_, static_cast<int>(settings_.reducedMotionMode));

    setChk(chkClickDesktop_, settings_.clickDesktopToStow);
    setChk(chkOnlyList_, settings_.onlyShowListDoNotHide);
    setChk(chkPauseMedia_, settings_.autoPauseBackgroundMedia);
    setChk(chkDisableSnap_, settings_.disableSnapDuringDrag);
    setChk(chkSmoothGap_, settings_.smoothGapShiftAndInsertAtGap);
    setCmb(cmbDesktopIcons_, static_cast<int>(settings_.desktopIconsMode));
    setChk(chkDesktopDrawer_, settings_.desktopDrawerOnEmptyStage);
    setChk(chkRightDock_, settings_.rightQuickDockEnabled);
    SetWindowTextW(edtToggleHk_, settings_.toggleHotkey.c_str());
    SetWindowTextW(edtRescueHk_, settings_.rescueHotkey.c_str());
    refreshExcludedList();

    setCmb(cmbTopBarMode_, static_cast<int>(settings_.topBarMode));
    setChk(chkReserveWorkArea_, settings_.topBarReserveWorkArea);
    setChk(chkFullscreenImmersive_, settings_.topBarFullscreenImmersive);
    setChk(chkShowLunar_, settings_.topBarShowLunarCalendar);
    setChk(chkShowHoliday_, settings_.topBarShowHolidays);
    setChk(chkLockOrder_, settings_.lockTopBarIconOrder);
    if (btnTbUp_) EnableWindow(btnTbUp_, !settings_.lockTopBarIconOrder);
    if (btnTbDown_) EnableWindow(btnTbDown_, !settings_.lockTopBarIconOrder);
    refreshTopBarList();

    updateSliderReadouts();
    updateHotkeyConflictBanner();
    populating_ = false;
}

void SettingsWindow::readBackAndNotify(bool applyImmediate) {
    if (populating_) return;
    auto isChk = [](HWND h) { return h && SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; };
    auto getCmb = [](HWND h, int def = 0) {
        if (!h) return def;
        const int sel = static_cast<int>(SendMessageW(h, CB_GETCURSEL, 0, 0));
        return sel >= 0 ? sel : def;
    };

    settings_.enableStaging = isChk(chkStaging_);
    settings_.stripSide = static_cast<config::StripSide>(getCmb(cmbStripSide_));
    settings_.stripMode = static_cast<core::StripDisplayMode>(getCmb(cmbStripMode_));
    settings_.edgeTriggerDelayMs = static_cast<float>(SendMessageW(sldEdgeDelay_, TBM_GETPOS, 0, 0));
    settings_.leaveHoldDelayMs = static_cast<float>(SendMessageW(sldLeaveHold_, TBM_GETPOS, 0, 0));
    settings_.stripZoneWidthDip = static_cast<float>(SendMessageW(sldZoneW_, TBM_GETPOS, 0, 0));
    settings_.multiMonitorMode = static_cast<config::MultiMonitorMode>(getCmb(cmbMultiMon_));
    settings_.autoStart = isChk(chkAutoStart_);

    settings_.cardMaxHeightDip = static_cast<float>(SendMessageW(sldCardH_, TBM_GETPOS, 0, 0));
    settings_.cardGapDip = static_cast<float>(SendMessageW(sldCardGap_, TBM_GETPOS, 0, 0));
    settings_.maxVisibleCards = static_cast<int>(SendMessageW(sldMaxCards_, TBM_GETPOS, 0, 0));
    settings_.hoverScale = static_cast<float>(SendMessageW(sldHoverScale_, TBM_GETPOS, 0, 0)) / 100.0f;
    settings_.tiltAngleDeg = static_cast<float>(SendMessageW(sldTiltAngle_, TBM_GETPOS, 0, 0));
    settings_.perspectiveDistanceDip = static_cast<float>(SendMessageW(sldPerspDist_, TBM_GETPOS, 0, 0));
    settings_.animationSpeed = static_cast<float>(SendMessageW(sldSpeed_, TBM_GETPOS, 0, 0)) / 100.0f;
    settings_.upperLayersAlignTop = isChk(chkAlignTop_);
    settings_.hoverShowTitle = isChk(chkHoverTitle_);
    settings_.blurBackgroundCards = isChk(chkBlurBg_);
    settings_.hoverFullscreenPreview = isChk(chkHoverPreview_);
    settings_.reducedMotionMode = static_cast<config::ReducedMotionMode>(getCmb(cmbReducedMotion_));

    settings_.clickDesktopToStow = isChk(chkClickDesktop_);
    settings_.onlyShowListDoNotHide = isChk(chkOnlyList_);
    settings_.autoPauseBackgroundMedia = isChk(chkPauseMedia_);
    settings_.disableSnapDuringDrag = isChk(chkDisableSnap_);
    settings_.smoothGapShiftAndInsertAtGap = isChk(chkSmoothGap_);
    settings_.desktopIconsMode = static_cast<config::DesktopIconsMode>(getCmb(cmbDesktopIcons_, 1));
    settings_.desktopDrawerOnEmptyStage = isChk(chkDesktopDrawer_);
    settings_.rightQuickDockEnabled = isChk(chkRightDock_);

    const std::wstring th = readControlText(edtToggleHk_);
    const std::wstring rh = readControlText(edtRescueHk_);
    unsigned int m1 = 0, v1 = 0, m2 = 0, v2 = 0;
    const bool validTh = config::parseSettingsHotkey(th, m1, v1);
    const bool validRh = config::parseSettingsHotkey(rh, m2, v2);
    const std::wstring candToggle = validTh ? th : settings_.toggleHotkey;
    const std::wstring candRescue = validRh ? rh : settings_.rescueHotkey;
    if (!config::hotkeysConflict(candToggle, candRescue)) {
        settings_.toggleHotkey = candToggle;
        settings_.rescueHotkey = candRescue;
    }

    settings_.topBarMode = static_cast<core::TopBarDisplayMode>(getCmb(cmbTopBarMode_));
    settings_.topBarReserveWorkArea = isChk(chkReserveWorkArea_);
    settings_.topBarFullscreenImmersive = isChk(chkFullscreenImmersive_);
    settings_.topBarShowLunarCalendar = isChk(chkShowLunar_);
    settings_.topBarShowHolidays = isChk(chkShowHoliday_);
    settings_.lockTopBarIconOrder = isChk(chkLockOrder_);
    if (btnTbUp_) EnableWindow(btnTbUp_, !settings_.lockTopBarIconOrder);
    if (btnTbDown_) EnableWindow(btnTbDown_, !settings_.lockTopBarIconOrder);

    settings_.clampAll();
    updateSliderReadouts();
    updateHotkeyConflictBanner();
    if (applyImmediate && callbacks_.onApplySettings) {
        callbacks_.onApplySettings(settings_);
    }
}

LRESULT SettingsWindow::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        hwnd_ = hwnd;
        createControls();
        populateFromSettings();
        switchTab(0);
        return 0;

    case WM_NOTIFY: {
        auto* hdr = reinterpret_cast<NMHDR*>(lp);
        if (hdr && hdr->idFrom == kIdTab && hdr->code == TCN_SELCHANGE) {
            switchTab(TabCtrl_GetCurSel(tabCtrl_));
        }
        return 0;
    }

    case WM_HSCROLL: {
        updateSliderReadouts();
        const int scrollCode = LOWORD(wp);
        if (scrollCode == TB_THUMBTRACK) {
            sliderDirty_ = true;
            SetTimer(hwnd, kTimerSliderDebounce, 120, nullptr);
        } else {
            KillTimer(hwnd, kTimerSliderDebounce);
            sliderDirty_ = false;
            readBackAndNotify(true);
        }
        return 0;
    }

    case WM_TIMER:
        if (wp == kTimerSliderDebounce) {
            KillTimer(hwnd, kTimerSliderDebounce);
            if (sliderDirty_) {
                sliderDirty_ = false;
                readBackAndNotify(true);
            }
            return 0;
        }
        break;

    case WM_COMMAND: {
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);

        if (id == kIdBtnClose) {
            SendMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (id == kIdBtnApply) {
            readBackAndNotify(true);
            return 0;
        }
        if (id == kIdBtnResetDefaults) {
            settings_ = config::AppSettings::defaults();
            populateFromSettings();
            if (callbacks_.onApplySettings) callbacks_.onApplySettings(settings_);
            if (lblBackupStatus_) SetWindowTextW(lblBackupStatus_, L"已恢复全部默认设置并立即生效。");
            return 0;
        }
        if (id == kIdBtnExportJson || id == kIdBtnImportJson) {
            wchar_t fileBuf[MAX_PATH]{ L"StageDeckSettings.json" };
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = hwnd;
            ofn.lpstrFilter = L"JSON 配置文件 (*.json)\0*.json\0所有文件 (*.*)\0*.*\0";
            ofn.lpstrFile = fileBuf;
            ofn.nMaxFile = MAX_PATH;
            ofn.lpstrDefExt = L"json";
            if (id == kIdBtnExportJson) {
                ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetSaveFileNameW(&ofn)) {
                    std::string err;
                    const bool ok = config::saveSettingsToFile(fileBuf, settings_, &err);
                    if (lblBackupStatus_) {
                        SetWindowTextW(lblBackupStatus_, ok ? L"已成功导出 JSON 设置文件。" : L"导出失败，请检查目标路径权限。");
                    }
                }
            } else {
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetOpenFileNameW(&ofn)) {
                    std::string err;
                    config::AppSettings loaded;
                    if (config::loadSettingsFromFile(fileBuf, loaded, &err)) {
                        loaded.clampAll();
                        settings_ = loaded;
                        populateFromSettings();
                        if (callbacks_.onApplySettings) callbacks_.onApplySettings(settings_);
                        if (lblBackupStatus_) SetWindowTextW(lblBackupStatus_, L"已导入 JSON 配置并立即应用。");
                    } else if (lblBackupStatus_) {
                        SetWindowTextW(lblBackupStatus_, L"导入失败：JSON 格式无效。");
                    }
                }
            }
            return 0;
        }
        if (id == kIdBtnExAdd || id == kIdBtnExPick || id == kIdBtnExDel) {
            if (id == kIdBtnExAdd) {
                std::wstring p = readControlText(edtExclude_);
                while (!p.empty() && (p.front() == L' ' || p.front() == L'\t' || p.front() == L'"' || p.front() == L'\'')) {
                    p.erase(p.begin());
                }
                while (!p.empty() && (p.back() == L' ' || p.back() == L'\t' || p.back() == L'"' || p.back() == L'\'')) {
                    p.pop_back();
                }
                if (p.find(L'\\') != std::wstring::npos || p.find(L'/') != std::wstring::npos) {
                    p = std::filesystem::path(p).filename().wstring();
                }
                for (wchar_t& c : p) {
                    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
                }
                if (!p.empty() && std::find(settings_.excludedProcesses.begin(),
                        settings_.excludedProcesses.end(), p) == settings_.excludedProcesses.end()) {
                    settings_.excludedProcesses.push_back(p);
                    SetWindowTextW(edtExclude_, L"");
                    refreshExcludedList();
                    readBackAndNotify(true);
                }
            } else if (id == kIdBtnExPick) {
                if (callbacks_.queryRunningProcesses) {
                    const auto procs = callbacks_.queryRunningProcesses();
                    std::vector<std::wstring> candidates;
                    candidates.reserve(procs.size());
                    for (const auto& p : procs) {
                        if (p.empty()) continue;
                        if (std::find(settings_.excludedProcesses.begin(),
                                settings_.excludedProcesses.end(), p) != settings_.excludedProcesses.end()) {
                            continue;
                        }
                        if (std::find(candidates.begin(), candidates.end(), p) != candidates.end()) {
                            continue;
                        }
                        candidates.push_back(p);
                        if (candidates.size() >= 30) break;
                    }
                    if (!candidates.empty()) {
                        HMENU menu = CreatePopupMenu();
                        if (menu) {
                            for (size_t i = 0; i < candidates.size(); ++i) {
                                AppendMenuW(menu, MF_STRING, static_cast<UINT_PTR>(5100 + i), candidates[i].c_str());
                            }
                            RECT br{};
                            GetWindowRect(btnExPick_, &br);
                            const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
                                menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, br.left, br.bottom, hwnd, nullptr));
                            DestroyMenu(menu);
                            if (cmd >= 5100 && static_cast<size_t>(cmd - 5100) < candidates.size()) {
                                settings_.excludedProcesses.push_back(candidates[static_cast<size_t>(cmd - 5100)]);
                                refreshExcludedList();
                                readBackAndNotify(true);
                            }
                        }
                    }
                }
            } else {
                const int sel = static_cast<int>(SendMessageW(lstExclude_, LB_GETCURSEL, 0, 0));
                if (sel >= 0 && static_cast<size_t>(sel) < settings_.excludedProcesses.size()) {
                    settings_.excludedProcesses.erase(settings_.excludedProcesses.begin() + sel);
                    refreshExcludedList();
                    readBackAndNotify(true);
                }
            }
            return 0;
        }
        if (id == kIdBtnTbToggle || id == kIdBtnTbUp || id == kIdBtnTbDown) {
            const int sel = static_cast<int>(SendMessageW(lstTopBarIcons_, LB_GETCURSEL, 0, 0));
            if (sel >= 0 && static_cast<size_t>(sel) < settings_.topBarIconOrder.size()) {
                if (id == kIdBtnTbToggle) {
                    const std::wstring key = settings_.topBarIconOrder[static_cast<size_t>(sel)];
                    auto it = std::find(settings_.topBarHiddenIcons.begin(), settings_.topBarHiddenIcons.end(), key);
                    if (it != settings_.topBarHiddenIcons.end()) {
                        settings_.topBarHiddenIcons.erase(it);
                    } else {
                        settings_.topBarHiddenIcons.push_back(key);
                    }
                } else if (!settings_.lockTopBarIconOrder) {
                    if (id == kIdBtnTbUp && sel > 0) {
                        std::swap(settings_.topBarIconOrder[static_cast<size_t>(sel)],
                                  settings_.topBarIconOrder[static_cast<size_t>(sel - 1)]);
                        SendMessageW(lstTopBarIcons_, LB_SETCURSEL, static_cast<WPARAM>(sel - 1), 0);
                    } else if (id == kIdBtnTbDown && static_cast<size_t>(sel + 1) < settings_.topBarIconOrder.size()) {
                        std::swap(settings_.topBarIconOrder[static_cast<size_t>(sel)],
                                  settings_.topBarIconOrder[static_cast<size_t>(sel + 1)]);
                        SendMessageW(lstTopBarIcons_, LB_SETCURSEL, static_cast<WPARAM>(sel + 1), 0);
                    }
                }
                refreshTopBarList();
                readBackAndNotify(true);
            }
            return 0;
        }

        const HWND srcCtrl = reinterpret_cast<HWND>(lp);
        const bool isListBox = (srcCtrl != nullptr && (srcCtrl == lstExclude_ || srcCtrl == lstTopBarIcons_));
        if (!isListBox && (code == BN_CLICKED || code == CBN_SELCHANGE)) {
            readBackAndNotify(true);
        } else if (code == EN_CHANGE && (id == kIdEdtToggleHk || id == kIdEdtRescueHk)) {
            updateHotkeyConflictBanner();
        } else if (code == EN_KILLFOCUS && (id == kIdEdtToggleHk || id == kIdEdtRescueHk)) {
            readBackAndNotify(true);
        }
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        SetBkMode(hdc, TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
    }

    case WM_CLOSE: {
        KillTimer(hwnd, kTimerSliderDebounce);
        const std::wstring curTh = readControlText(edtToggleHk_);
        const std::wstring curRh = readControlText(edtRescueHk_);
        const bool hkEdited = (!curTh.empty() && curTh != settings_.toggleHotkey) ||
            (!curRh.empty() && curRh != settings_.rescueHotkey);
        if (sliderDirty_ || hkEdited) {
            sliderDirty_ = false;
            readBackAndNotify(true);
        }
        DestroyWindow(hwnd);
        return 0;
    }

    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        cleanupResources();
        break;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace stagedeck::visual
