#include "ui/menubar_window.h"

#include <ShlObj.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "app/logger.h"
#include "sys/app_launcher.h"
#include "ui/glass_confirm_dialog.h"

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kAbmNew = 0;
constexpr UINT kAbmRemove = 1;
constexpr UINT kAbmQueryPos = 2;
constexpr UINT kAbmSetPos = 3;
constexpr UINT kAbeTop = 1;
constexpr UINT kWmWifiAsyncDone = WM_APP + 202;
constexpr UINT kWmWeatherDone = WM_APP + 203;
constexpr UINT kWmCitySearchDone = WM_APP + 204;

D2D1_COLOR_F Rgba(uint8_t r, uint8_t g, uint8_t b, float a) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

std::wstring FormatMacClock(bool showSeconds) {
    std::time_t now = std::time(nullptr);
    std::tm tmLocal{};
    localtime_s(&tmLocal, &now);
    static const wchar_t* kWeekdays[] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
    wchar_t buf[64]{};
    if (showSeconds) {
        swprintf_s(buf, L"%d月%d日 %s %02d:%02d:%02d",
                   tmLocal.tm_mon + 1,
                   tmLocal.tm_mday,
                   kWeekdays[tmLocal.tm_wday % 7],
                   tmLocal.tm_hour,
                   tmLocal.tm_min,
                   tmLocal.tm_sec);
    } else {
        swprintf_s(buf, L"%d月%d日 %s %02d:%02d",
                   tmLocal.tm_mon + 1,
                   tmLocal.tm_mday,
                   kWeekdays[tmLocal.tm_wday % 7],
                   tmLocal.tm_hour,
                   tmLocal.tm_min);
    }
    return buf;
}

bool PointInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

void UpdateImeCandidatePosition(HWND hwnd, float caretDipX, float inputTopDip, float inputBottomDip, float scale) {
    if (!hwnd) return;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;
    const float safeScale = scale > 0.0f ? scale : 1.0f;
    const int pxX = static_cast<int>(std::round(caretDipX * safeScale));
    const int pxTop = static_cast<int>(std::round((inputTopDip + 6.0f) * safeScale));
    const int pxBot = static_cast<int>(std::round((inputBottomDip + 4.0f) * safeScale));

    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = POINT{pxX, pxTop};
    ImmSetCompositionWindow(himc, &cf);

    CANDIDATEFORM cand{};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_EXCLUDE;
    cand.ptCurrentPos = POINT{pxX, pxBot};
    cand.rcArea = RECT{pxX, pxTop, pxX + 2, pxBot};
    ImmSetCandidateWindow(himc, &cand);

    ImmReleaseContext(hwnd, himc);
}

void WriteAppBarBackup(HWND hwnd) {
    const std::filesystem::path fp(MenuBarWindow::AppBarBackupFilePath());
    std::error_code ec;
    std::filesystem::create_directories(fp.parent_path(), ec);
    nlohmann::json j = {{"hwnd", reinterpret_cast<uintptr_t>(hwnd)}};
    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        const std::string s = j.dump();
        out.write(s.data(), static_cast<std::streamsize>(s.size()));
    }
}

void RemoveAppBarBackup() {
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(MenuBarWindow::AppBarBackupFilePath()), ec);
}

} // namespace

std::wstring MenuBarWindow::AppBarBackupFilePath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock-native";
        CoTaskMemFree(appData);
    } else {
        dir = std::filesystem::temp_directory_path() / L"deskgrid-dock-native";
    }
    return (dir / L"menubar-appbar.json").wstring();
}

void MenuBarWindow::CleanupOrphanedAppBar() {
    const std::filesystem::path fp(AppBarBackupFilePath());
    if (!std::filesystem::exists(fp)) return;
    try {
        std::ifstream in(fp, std::ios::binary);
        nlohmann::json j;
        in >> j;
        const uintptr_t oldVal = j.value("hwnd", static_cast<uintptr_t>(0));
        if (oldVal) {
            APPBARDATA abd{};
            abd.cbSize = sizeof(abd);
            abd.hWnd = reinterpret_cast<HWND>(oldVal);
            abd.uEdge = kAbeTop;
            SHAppBarMessage(kAbmRemove, &abd);
        }
    } catch (...) {
    }
    RemoveAppBarBackup();
}

MenuBarWindow::MenuBarWindow(D2DContext& ctx)
    : ctx_(ctx) {}

MenuBarWindow::~MenuBarWindow() {
    Destroy();
}

LRESULT CALLBACK MenuBarWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MenuBarWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MenuBarWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MenuBarWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool MenuBarWindow::Initialize(
    HINSTANCE hInstance,
    bool isDark,
    bool registerAppBar,
    bool showWindow,
    MenuBarCallbacks callbacks) {
    Destroy();
    hInstance_ = hInstance;
    isDark_ = isDark;
    registerAppBar_ = registerAppBar;
    callbacks_ = std::move(callbacks);
    wmTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

    if (registerAppBar_) {
        CleanupOrphanedAppBar();
    }

    const int scrW = GetSystemMetrics(SM_CXSCREEN);
    HRESULT hr = surface_.Create(
        ctx_,
        hInstance_,
        L"DeskGridNativeV2_MenuBar",
        L"DeskGrid MenuBar Native",
        0,
        0,
        (std::max)(800, scrW),
        38,
        WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        &MenuBarWindow::WndProc,
        this);
    if (FAILED(hr)) {
        Logger::Instance().Error("MenuBarWindow surface Create failed");
        return false;
    }

    EnsureResources();
    UpdateWindowBounds();
    if (registerAppBar_) {
        RegisterTopAppBar();
    }

    RefreshSystemSnapshot(false);
    RenderFrame(showWindow);

    if (showWindow) {
        RevealPrepared();
    }
    return true;
}

void MenuBarWindow::RevealPrepared() {
    if (!surface_.Handle()) return;
    RenderFrame(true);
    surface_.Show(SW_SHOWNOACTIVATE);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetTimer(surface_.Handle(), kTimerPoll, 1500, nullptr);
    SetTimer(surface_.Handle(), kTimerFgWatch, 300, nullptr);
    if (options_.showSeconds) {
        SetTimer(surface_.Handle(), kTimerClockSec, 1000, nullptr);
    }
    weather_ = CalendarWeather::Instance().GetCachedWeather();
    if (weather_.locationMode != LocationMode::Unset) {
        CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, false);
    }
}

void MenuBarWindow::Destroy() {
    StopOutsideClickWatch();
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerPoll);
        KillTimer(surface_.Handle(), kTimerFgWatch);
        KillTimer(surface_.Handle(), kTimerClockSec);
        KillTimer(surface_.Handle(), kTimerMenuPos);
    }
    pendingMenuTries_ = 0;
    pendingMenuSettleTicks_ = 0;
    pendingPreExistingHwnds_.clear();
    UnregisterTopAppBar();
    ReleaseResources();
    trayItems_.clear();
    surface_.Destroy();
}

int MenuBarWindow::BarHeightPx() const {
    return static_cast<int>(std::round(kBarHeightDip * surface_.Scale()));
}

void MenuBarWindow::RegisterTopAppBar() {
    if (!surface_.Handle() || appBarRegistered_) return;
    const int scrW = GetSystemMetrics(SM_CXSCREEN);
    const int barH = BarHeightPx();

    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = surface_.Handle();
    abd.uCallbackMessage = WM_APP + 120;
    SHAppBarMessage(kAbmNew, &abd);

    abd.uEdge = kAbeTop;
    abd.rc = RECT{0, 0, scrW, barH};
    SHAppBarMessage(kAbmQueryPos, &abd);
    abd.rc.bottom = abd.rc.top + barH;
    SHAppBarMessage(kAbmSetPos, &abd);

    appBarRegistered_ = true;
    WriteAppBarBackup(surface_.Handle());
}

void MenuBarWindow::UnregisterTopAppBar() {
    if (!appBarRegistered_ || !surface_.Handle()) return;
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = surface_.Handle();
    SHAppBarMessage(kAbmRemove, &abd);
    appBarRegistered_ = false;
    RemoveAppBarBackup();
}

void MenuBarWindow::OnDisplayOrDpiChanged(bool reRegisterAppBar) {
    if (!surface_.Handle()) return;
    if (popup_ != MenuBarPopup::None) {
        ClosePopup();
    }
    UpdateWindowBounds();
    if (reRegisterAppBar && appBarRegistered_) {
        UnregisterTopAppBar();
        RegisterTopAppBar();
    }
    RefreshStateAndDraw(true);
}

void MenuBarWindow::UpdateWindowBounds() {
    if (!surface_.Handle()) return;
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));

    const int w = mi.rcMonitor.right - mi.rcMonitor.left;
    const float hDip = (popup_ == MenuBarPopup::None) ? kBarHeightDip : kExpandedHeightDip;
    const int h = static_cast<int>(std::round(hDip * scale));
    surface_.SetBounds(mi.rcMonitor.left, mi.rcMonitor.top, w, h);
}

void MenuBarWindow::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!rt || !dw) return;

    if (!brush_) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);

    auto makeFmt = [&](ComPtr<IDWriteTextFormat>& out, float size, DWRITE_FONT_WEIGHT w,
                       DWRITE_TEXT_ALIGNMENT ha = DWRITE_TEXT_ALIGNMENT_LEADING) {
        if (out) return;
        dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out);
        if (out) {
            out->SetTextAlignment(ha);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };

    makeFmt(fontBar_, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    makeFmt(fontBarBold_, 12.5f, DWRITE_FONT_WEIGHT_BOLD);
    makeFmt(fontTitle_, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    makeFmt(fontBody_, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    makeFmt(fontSub_, 10.5f, DWRITE_FONT_WEIGHT_NORMAL);
    makeFmt(fontBigPct_, 20.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
    makeFmt(fontClockHero_, 36.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontCalMonth_, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    makeFmt(fontCalDateSub_, 13.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontCalWeekday_, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontCalDayNum_, 14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontCalTag_, 9.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontWeatherCity_, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    makeFmt(fontWeatherTemp_, 38.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    makeFmt(fontWeatherCond_, 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
    makeFmt(fontWeatherMetricVal_, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontSmallCenter_, 10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontMicroCenter_, 8.2f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFmt(fontIme_, 10.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void MenuBarWindow::ReleaseResources() {
    brush_.Reset();
    fontBar_.Reset();
    fontBarBold_.Reset();
    fontTitle_.Reset();
    fontBody_.Reset();
    fontSub_.Reset();
    fontBigPct_.Reset();
    fontClockHero_.Reset();
    fontCalMonth_.Reset();
    fontCalDateSub_.Reset();
    fontCalWeekday_.Reset();
    fontCalDayNum_.Reset();
    fontCalTag_.Reset();
    fontWeatherCity_.Reset();
    fontWeatherTemp_.Reset();
    fontWeatherCond_.Reset();
    fontWeatherMetricVal_.Reset();
    fontSmallCenter_.Reset();
    fontMicroCenter_.Reset();
    fontIme_.Reset();
    notifIconCache_.clear();
    notifIconCacheRt_ = nullptr;
    notifScrollY_ = 0.0f;
    notifMaxScrollY_ = 0.0f;
}

void MenuBarWindow::SetDarkTheme(bool isDark, bool redraw) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (redraw && surface_.Handle()) {
        RenderFrame(!hiddenByFullscreen_);
    }
}

void MenuBarWindow::SetOptions(const MenuBarOptions& opts, bool redraw) {
    options_ = opts;
    if (!options_.hideOnFullscreen && hiddenByFullscreen_) {
        SetVisibleForFullscreen(false);
    }
    if ((popup_ == MenuBarPopup::Weather && !options_.showWeather) ||
        (popup_ == MenuBarPopup::Network && !options_.showNetwork) ||
        (popup_ == MenuBarPopup::Volume && !options_.showVolume) ||
        (popup_ == MenuBarPopup::Battery && !options_.showBattery)) {
        ClosePopup();
    }
    if (surface_.Handle()) {
        if (options_.showSeconds || popup_ == MenuBarPopup::Clock) {
            SetTimer(surface_.Handle(), kTimerClockSec, 1000, nullptr);
        } else {
            KillTimer(surface_.Handle(), kTimerClockSec);
        }
    }
    if (redraw && surface_.Handle()) {
        lastSig_.clear();
        RefreshStateAndDraw(true);
    }
}

void MenuBarWindow::SetVisibleForFullscreen(bool hiddenByFs) {
    const bool wantHide = hiddenByFs && options_.hideOnFullscreen;
    if (hiddenByFullscreen_ == wantHide) return;
    hiddenByFullscreen_ = wantHide;
    if (hiddenByFullscreen_) {
        ClosePopup();
        surface_.Hide();
    } else if (surface_.Handle()) {
        surface_.Show(SW_SHOWNOACTIVATE);
        SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        RefreshStateAndDraw(true);
    }
}

void MenuBarWindow::SampleExternalForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) {
        lastExternalFgHwnd_ = fg;
    }
}

void MenuBarWindow::UploadTrayBitmaps() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    if (!rt) return;
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    for (auto& tv : trayItems_) {
        tv.bitmap.Reset();
        if (!tv.entry.icon.HasVisiblePixels()) continue;
        rt->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(tv.entry.icon.width), static_cast<UINT32>(tv.entry.icon.height)),
            tv.entry.icon.bgra.data(),
            static_cast<UINT32>(tv.entry.icon.width * 4),
            &props,
            &tv.bitmap);
    }
}

void MenuBarWindow::RefreshSystemSnapshot(bool forceTray) {
    SampleExternalForeground();
    auto& ss = SystemStatus::Instance();
    volume_ = ss.GetVolumeState(false);
    battery_ = ss.GetBatteryState();
    network_ = ss.GetNetworkState(false);
    ime_ = ss.GetImeState(lastExternalFgHwnd_);
    activeAppName_ = ss.GetActiveAppName(lastExternalFgHwnd_, GetCurrentProcessId());
    clockText_ = FormatMacClock(options_.showSeconds);
    notifUnreadCount_ = NotificationCenter::Instance().TotalUnreadCount();
    notifDnd_ = NotificationCenter::Instance().IsDoNotDisturb();
    if (popup_ == MenuBarPopup::Notifications) {
        recentNotifs_ = NotificationCenter::Instance().RecentNotifications(30);
    }

    if (forceTray || popup_ == MenuBarPopup::Tray) {
        const auto raw = ss.ListTrayIcons(forceTray, true);
        const DWORD selfPid = GetCurrentProcessId();
        bool changed = forceTray || (raw.size() != trayItems_.size());
        if (!changed) {
            for (size_t i = 0; i < raw.size(); ++i) {
                const auto& cur = trayItems_[i];
                const auto& next = raw[i];
                if (cur.entry.id != next.id ||
                    cur.entry.label != next.label ||
                    cur.entry.icon.width != next.icon.width ||
                    cur.entry.icon.height != next.icon.height ||
                    cur.entry.icon.bgra.size() != next.icon.bgra.size() ||
                    (next.ownerPid != selfPid && next.icon.HasVisiblePixels() && !cur.bitmap)) {
                    changed = true;
                    break;
                }
            }
        }
        if (changed) {
            trayItems_.clear();
            trayItems_.reserve(raw.size());
            for (const auto& e : raw) {
                TrayVisual tv;
                tv.entry = e;
                trayItems_.push_back(std::move(tv));
            }
            UploadTrayBitmaps();
        }
    }
}

void MenuBarWindow::RefreshStateAndDraw(bool force) {
    RefreshSystemSnapshot(force && popup_ == MenuBarPopup::Tray);

    const std::string sig = std::to_string(volume_.volume) + ":" + (volume_.muted ? "1" : "0") + "|" +
                            std::to_string(battery_.percent) + ":" + (battery_.charging ? "1" : "0") + ":" +
                            battery_.powerPlan + "|" + network_.type + ":" + (network_.connected ? "1" : "0") + "|" +
                            (ime_.isChinese ? "C" : "E") + "|" +
                            std::to_string(static_cast<int>(std::hash<std::wstring>{}(activeAppName_))) + "|" +
                            std::to_string(static_cast<int>(std::hash<std::wstring>{}(clockText_))) + "|" +
                            std::to_string(trayItems_.size()) + "|" +
                            std::to_string(notifUnreadCount_) + "|" +
                            (notifDnd_ ? "Q1" : "Q0") + "|" +
                            (weather_.ok ? std::to_string(static_cast<int>(std::lround(weather_.tempC))) : "W0") + "|" +
                            (isDark_ ? "D" : "L");

    if (force || sig != lastSig_) {
        lastSig_ = sig;
        if (!hiddenByFullscreen_) {
            RenderFrame(true);
        }
    }
}

void MenuBarWindow::StepCalendarMonth(int delta) {
    if (calViewYear_ <= 0 || calViewMonth_ <= 0) {
        std::time_t now = std::time(nullptr);
        std::tm tmLocal{};
        localtime_s(&tmLocal, &now);
        calViewYear_ = tmLocal.tm_year + 1900;
        calViewMonth_ = tmLocal.tm_mon + 1;
    }
    calViewMonth_ += delta;
    while (calViewMonth_ > 12) {
        calViewMonth_ -= 12;
        ++calViewYear_;
    }
    while (calViewMonth_ < 1) {
        calViewMonth_ += 12;
        --calViewYear_;
    }
    calViewYear_ = std::clamp(calViewYear_, 2000, 2099);
}

void MenuBarWindow::OpenPopup(MenuBarPopup popup) {
    if (popup_ == popup) {
        ClosePopup();
        return;
    }
    popup_ = popup;
    hoveredPopupId_.clear();
    draggingVolume_ = false;
    popupOpenedAt_ = GetTickCount64();

    if (popup_ == MenuBarPopup::Tray) {
        RefreshSystemSnapshot(true);
    } else if (popup_ == MenuBarPopup::Notifications) {
        notifUnreadCount_ = NotificationCenter::Instance().TotalUnreadCount();
        notifDnd_ = NotificationCenter::Instance().IsDoNotDisturb();
        notifScrollY_ = 0.0f;
        notifMaxScrollY_ = 0.0f;
        recentNotifs_ = NotificationCenter::Instance().RecentNotifications(30);
        for (auto& rn : recentNotifs_) {
            if (rn.iconPbgra.empty()) {
                NotificationCenter::PreloadIconPixels(rn);
            }
        }
        notifIconCache_.clear();
    } else if (popup_ == MenuBarPopup::Volume || popup_ == MenuBarPopup::ControlCenter) {
        volume_ = SystemStatus::Instance().GetVolumeState(true);
        if (popup_ == MenuBarPopup::ControlCenter) {
            network_ = SystemStatus::Instance().GetNetworkState(true);
        }
    } else if (popup_ == MenuBarPopup::Battery) {
        battery_ = SystemStatus::Instance().GetBatteryState();
    } else if (popup_ == MenuBarPopup::Clock) {
        std::time_t now = std::time(nullptr);
        std::tm tmLocal{};
        localtime_s(&tmLocal, &now);
        calViewYear_ = tmLocal.tm_year + 1900;
        calViewMonth_ = tmLocal.tm_mon + 1;
        weather_ = CalendarWeather::Instance().GetCachedWeather();
        if (surface_.Handle()) {
            SetTimer(surface_.Handle(), kTimerClockSec, 1000, nullptr);
        }
    } else if (popup_ == MenuBarPopup::Weather) {
        weather_ = CalendarWeather::Instance().GetCachedWeather();
        if (surface_.Handle() && weather_.locationMode != LocationMode::Unset) {
            CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, false);
        }
    } else if (popup_ == MenuBarPopup::Network) {
        network_ = SystemStatus::Instance().GetNetworkState(true);
        wifiStatusText_.clear();
        if (network_.hasWifiHardware && network_.wifiRadioOn) {
            wifiNetworks_ = SystemStatus::Instance().ListWifiNetworks(true);
            wifiStatusText_ = L"正在扫描…";
            SetTimer(surface_.Handle(), kTimerWifiScan, 1200, nullptr);
        } else {
            wifiNetworks_.clear();
        }
    }

    UpdateWindowBounds();
    RenderFrame(true);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    StartOutsideClickWatch();
}

void MenuBarWindow::ClosePopup() {
    if (popup_ == MenuBarPopup::None) return;
    popup_ = MenuBarPopup::None;
    draggingVolume_ = false;
    hoveredPopupId_.clear();
    wifiStatusText_.clear();
    notifIconCache_.clear();
    notifIconCacheRt_ = nullptr;
    notifScrollY_ = 0.0f;
    notifMaxScrollY_ = 0.0f;
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerWifiScan);
        if (!options_.showSeconds) {
            KillTimer(surface_.Handle(), kTimerClockSec);
        }
        KillTimer(surface_.Handle(), kTimerMenuPos);
    }
    pendingMenuTries_ = 0;
    pendingMenuSettleTicks_ = 0;
    pendingPreExistingHwnds_.clear();
    StopOutsideClickWatch();
    UpdateWindowBounds();
    RenderFrame(!hiddenByFullscreen_);
}

void MenuBarWindow::StartOutsideClickWatch() {
    if (surface_.Handle()) {
        wasOutsideDown_ = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                          ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
        SetTimer(surface_.Handle(), kTimerOutside, 35, nullptr);
    }
}

void MenuBarWindow::StopOutsideClickWatch() {
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerOutside);
    }
}

void MenuBarWindow::OnOutsideClickTick() {
    if (popup_ == MenuBarPopup::None) {
        StopOutsideClickWatch();
        return;
    }
    if (draggingVolume_ || modalOpen_) return;

    const bool down = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                      ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
    const bool justPressed = down && !wasOutsideDown_;
    wasOutsideDown_ = down;

    if (!justPressed || (GetTickCount64() - popupOpenedAt_ < 120)) return;

    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    ScreenToClient(surface_.Handle(), &pt);
    const float dipX = static_cast<float>(pt.x) / surface_.Scale();
    const float dipY = static_cast<float>(pt.y) / surface_.Scale();

    if (dipY >= 0.0f && dipY <= kBarHeightDip) return;
    if (PointInRectF(lastPopupRect_, dipX, dipY)) return;

    ClosePopup();
}

void MenuBarWindow::OnPollTick() {
    if (hiddenByFullscreen_) return;
    if (surface_.Handle() && CalendarWeather::Instance().GetLocationMode() != LocationMode::Unset) {
        CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, false);
    }
    RefreshStateAndDraw(false);
}

void MenuBarWindow::BuildBarHitLayout(float winW) {
    barHits_.clear();
    // Left-anchored system power menu trigger (macOS-style top-left placement).
    barHits_.push_back({"power", D2D1::RectF(8.0f, 3.0f, 36.0f, kBarHeightDip - 3.0f)});
    float x = winW - 8.0f;

    auto pushRight = [&](const char* id, float width) {
        x -= width;
        barHits_.push_back({id, D2D1::RectF(x, 3.0f, x + width, kBarHeightDip - 3.0f)});
        x -= 2.0f;
    };

    pushRight("desktop", 28.0f);

    // Measure clock width accurately.
    float clockW = 112.0f;
    if (fontBar_ && ctx_.DWriteFactory() && !clockText_.empty()) {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(ctx_.DWriteFactory()->CreateTextLayout(
                clockText_.c_str(), static_cast<UINT32>(clockText_.size()),
                fontBar_.Get(), 260.0f, kBarHeightDip, &layout)) && layout) {
            DWRITE_TEXT_METRICS tm{};
            layout->GetMetrics(&tm);
            clockW = (std::max)(88.0f, tm.widthIncludingTrailingWhitespace + 14.0f);
        }
    }
    pushRight("clock", clockW);
    // Optional weather pill beside date/time (shows "天气" before consent, live temp after).
    if (options_.showWeather) {
        float labelW = 26.0f;
        std::wstring pillTxt = L"天气";
        if (weather_.ok) {
            wchar_t tBuf[16]{};
            swprintf_s(tBuf, L"%d°", static_cast<int>(std::lround(weather_.tempC)));
            pillTxt = tBuf;
        }
        if (fontBar_ && ctx_.DWriteFactory()) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(ctx_.DWriteFactory()->CreateTextLayout(
                    pillTxt.c_str(), static_cast<UINT32>(pillTxt.size()),
                    fontBar_.Get(), 100.0f, kBarHeightDip, &layout)) && layout) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                labelW = (std::max)(20.0f, tm.widthIncludingTrailingWhitespace);
            }
        }
        pushRight("weather", 22.0f + labelW + 8.0f);
    }
    pushRight("control", 28.0f);
    pushRight("notif", notifUnreadCount_ > 99 ? 46.0f : (notifUnreadCount_ > 9 ? 42.0f : (notifUnreadCount_ > 0 ? 39.0f : 28.0f)));
    if (options_.showVolume) {
        pushRight("volume", 28.0f);
    }
    if (options_.showBattery && battery_.hasBattery) {
        pushRight("battery", 62.0f);
    }
    if (options_.showNetwork) {
        pushRight("network", 28.0f);
    }
    if (options_.showIme) {
        pushRight("ime", 28.0f);
    }
    pushRight("tray", 26.0f);
}

D2D1_RECT_F MenuBarWindow::ComputePopupRect(float winW) const {
    float popW = 318.0f;
    float popH = 278.0f;
    float rightEdge = winW - 14.0f;

    switch (popup_) {
        case MenuBarPopup::Tray: {
            const int count = (std::max)(1, (std::min)(16, static_cast<int>(trayItems_.size())));
            const int cols = (std::min)(8, count);
            const int rows = (count + 7) / 8;
            const float cell = 34.0f;
            const float gap = 6.0f;
            const float pad = 10.0f;
            popW = (std::max)(168.0f, pad * 2.0f + static_cast<float>(cols) * cell + static_cast<float>(cols - 1) * gap);
            popH = 34.0f + static_cast<float>(rows) * cell + static_cast<float>(rows - 1) * gap + 12.0f;
            rightEdge = winW - 140.0f;
            break;
        }
        case MenuBarPopup::Network:
            if (!network_.hasWifiHardware) {
                popW = 268.0f;
                popH = 148.0f;
                rightEdge = winW - 120.0f;
            } else {
                popW = 304.0f;
                const float ethH = network_.ethernetConnected ? 44.0f : 0.0f;
                const float curWifiH = (network_.wifiRadioOn && network_.wifiConnected) ? 54.0f : 0.0f;
                int nearbyCount = 0;
                if (network_.wifiRadioOn) {
                    for (const auto& wn : wifiNetworks_) {
                        if (!wn.connected) ++nearbyCount;
                    }
                }
                const int visNearby = (std::min)(6, nearbyCount);
                const float listH = network_.wifiRadioOn
                    ? (28.0f + (visNearby > 0 ? static_cast<float>(visNearby) * 34.0f : 32.0f))
                    : 38.0f;
                popH = 44.0f + ethH + curWifiH + listH + 46.0f;
                rightEdge = winW - 120.0f;
            }
            break;
        case MenuBarPopup::Battery:
            popW = 276.0f;
            popH = 166.0f;
            rightEdge = winW - 96.0f;
            break;
        case MenuBarPopup::Volume:
            popW = 268.0f;
            popH = 136.0f;
            rightEdge = winW - 72.0f;
            break;
        case MenuBarPopup::ControlCenter:
            popW = 318.0f;
            popH = 290.0f;
            rightEdge = winW - 14.0f;
            break;
        case MenuBarPopup::Notifications: {
            popW = 352.0f;
            const float dndBannerH = notifDnd_ ? 28.0f : 0.0f;
            const size_t shown = (std::min)(recentNotifs_.size(), static_cast<size_t>(5));
            popH = (shown == 0 ? 176.0f : (50.0f + static_cast<float>(shown) * 70.0f + 10.0f)) + dndBannerH;
            rightEdge = winW - 150.0f;
            for (const auto& bh : barHits_) {
                if (bh.id == "notif") {
                    rightEdge = bh.rect.right + 120.0f;
                    break;
                }
            }
            break;
        }
        case MenuBarPopup::Clock:
            popW = 324.0f;
            popH = 394.0f;
            rightEdge = winW - 14.0f;
            break;
        case MenuBarPopup::Weather:
            if (weather_.locationMode == LocationMode::Unset && !weather_.ok) {
                popW = 286.0f;
                popH = 236.0f;
            } else {
                popW = 294.0f;
                popH = 392.0f;
            }
            rightEdge = winW - 96.0f;
            break;
        case MenuBarPopup::Power: {
            const float top = kBarHeightDip + 6.0f;
            return D2D1::RectF(10.0f, top, 10.0f + 216.0f, top + 200.0f);
        }
        default:
            return D2D1::RectF(0, 0, 0, 0);
    }

    float left = rightEdge - popW;
    left = std::clamp(left, 10.0f, (std::max)(10.0f, winW - popW - 10.0f));
    const float top = kBarHeightDip + 6.0f;
    return D2D1::RectF(left, top, left + popW, top + popH);
}

void MenuBarWindow::OnMouseMove(int px, int py) {
    if (!trackingLeave_ && surface_.Handle()) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = surface_.Handle();
        TrackMouseEvent(&tme);
        trackingLeave_ = true;
    }

    const float dipX = static_cast<float>(px) / surface_.Scale();
    const float dipY = static_cast<float>(py) / surface_.Scale();

    if (draggingVolume_) {
        UpdateVolumeFromSliderX(dipX);
        return;
    }

    std::string newBarHover;
    std::string newPopHover;
    if (dipY <= kBarHeightDip) {
        for (const auto& h : barHits_) {
            if (PointInRectF(h.rect, dipX, dipY)) {
                newBarHover = h.id;
                break;
            }
        }
    } else if (popup_ != MenuBarPopup::None) {
        for (const auto& h : popupHits_) {
            if (PointInRectF(h.rect, dipX, dipY)) {
                newPopHover = h.id;
                break;
            }
        }
    }

    if (newBarHover != hoveredBarId_ || newPopHover != hoveredPopupId_) {
        hoveredBarId_ = std::move(newBarHover);
        hoveredPopupId_ = std::move(newPopHover);
        RenderFrame(true);
    }
}

void MenuBarWindow::OnMouseLeave() {
    trackingLeave_ = false;
    if (!hoveredBarId_.empty() || !hoveredPopupId_.empty()) {
        hoveredBarId_.clear();
        hoveredPopupId_.clear();
        RenderFrame(true);
    }
}

void MenuBarWindow::UpdateVolumeFromSliderX(float dipX) {
    const float w = lastSliderRect_.right - lastSliderRect_.left;
    if (w <= 1.0f) return;
    const float ratio = std::clamp((dipX - lastSliderRect_.left) / w, 0.0f, 1.0f);
    const int pct = static_cast<int>(std::round(ratio * 100.0f));
    volume_ = SystemStatus::Instance().SetVolumeLevel(pct);
    RenderFrame(true);
}

void MenuBarWindow::OnLeftButtonDown(int px, int py) {
    const float dipX = static_cast<float>(px) / surface_.Scale();
    const float dipY = static_cast<float>(py) / surface_.Scale();
    if ((popup_ == MenuBarPopup::Volume || popup_ == MenuBarPopup::ControlCenter) &&
        PointInRectF(lastSliderRect_, dipX, dipY)) {
        draggingVolume_ = true;
        SetCapture(surface_.Handle());
        UpdateVolumeFromSliderX(dipX);
    }
}

void MenuBarWindow::OnLeftButtonUp(int px, int py) {
    if (draggingVolume_) {
        draggingVolume_ = false;
        ReleaseCapture();
        return;
    }

    const float dipX = static_cast<float>(px) / surface_.Scale();
    const float dipY = static_cast<float>(py) / surface_.Scale();

    if (dipY <= kBarHeightDip) {
        for (const auto& h : barHits_) {
            if (!PointInRectF(h.rect, dipX, dipY)) continue;
            if (h.id == "power") OpenPopup(MenuBarPopup::Power);
            else if (h.id == "tray") OpenPopup(MenuBarPopup::Tray);
            else if (h.id == "network") OpenPopup(MenuBarPopup::Network);
            else if (h.id == "battery") OpenPopup(MenuBarPopup::Battery);
            else if (h.id == "volume") OpenPopup(MenuBarPopup::Volume);
            else if (h.id == "notif") OpenPopup(MenuBarPopup::Notifications);
            else if (h.id == "control") OpenPopup(MenuBarPopup::ControlCenter);
            else if (h.id == "clock") OpenPopup(MenuBarPopup::Clock);
            else if (h.id == "weather") OpenPopup(MenuBarPopup::Weather);
            else if (h.id == "ime") {
                SystemStatus::Instance().ToggleIme(lastExternalFgHwnd_);
                ime_ = SystemStatus::Instance().GetImeState(lastExternalFgHwnd_);
                RenderFrame(true);
            } else if (h.id == "desktop") {
                SystemStatus::Instance().ToggleShowDesktop(GetCurrentProcessId());
                RenderFrame(true);
            }
            return;
        }
        return;
    }

    if (popup_ != MenuBarPopup::None) {
        for (const auto& h : popupHits_) {
            if (PointInRectF(h.rect, dipX, dipY)) {
                HandlePopupClick(h, false);
                return;
            }
        }
    }
}

void MenuBarWindow::OnRightButtonUp(int px, int py) {
    const float dipX = static_cast<float>(px) / surface_.Scale();
    const float dipY = static_cast<float>(py) / surface_.Scale();
    if (popup_ == MenuBarPopup::Tray) {
        for (const auto& h : popupHits_) {
            if (h.trayIndex >= 0 && PointInRectF(h.rect, dipX, dipY)) {
                HandlePopupClick(h, true);
                return;
            }
        }
        return;
    }

    if (popup_ == MenuBarPopup::Network) {
        auto& ss = SystemStatus::Instance();
        for (const auto& h : popupHits_) {
            if (!PointInRectF(h.rect, dipX, dipY)) continue;

            if ((h.id == "wifi-connected-card" || h.id == "wifi-disconnect") &&
                network_.wifiConnected && !network_.wifiSsid.empty()) {
                const std::wstring ssid = network_.wifiSsid;
                HMENU menu = CreatePopupMenu();
                if (!menu) return;
                AppendMenuW(menu, MF_STRING, 1, L"断开连接");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 2, L"忘记此网络");

                POINT screenPt{px, py};
                ClientToScreen(surface_.Handle(), &screenPt);
                modalOpen_ = true;
                SetForegroundWindow(surface_.Handle());
                const UINT cmd = TrackPopupMenuEx(
                    menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                    screenPt.x, screenPt.y, surface_.Handle(), nullptr);
                PostMessageW(surface_.Handle(), WM_NULL, 0, 0);
                DestroyMenu(menu);
                modalOpen_ = false;

                if (cmd == 1) {
                    ss.DisconnectWifi();
                    network_ = ss.GetNetworkState(true);
                    wifiNetworks_ = ss.ListWifiNetworks(false);
                    wifiStatusText_ = L"已断开连接";
                    RenderFrame(true);
                } else if (cmd == 2) {
                    const bool ok = ss.ForgetWifiNetwork(ssid);
                    network_ = ss.GetNetworkState(true);
                    wifiNetworks_ = ss.ListWifiNetworks(false);
                    wifiStatusText_ = ok ? (L"已忘记“" + ssid + L"”") : L"忘记网络失败";
                    RenderFrame(true);
                }
                return;
            }

            if (h.wifiIndex >= 0 && h.wifiIndex < static_cast<int>(wifiNetworks_.size())) {
                const WifiNetworkEntry wn = wifiNetworks_[static_cast<size_t>(h.wifiIndex)];
                if (!wn.hasProfile && !wn.connected) return;

                HMENU menu = CreatePopupMenu();
                if (!menu) return;
                if (!wn.connected) {
                    AppendMenuW(menu, MF_STRING, 1, L"连接");
                } else {
                    AppendMenuW(menu, MF_STRING, 2, L"断开连接");
                }
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 3, L"忘记此网络");

                POINT screenPt{px, py};
                ClientToScreen(surface_.Handle(), &screenPt);
                modalOpen_ = true;
                SetForegroundWindow(surface_.Handle());
                const UINT cmd = TrackPopupMenuEx(
                    menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                    screenPt.x, screenPt.y, surface_.Handle(), nullptr);
                PostMessageW(surface_.Handle(), WM_NULL, 0, 0);
                DestroyMenu(menu);
                modalOpen_ = false;

                if (cmd == 1) {
                    std::wstring err;
                    wifiStatusText_ = ss.ConnectWifiSavedOrOpen(wn, &err) ? L"正在连接…" : (err.empty() ? L"连接失败" : err);
                    RenderFrame(true);
                    SetTimer(surface_.Handle(), kTimerWifiScan, 1800, nullptr);
                } else if (cmd == 2) {
                    ss.DisconnectWifi();
                    network_ = ss.GetNetworkState(true);
                    wifiNetworks_ = ss.ListWifiNetworks(false);
                    wifiStatusText_ = L"已断开连接";
                    RenderFrame(true);
                } else if (cmd == 3) {
                    const bool ok = ss.ForgetWifiNetwork(wn.ssid, wn.profileName);
                    network_ = ss.GetNetworkState(true);
                    wifiNetworks_ = ss.ListWifiNetworks(false);
                    wifiStatusText_ = ok ? (L"已忘记“" + wn.ssid + L"”") : L"忘记网络失败";
                    RenderFrame(true);
                }
                return;
            }
        }
    }
}

void MenuBarWindow::HandlePopupClick(const PopupHitItem& hit, bool rightClick) {
    auto& ss = SystemStatus::Instance();
    if (hit.trayIndex >= 0 && hit.trayIndex < static_cast<int>(trayItems_.size())) {
        const TrayIconEntry entry = trayItems_[static_cast<size_t>(hit.trayIndex)].entry;
        if (rightClick) {
            // NEVER move the user's mouse cursor! Snapshot all currently visible top-level windows,
            // then detect any brand-new popup window (or #32768 menu) regardless of PID and nudge it
            // cleanly below the horizontal tray bar bottom edge.
            const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
            POINT tl{
                static_cast<LONG>(std::floor(lastPopupRect_.left * scale)),
                static_cast<LONG>(std::floor(lastPopupRect_.top * scale))
            };
            POINT br{
                static_cast<LONG>(std::ceil(lastPopupRect_.right * scale)),
                static_cast<LONG>(std::ceil(lastPopupRect_.bottom * scale))
            };
            ClientToScreen(surface_.Handle(), &tl);
            ClientToScreen(surface_.Handle(), &br);
            pendingTrayScreenRect_ = RECT{tl.x, tl.y, br.x, br.y};

            POINT curPt{};
            GetCursorPos(&curPt);
            pendingMenuMinY_ = (std::min)(
                static_cast<int>(GetSystemMetrics(SM_CYSCREEN) - 8),
                static_cast<int>(br.y + static_cast<LONG>(std::round(6.0f * scale))));
            POINT anchorPt{curPt.x, pendingMenuMinY_};

            // Self tray icon: invoke directly without kTimerMenuPos or double-posted WM_CONTEXTMENU.
            if (entry.ownerPid == GetCurrentProcessId()) {
                if (callbacks_.onSelfTrayContextMenu) {
                    callbacks_.onSelfTrayContextMenu(anchorPt);
                }
                return;
            }

            pendingPreExistingHwnds_.clear();
            EnumWindows([](HWND w, LPARAM lp) -> BOOL {
                if (IsWindowVisible(w)) {
                    reinterpret_cast<std::unordered_set<HWND>*>(lp)->insert(w);
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&pendingPreExistingHwnds_));

            popupOpenedAt_ = GetTickCount64();
            pendingMenuTries_ = 70; // 20ms * 70 = 1400ms watch (catches slow driver menus like NVIDIA)
            pendingMenuSettleTicks_ = 0;
            if (surface_.Handle()) {
                SetTimer(surface_.Handle(), kTimerMenuPos, 20, nullptr);
            }
            ss.ActivateTrayIcon(entry, true, &anchorPt);
        } else {
            ClosePopup();
            if (entry.ownerPid == GetCurrentProcessId()) {
                if (callbacks_.onOpenSettings) callbacks_.onOpenSettings();
                return;
            }
            ss.ActivateTrayIcon(entry, false);
        }
        return;
    }

    if (hit.wifiIndex >= 0 && hit.wifiIndex < static_cast<int>(wifiNetworks_.size())) {
        const WifiNetworkEntry target = wifiNetworks_[static_cast<size_t>(hit.wifiIndex)];
        if (target.connected) return;
        std::wstring err;
        if (target.hasProfile || !target.secured) {
            wifiStatusText_ = ss.ConnectWifiSavedOrOpen(target, &err) ? L"正在连接…" : (err.empty() ? L"连接失败" : err);
            RenderFrame(true);
            SetTimer(surface_.Handle(), kTimerWifiScan, 1800, nullptr);
        } else {
            const bool connected = PromptWifiPassword(target);
            network_ = ss.GetNetworkState(true);
            wifiNetworks_ = ss.ListWifiNetworks(false);
            wifiStatusText_ = connected ? L"" : L"";
            RenderFrame(true);
        }
        return;
    }

    if (hit.id == "notif-toggle-dnd") {
        notifDnd_ = !notifDnd_;
        NotificationCenter::Instance().SetDoNotDisturb(notifDnd_);
        if (callbacks_.onDndChanged) {
            callbacks_.onDndChanged(notifDnd_);
        }
        UpdateWindowBounds();
        RenderFrame(true);
        return;
    }
    if (hit.id == "notif-clear-all") {
        NotificationCenter::Instance().ClearAll();
        recentNotifs_.clear();
        notifUnreadCount_ = 0;
        notifScrollY_ = 0.0f;
        notifMaxScrollY_ = 0.0f;
        notifIconCache_.clear();
        UpdateWindowBounds();
        RenderFrame(true);
        return;
    }
    if (hit.id.rfind("notif-dismiss-", 0) == 0 && hit.notifId != 0) {
        NotificationCenter::Instance().DismissNotification(hit.notifId);
        recentNotifs_ = NotificationCenter::Instance().RecentNotifications(30);
        notifUnreadCount_ = NotificationCenter::Instance().TotalUnreadCount();
        notifIconCache_.erase(hit.notifId);
        UpdateWindowBounds();
        RenderFrame(true);
        return;
    }
    if (hit.id.rfind("notif-open-", 0) == 0 && hit.notifId != 0) {
        AppNotification chosen{};
        bool found = false;
        for (const auto& rn : recentNotifs_) {
            if (rn.id == hit.notifId) {
                chosen = rn;
                found = true;
                break;
            }
        }
        ClosePopup();
        if (found) {
            NotificationCenter::Instance().ActivateNotification(chosen);
        }
        return;
    }

    if (hit.id == "open-native-tray") {
        ClosePopup();
        ss.OpenNativeTrayOverflow();
    } else if (hit.id == "open-net-settings") {
        ClosePopup();
        ss.OpenMsSettings(network_.hasWifiHardware ? L"ms-settings:network-wifi" : L"ms-settings:network");
    } else if (hit.id == "wifi-toggle") {
        if (wifiOpBusy_) return;
        const bool nextOn = !network_.wifiRadioOn;
        wifiOpBusy_ = true;
        network_.wifiRadioOn = nextOn;
        if (!nextOn) {
            network_.wifiConnected = false;
            wifiNetworks_.clear();
            wifiStatusText_ = L"正在关闭…";
        } else {
            wifiStatusText_ = L"正在开启…";
        }
        RenderFrame(true);
        HWND hwnd = surface_.Handle();
        std::thread([hwnd, nextOn]() {
            const bool ok = SystemStatus::Instance().SetWifiRadioEnabled(nextOn);
            if (hwnd && IsWindow(hwnd)) {
                PostMessageW(hwnd, kWmWifiAsyncDone, nextOn ? 1 : 0, ok ? 1 : 0);
            }
        }).detach();
    } else if (hit.id == "wifi-rescan") {
        if (network_.wifiRadioOn) {
            wifiNetworks_ = ss.ListWifiNetworks(true);
            wifiStatusText_ = L"正在扫描…";
            SetTimer(surface_.Handle(), kTimerWifiScan, 1200, nullptr);
            RenderFrame(true);
        }
    } else if (hit.id == "wifi-disconnect") {
        network_.wifiConnected = false;
        wifiStatusText_ = L"已断开连接";
        RenderFrame(true);
        HWND hwnd = surface_.Handle();
        std::thread([hwnd]() {
            SystemStatus::Instance().DisconnectWifi();
            if (hwnd && IsWindow(hwnd)) {
                PostMessageW(hwnd, kWmWifiAsyncDone, 2, 1);
            }
        }).detach();
    } else if (hit.id == "cal-prev") {
        StepCalendarMonth(-1);
        RenderFrame(true);
    } else if (hit.id == "cal-next") {
        StepCalendarMonth(1);
        RenderFrame(true);
    } else if (hit.id == "cal-today") {
        std::time_t now = std::time(nullptr);
        std::tm tmLocal{};
        localtime_s(&tmLocal, &now);
        calViewYear_ = tmLocal.tm_year + 1900;
        calViewMonth_ = tmLocal.tm_mon + 1;
        RenderFrame(true);
    } else if (hit.id == "weather-consent-auto") {
        CalendarWeather::Instance().EnableAutoLocationWithConsent();
        weather_ = CalendarWeather::Instance().GetCachedWeather();
        weather_.loading = true;
        UpdateWindowBounds();
        RenderFrame(true);
        CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, true);
    } else if (hit.id == "weather-refresh") {
        if (CalendarWeather::Instance().GetLocationMode() != LocationMode::Unset) {
            weather_.loading = true;
            RenderFrame(true);
            CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, true);
        }
    } else if (hit.id == "weather-location") {
        if (PromptWeatherLocation()) {
            weather_ = CalendarWeather::Instance().GetCachedWeather();
            if (weather_.locationMode != LocationMode::Unset) {
                weather_.loading = true;
                UpdateWindowBounds();
                RenderFrame(true);
                CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, true);
            } else {
                UpdateWindowBounds();
                RenderFrame(true);
            }
        }
    } else if (hit.id == "open-power-settings") {
        ClosePopup();
        ss.OpenMsSettings(L"ms-settings:powersleep");
    } else if (hit.id == "open-sound-settings") {
        ClosePopup();
        ss.OpenMsSettings(L"ms-settings:sound");
    } else if (hit.id == "toggle-mute") {
        volume_ = ss.SetVolumeMuted(!volume_.muted);
        RenderFrame(true);
    } else if (hit.id == "plan-saver") {
        ss.SetPowerPlan("saver");
        battery_ = ss.GetBatteryState();
        RenderFrame(true);
    } else if (hit.id == "plan-balanced") {
        ss.SetPowerPlan("balanced");
        battery_ = ss.GetBatteryState();
        RenderFrame(true);
    } else if (hit.id == "plan-performance") {
        ss.SetPowerPlan("performance");
        battery_ = ss.GetBatteryState();
        RenderFrame(true);
    } else if (hit.id == "cc-network") {
        OpenPopup(MenuBarPopup::Network);
    } else if (hit.id == "cc-taskbar") {
        const bool curHidden = callbacks_.getTaskbarHidden ? callbacks_.getTaskbarHidden() : false;
        if (callbacks_.onHideTaskbarChanged) {
            callbacks_.onHideTaskbarChanged(!curHidden);
        }
        RenderFrame(true);
    } else if (hit.id == "cc-theme") {
        isDark_ = !isDark_;
        if (callbacks_.onThemeChanged) {
            callbacks_.onThemeChanged(isDark_);
        }
        RenderFrame(true);
    } else if (hit.id == "cc-desktop") {
        ClosePopup();
        ss.ToggleShowDesktop(GetCurrentProcessId());
    } else if (hit.id == "cc-settings") {
        ClosePopup();
        if (callbacks_.onOpenSettings) callbacks_.onOpenSettings();
    } else if (hit.id == "cc-reload") {
        ClosePopup();
        if (callbacks_.onReloadConfig) callbacks_.onReloadConfig();
    } else if (hit.id == "cc-quit") {
        ClosePopup();
        if (callbacks_.onQuit) callbacks_.onQuit();
    } else if (hit.id == "power-sleep") {
        ClosePopup();
        if (callbacks_.onSystemPowerAction) {
            callbacks_.onSystemPowerAction(SystemPowerAction::Sleep);
        } else {
            ss.ExecutePowerAction(SystemPowerAction::Sleep);
        }
    } else if (hit.id == "power-logoff" || hit.id == "power-restart" || hit.id == "power-shutdown") {
        SystemPowerAction action = SystemPowerAction::LogOff;
        GlassConfirmOptions opts;
        opts.title = L"确认注销？";
        opts.message = L"将关闭所有前后台运行中的程序并注销，请确保您的工作文档均已保存。";
        opts.confirmLabel = L"注销";
        opts.icon = GlassConfirmIcon::LogOff;
        opts.dangerConfirm = false;
        if (hit.id == "power-restart") {
            action = SystemPowerAction::Restart;
            opts.title = L"确认重启？";
            opts.message = L"将关闭所有前后台运行中的程序并重启，请确保您的工作文档均已保存。";
            opts.confirmLabel = L"重新启动";
            opts.icon = GlassConfirmIcon::Restart;
            opts.dangerConfirm = false;
        } else if (hit.id == "power-shutdown") {
            action = SystemPowerAction::ShutDown;
            opts.title = L"确认关机？";
            opts.message = L"将关闭所有前后台运行中的程序并关机，请确保您的工作文档均已保存。";
            opts.confirmLabel = L"关机";
            opts.icon = GlassConfirmIcon::PowerOff;
            opts.dangerConfirm = true;
        }
        ClosePopup();
        modalOpen_ = true;
        const bool confirmed = ShowGlassConfirmDialog(ctx_, hInstance_, isDark_, surface_.Dpi(), opts);
        modalOpen_ = false;
        if (confirmed) {
            if (callbacks_.onSystemPowerAction) {
                callbacks_.onSystemPowerAction(action);
            } else {
                ss.ExecutePowerAction(action);
            }
        }
    }
}

LRESULT MenuBarWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEMOVE:
            OnMouseMove(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_MOUSELEAVE:
            OnMouseLeave();
            return 0;
        case WM_LBUTTONDOWN:
            OnLeftButtonDown(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_LBUTTONUP:
            OnLeftButtonUp(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_RBUTTONUP:
            OnRightButtonUp(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_CAPTURECHANGED:
            draggingVolume_ = false;
            return 0;
        case kWmWifiAsyncDone: {
            wifiOpBusy_ = false;
            network_ = SystemStatus::Instance().GetNetworkState(true);
            if (popup_ == MenuBarPopup::Network) {
                if (wParam == 1) {
                    if (lParam == 1) {
                        wifiNetworks_ = SystemStatus::Instance().ListWifiNetworks(true);
                        wifiStatusText_ = L"正在扫描…";
                        SetTimer(hwnd, kTimerWifiScan, 900, nullptr);
                    } else {
                        wifiStatusText_ = L"请检查硬件开关";
                    }
                } else if (wParam == 0) {
                    wifiNetworks_.clear();
                    wifiStatusText_ = (lParam == 1) ? L"" : L"请检查硬件开关";
                } else if (wParam == 2) {
                    wifiNetworks_ = SystemStatus::Instance().ListWifiNetworks(false);
                }
                RenderFrame(true);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (popup_ == MenuBarPopup::Clock) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                if (delta != 0) {
                    StepCalendarMonth(delta > 0 ? -1 : 1);
                    RenderFrame(true);
                }
                return 0;
            }
            if (popup_ == MenuBarPopup::Notifications && notifMaxScrollY_ > 0.5f) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                if (delta != 0) {
                    const float step = (static_cast<float>(delta) / 120.0f) * 48.0f;
                    notifScrollY_ = std::clamp(notifScrollY_ - step, 0.0f, notifMaxScrollY_);
                    RenderFrame(true);
                }
                return 0;
            }
            break;
        }
        case kWmWeatherDone: {
            weather_ = CalendarWeather::Instance().GetCachedWeather();
            if (popup_ == MenuBarPopup::Weather) {
                UpdateWindowBounds();
            }
            if (!hiddenByFullscreen_) {
                RenderFrame(true);
            }
            if (callbacks_.onWeatherUpdated) {
                callbacks_.onWeatherUpdated();
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == kTimerPoll) OnPollTick();
            else if (wParam == kTimerOutside) OnOutsideClickTick();
            else if (wParam == kTimerFgWatch) {
                if (hiddenByFullscreen_ || popup_ != MenuBarPopup::None) return 0;
                const HWND prevFg = lastExternalFgHwnd_;
                SampleExternalForeground();
                if (lastExternalFgHwnd_ != prevFg) {
                    const std::wstring prevName = activeAppName_;
                    activeAppName_ = SystemStatus::Instance().GetActiveAppName(lastExternalFgHwnd_, GetCurrentProcessId());
                    if (activeAppName_ != prevName) {
                        RenderFrame(true);
                    }
                }
            }
            else if (wParam == kTimerMenuPos) {
                --pendingMenuTries_;
                if (pendingMenuTries_ <= 0 || popup_ != MenuBarPopup::Tray) {
                    pendingMenuTries_ = 0;
                    pendingMenuSettleTicks_ = 0;
                    pendingPreExistingHwnds_.clear();
                    KillTimer(hwnd, kTimerMenuPos);
                    return 0;
                }

                auto tryMovePopup = [&](HWND w) {
                    if (!IsWindowVisible(w) || w == surface_.Handle()) return;
                    wchar_t cls[96]{};
                    GetClassNameW(w, cls, static_cast<int>(std::size(cls)));
                    if (wcscmp(cls, L"DeskGridNativeV2_MenuBar") == 0 ||
                        wcscmp(cls, L"DeskGridNativeV2_DockWindow") == 0 ||
                        wcscmp(cls, L"Shell_TrayWnd") == 0 ||
                        wcscmp(cls, L"Progman") == 0 ||
                        wcscmp(cls, L"WorkerW") == 0 ||
                        wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
                        wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0) {
                        return;
                    }
                    const bool isWin32Menu = (wcscmp(cls, L"#32768") == 0);
                    const bool isShadow = (wcscmp(cls, L"SysShadow") == 0);
                    const bool isBrandNew = (pendingPreExistingHwnds_.find(w) == pendingPreExistingHwnds_.end());
                    if (!isWin32Menu && !isShadow && !isBrandNew) return;

                    RECT rc{};
                    if (!GetWindowRect(w, &rc)) return;
                    const int ww = rc.right - rc.left;
                    const int hh = rc.bottom - rc.top;
                    if (ww < 40 || ww > 640 || hh < 24 || hh > 840) return;

                    const bool overlapsTrayX = (rc.right > pendingTrayScreenRect_.left - 120 &&
                                                rc.left < pendingTrayScreenRect_.right + 120);
                    const bool coversTrayY = (rc.top >= -40 && rc.top < pendingMenuMinY_ &&
                                              rc.bottom > pendingTrayScreenRect_.top);
                    if (overlapsTrayX && coversTrayY) {
                        // Synchronous move first (modal #32768 loops can drop ASYNCWINDOWPOS).
                        SetWindowPos(w, nullptr, rc.left, pendingMenuMinY_, 0, 0,
                                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                        RECT after{};
                        if (GetWindowRect(w, &after) && after.top < pendingMenuMinY_) {
                            MoveWindow(w, rc.left, pendingMenuMinY_, ww, hh, TRUE);
                        }
                    } else if (isWin32Menu && rc.top > pendingMenuMinY_ + 220) {
                        // Win11 tray apps may spawn #32768 menus at the hidden bottom taskbar position.
                        HMONITOR hMon = MonitorFromPoint(
                            POINT{pendingTrayScreenRect_.left, pendingTrayScreenRect_.top},
                            MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi{};
                        mi.cbSize = sizeof(mi);
                        RECT monRc{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
                        if (GetMonitorInfoW(hMon, &mi)) {
                            monRc = mi.rcMonitor;
                        }
                        const int maxX = (std::max)(static_cast<int>(monRc.left) + 8,
                                                    static_cast<int>(monRc.right) - ww - 8);
                        const int targetX = std::clamp(
                            static_cast<int>(pendingTrayScreenRect_.left),
                            static_cast<int>(monRc.left) + 8,
                            maxX);
                        SetWindowPos(w, nullptr, targetX, pendingMenuMinY_, 0, 0,
                                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                        RECT after{};
                        if (GetWindowRect(w, &after) && after.top > pendingMenuMinY_ + 80) {
                            MoveWindow(w, targetX, pendingMenuMinY_, ww, hh, TRUE);
                        }
                    }
                };

                // 1. Explicitly check every Win32 #32768 menu and SysShadow window.
                HWND cur = nullptr;
                while ((cur = FindWindowExW(nullptr, cur, L"#32768", nullptr)) != nullptr) {
                    tryMovePopup(cur);
                }
                cur = nullptr;
                while ((cur = FindWindowExW(nullptr, cur, L"SysShadow", nullptr)) != nullptr) {
                    tryMovePopup(cur);
                }

                // 2. Also diff all visible top-level windows to catch custom Electron/Qt/NVIDIA popups.
                struct DiffMoveCtx {
                    std::function<void(HWND)> fn;
                } dctx{tryMovePopup};
                EnumWindows([](HWND w, LPARAM lp) -> BOOL {
                    reinterpret_cast<DiffMoveCtx*>(lp)->fn(w);
                    return TRUE;
                }, reinterpret_cast<LPARAM>(&dctx));
            }
            else if (wParam == kTimerClockSec) {
                if ((popup_ == MenuBarPopup::Clock || options_.showSeconds) && !hiddenByFullscreen_) {
                    clockText_ = FormatMacClock(options_.showSeconds);
                    RenderFrame(true);
                }
            }
            else if (wParam == kTimerWifiScan) {
                KillTimer(hwnd, kTimerWifiScan);
                if (popup_ == MenuBarPopup::Network) {
                    network_ = SystemStatus::Instance().GetNetworkState(true);
                    if (network_.hasWifiHardware && network_.wifiRadioOn) {
                        wifiNetworks_ = SystemStatus::Instance().ListWifiNetworks(false);
                    }
                    wifiStatusText_.clear();
                    RenderFrame(true);
                }
            }
            return 0;
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            OnDisplayOrDpiChanged(true);
            return 0;
        case WM_DESTROY:
            StopOutsideClickWatch();
            KillTimer(hwnd, kTimerPoll);
            KillTimer(hwnd, kTimerFgWatch);
            KillTimer(hwnd, kTimerWifiScan);
            KillTimer(hwnd, kTimerClockSec);
            KillTimer(hwnd, kTimerMenuPos);
            pendingMenuTries_ = 0;
            pendingMenuSettleTicks_ = 0;
            pendingPreExistingHwnds_.clear();
            UnregisterTopAppBar();
            return 0;
        default:
            if (wmTaskbarCreated_ != 0 && msg == wmTaskbarCreated_) {
                OnDisplayOrDpiChanged(true);
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ==================== High-Fidelity macOS SF-Style Drawing ====================

void MenuBarWindow::DrawGlassPanel(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, float radius) {
    // 8-layer silky macOS Liquid Glass ambient shadow.
    struct Sh { float ex; float ey; float oy; float a; };
    // Draw right-aligned 59% cleanly? Wait: reset alignment is done inside ControlCenter.
    // Smooth dark outer shadow clipped safely inside screen edge.
    const Sh layers[] = {
        {12, 12, 10, isDark_ ? 0.045f : 0.015f},
        {10, 10,  8, isDark_ ? 0.055f : 0.018f},
        { 8,  8,  6, isDark_ ? 0.065f : 0.022f},
        { 6,  6,  5, isDark_ ? 0.075f : 0.025f},
        { 4,  4,  3, isDark_ ? 0.085f : 0.028f},
        { 2,  2,  2, isDark_ ? 0.095f : 0.028f},
        { 1,  1,  1, isDark_ ? 0.100f : 0.025f},
        { 0.5f, 0.5f, 0.5f, isDark_ ? 0.08f : 0.020f},
    };
    for (const auto& s : layers) {
        brush_->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(rect.left - s.ex, rect.top + s.oy - s.ey * 0.35f,
                            rect.right + s.ex, rect.bottom + s.oy + s.ey * 0.65f),
                radius + s.ex * 0.45f,
                radius + s.ey * 0.45f),
            brush_.Get());
    }

    D2D1_GRADIENT_STOP stops[2] = {
        {0.0f, isDark_ ? Rgba(42, 46, 56, 0.90f) : Rgba(250, 252, 255, 0.92f)},
        {1.0f, isDark_ ? Rgba(26, 29, 38, 0.88f) : Rgba(236, 241, 249, 0.88f)},
    };
    ComPtr<ID2D1GradientStopCollection> sc;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &sc))) {
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom)),
                sc.Get(), &grad))) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), grad.Get());
        }
    }

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.92f));
    rt->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(rect.left + 1.0f, rect.top + 1.0f, rect.right - 1.0f, rect.bottom - 1.0f),
                          radius - 1.0f, radius - 1.0f),
        brush_.Get(), 1.0f);

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.10f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_.Get(), 0.9f);
}

void MenuBarWindow::DrawBentoCard(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, float radius, bool active) {
    if (active) {
        brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.24f : 0.13f));
    } else {
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.085f) : Rgba(255, 255, 255, 0.72f));
    }
    rt->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_.Get());

    brush_->SetColor(active
        ? Rgba(0, 122, 255, 0.35f)
        : (isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.06f)));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_.Get(), 0.8f);
}

void MenuBarWindow::DrawCircleBadge(ID2D1DCRenderTarget* rt, float cx, float cy, float r, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
}

void MenuBarWindow::DrawWifiGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color, bool connected, int bars) {
    const float by = cy + size * 0.32f;
    const D2D1_COLOR_F dim(color.r, color.g, color.b, 0.25f);
    brush_->SetColor(connected && bars >= 1 ? color : dim);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, by), size * 0.10f, size * 0.10f), brush_.Get());

    const float radii[] = {size * 0.30f, size * 0.50f, size * 0.70f};
    for (int i = 0; i < 3; ++i) {
        const float r = radii[i];
        const bool lit = connected && (i + 1 <= bars);
        brush_->SetColor(lit ? color : dim);
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink))) {
                const float ax = r * 0.72f;
                const float ay = r * 0.68f;
                sink->BeginFigure(D2D1::Point2F(cx - ax, by - ay), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + ax, by - ay),
                    D2D1::SizeF(r, r), 0.0f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE,
                    D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
            }
            rt->DrawGeometry(geo.Get(), brush_.Get(), 1.45f);
        }
    }
    if (!connected) {
        brush_->SetColor(color);
        rt->DrawLine(D2D1::Point2F(cx - size * 0.36f, cy - size * 0.36f),
                     D2D1::Point2F(cx + size * 0.36f, cy + size * 0.36f),
                     brush_.Get(), 1.4f);
    }
}

void MenuBarWindow::DrawLockGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    // Shackle arch
    ComPtr<ID2D1PathGeometry> shackle;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&shackle))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(shackle->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 2.6f, cy - 0.5f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx - 2.6f, cy - 3.0f));
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(cx + 2.6f, cy - 3.0f),
                D2D1::SizeF(2.6f, 2.6f), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                D2D1_ARC_SIZE_SMALL));
            sink->AddLine(D2D1::Point2F(cx + 2.6f, cy - 0.5f));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
        }
        rt->DrawGeometry(shackle.Get(), brush_.Get(), 1.15f);
    }
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(cx - 4.0f, cy - 0.8f, cx + 4.0f, cy + 4.6f), 1.4f, 1.4f),
        brush_.Get());
}

void MenuBarWindow::DrawToggleSwitch(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, bool on) {
    const float h = rect.bottom - rect.top;
    const float r = h * 0.5f;
    brush_->SetColor(on ? Rgba(0, 122, 255, 1.0f)
                        : (isDark_ ? Rgba(255, 255, 255, 0.22f) : Rgba(15, 23, 42, 0.16f)));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rect, r, r), brush_.Get());

    const float knobR = r - 2.0f;
    const float knobX = on ? (rect.right - r) : (rect.left + r);
    const float knobY = (rect.top + rect.bottom) * 0.5f;
    brush_->SetColor(Rgba(0, 0, 0, 0.16f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, knobY + 0.8f), knobR, knobR), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 1.0f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, knobY), knobR, knobR), brush_.Get());
}

void MenuBarWindow::DrawDeskGridLogoGlyph(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect) {
    const float w = rect.right - rect.left;
    const float sx = w / 48.0f;
    const float sy = (rect.bottom - rect.top) / 48.0f;
    auto R = [&](float x, float y, float rw, float rh, float rad) {
        return D2D1::RoundedRect(
            D2D1::RectF(rect.left + x * sx, rect.top + y * sy,
                        rect.left + (x + rw) * sx, rect.top + (y + rh) * sy),
            rad * sx, rad * sy);
    };

    D2D1_GRADIENT_STOP stops[3] = {
        {0.0f, Rgba(56, 189, 248, 1.0f)},
        {0.52f, Rgba(37, 99, 235, 1.0f)},
        {1.0f, Rgba(79, 70, 229, 1.0f)},
    };
    ComPtr<ID2D1GradientStopCollection> sc;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &sc))) {
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(rect.left, rect.top),
                    D2D1::Point2F(rect.right, rect.bottom)),
                sc.Get(), &grad))) {
            rt->FillRoundedRectangle(R(2.0f, 2.0f, 44.0f, 44.0f, 11.0f), grad.Get());
        }
    }
    brush_->SetColor(Rgba(255, 255, 255, 0.30f));
    rt->DrawRoundedRectangle(R(2.75f, 2.75f, 42.5f, 42.5f, 10.25f), brush_.Get(), (std::max)(0.8f, 1.0f * sx));
    brush_->SetColor(Rgba(255, 255, 255, 0.44f));
    rt->FillRoundedRectangle(R(13.0f, 11.0f, 22.0f, 5.0f, 2.5f), brush_.Get());
    brush_->SetColor(Rgba(255, 255, 255, 0.72f));
    rt->FillRoundedRectangle(R(10.5f, 16.5f, 27.0f, 5.5f, 2.75f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
    rt->FillRoundedRectangle(R(8.0f, 22.5f, 32.0f, 15.5f, 3.6f), brush_.Get());
    brush_->SetColor(Rgba(37, 99, 235, 0.85f));
    rt->FillRoundedRectangle(R(17.5f, 27.2f, 13.0f, 2.8f, 1.4f), brush_.Get());
}

void MenuBarWindow::DrawEyeGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color, bool slashed) {
    brush_->SetColor(color);
    ComPtr<ID2D1PathGeometry> eye;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&eye))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(eye->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 7.0f, cy), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx, cy - 5.2f), D2D1::Point2F(cx + 7.0f, cy)));
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx, cy + 5.2f), D2D1::Point2F(cx - 7.0f, cy)));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }
        rt->DrawGeometry(eye.Get(), brush_.Get(), 1.25f);
    }
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.1f, 2.1f), brush_.Get());
    if (slashed) {
        rt->DrawLine(D2D1::Point2F(cx - 5.8f, cy + 4.4f), D2D1::Point2F(cx + 5.8f, cy - 4.4f), brush_.Get(), 1.35f);
    }
}

namespace {

constexpr UINT kWmWifiConnectResult = WM_APP + 201;

struct WifiConnectResult {
    bool ok = false;
    std::wstring error;
};

struct WifiConnectBridge {
    std::mutex mu;
    HWND hwnd = nullptr;
    bool alive = true;
};

struct PasswordModalState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    WifiNetworkEntry net{};
    std::wstring ssid;
    std::wstring password;
    std::wstring errorText;
    bool isDark = false;
    bool showPlain = false;
    bool caretVisible = true;
    bool connecting = false;
    bool accepted = false;
    bool done = false;
    bool isPreview = false;
    std::string hoveredBtn;
    std::shared_ptr<WifiConnectBridge> bridge;

    D2D1_RECT_F inputRect{};
    D2D1_RECT_F eyeRect{};
    D2D1_RECT_F cancelRect{};
    D2D1_RECT_F joinRect{};
    float lastCaretDipX = 50.0f;

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontSub;
    ComPtr<IDWriteTextFormat> fontErr;
    ComPtr<IDWriteTextFormat> fontInput;
    ComPtr<IDWriteTextFormat> fontBtn;

    static constexpr float kWinW = 368.0f;
    static constexpr float kWinH = 270.0f;
    static constexpr float kCardPad = 18.0f;
    static constexpr UINT_PTR kCaretTimer = 501;

    void EnsureResources() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        if (!rt || !dw) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        auto makeFmt = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha) {
            if (out) return;
            dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(ha);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        makeFmt(fontTitle, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontSub, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontErr, 11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontInput, 14.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
        makeFmt(fontBtn, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void StartConnect() {
        if (connecting || password.empty() || isPreview) return;
        errorText.clear();
        connecting = true;
        Render(true);

        auto br = bridge;
        const WifiNetworkEntry target = net;
        const std::wstring pwd = password;
        std::thread([br, target, pwd]() {
            auto* res = new WifiConnectResult();
            res->ok = SystemStatus::Instance().ConnectWifiWithPassword(target, pwd, &res->error);
            HWND postHwnd = nullptr;
            {
                std::lock_guard<std::mutex> lock(br->mu);
                if (br->alive && br->hwnd) postHwnd = br->hwnd;
            }
            if (postHwnd && PostMessageW(postHwnd, kWmWifiConnectResult, 0, reinterpret_cast<LPARAM>(res))) {
                return;
            }
            delete res;
        }).detach();
    }

    void Render(bool updateWindow) {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt) return;
        EnsureResources();
        rt = surface.BeginDraw();
        if (!rt) return;

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const D2D1_RECT_F card = D2D1::RectF(kCardPad, kCardPad - 4.0f, kWinW - kCardPad, kWinH - kCardPad - 4.0f);
        const float radius = 20.0f;

        // 8-layer silky macOS floating shadow
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh layers[] = {
            {14, 14, 10, isDark ? 0.06f : 0.018f},
            {11, 11,  8, isDark ? 0.07f : 0.022f},
            { 9,  9,  7, isDark ? 0.08f : 0.026f},
            { 7,  7,  5, isDark ? 0.09f : 0.030f},
            { 5,  5,  4, isDark ? 0.10f : 0.032f},
            { 3,  3,  2, isDark ? 0.11f : 0.032f},
            { 1.5f, 1.5f, 1.5f, isDark ? 0.12f : 0.030f},
            { 0.5f, 0.5f, 0.5f, isDark ? 0.09f : 0.024f},
        };
        for (const auto& s : layers) {
            brush->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                                card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                    radius + s.ex * 0.45f, radius + s.ey * 0.45f),
                brush.Get());
        }

        // Liquid Glass gradient panel
        D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, isDark ? Rgba(46, 50, 62, 0.94f) : Rgba(252, 253, 255, 0.96f)},
            {1.0f, isDark ? Rgba(28, 31, 41, 0.92f) : Rgba(238, 243, 251, 0.94f)},
        };
        ComPtr<ID2D1GradientStopCollection> sc;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &sc))) {
            ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(card.left, card.top), D2D1::Point2F(card.left, card.bottom)),
                    sc.Get(), &grad))) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(card, radius, radius), grad.Get());
            }
        }
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.18f) : Rgba(255, 255, 255, 0.95f));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f),
                              radius - 1.0f, radius - 1.0f),
            brush.Get(), 1.0f);
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, radius, radius), brush.Get(), 0.9f);

        const D2D1_COLOR_F fg = isDark ? Rgba(248, 250, 252, 0.96f) : Rgba(17, 24, 39, 0.96f);
        const D2D1_COLOR_F muted = isDark ? Rgba(241, 245, 249, 0.62f) : Rgba(15, 23, 42, 0.56f);
        const D2D1_COLOR_F appleBlue = Rgba(0, 122, 255, 1.0f);
        const D2D1_COLOR_F appleRed = Rgba(255, 59, 48, 1.0f);
        const bool hasErr = !errorText.empty();
        const D2D1_COLOR_F focusCol = hasErr ? appleRed : appleBlue;

        // 1. Top circular #007AFF Wi-Fi badge
        const float cx = (card.left + card.right) * 0.5f;
        const float badgeY = card.top + 36.0f;
        brush->SetColor(appleBlue);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, badgeY), 22.0f, 22.0f), brush.Get());
        const float by = badgeY + 7.2f;
        brush->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, by), 2.1f, 2.1f), brush.Get());
        const float wr[] = {6.2f, 10.6f, 15.0f};
        for (float r : wr) {
            ComPtr<ID2D1PathGeometry> geo;
            if (SUCCEEDED(ctx->D2DFactory()->CreatePathGeometry(&geo))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(geo->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(cx - r * 0.72f, by - r * 0.68f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(
                        D2D1::Point2F(cx + r * 0.72f, by - r * 0.68f),
                        D2D1::SizeF(r, r), 0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                }
                rt->DrawGeometry(geo.Get(), brush.Get(), 2.1f);
            }
        }

        // 2. Title & subtitle
        const std::wstring title = L"加入“" + ssid + L"”";
        brush->SetColor(fg);
        rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), fontTitle.Get(),
                      D2D1::RectF(card.left + 16.0f, card.top + 64.0f, card.right - 16.0f, card.top + 90.0f),
                      brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        const wchar_t* sub = connecting ? L"正在验证密码并连接…" : L"此 Wi-Fi 网络需要密码";
        brush->SetColor(connecting ? appleBlue : muted);
        rt->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), fontSub.Get(),
                      D2D1::RectF(card.left + 16.0f, card.top + 88.0f, card.right - 16.0f, card.top + 108.0f),
                      brush.Get());

        // 3. Rounded password input with Apple-blue (or Apple-red error) focus ring
        inputRect = D2D1::RectF(card.left + 22.0f, card.top + 116.0f, card.right - 22.0f, card.top + 152.0f);
        eyeRect = D2D1::RectF(inputRect.right - 34.0f, inputRect.top + 2.0f, inputRect.right - 2.0f, inputRect.bottom - 2.0f);
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.09f) : Rgba(255, 255, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(inputRect, 10.0f, 10.0f), brush.Get());
        brush->SetColor(D2D1::ColorF(focusCol.r, focusCol.g, focusCol.b, hasErr ? 0.28f : 0.30f));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(inputRect.left - 1.5f, inputRect.top - 1.5f, inputRect.right + 1.5f, inputRect.bottom + 1.5f), 11.5f, 11.5f),
            brush.Get(), 3.0f);
        brush->SetColor(focusCol);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inputRect, 10.0f, 10.0f), brush.Get(), 1.5f);

        const D2D1_RECT_F textArea = D2D1::RectF(inputRect.left + 12.0f, inputRect.top, eyeRect.left - 2.0f, inputRect.bottom);
        std::wstring display;
        if (password.empty()) {
            display = L"密码";
            brush->SetColor(muted);
        } else if (showPlain) {
            display = password;
            brush->SetColor(fg);
        } else {
            display.assign(password.size(), L'\u2022');
            brush->SetColor(fg);
        }
        rt->DrawTextW(display.c_str(), static_cast<UINT32>(display.size()), fontInput.Get(), textArea, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        // Track caret position continuously so IME composition/candidate window follows it
        float caretX = textArea.left;
        if (!password.empty() && ctx->DWriteFactory()) {
            ComPtr<IDWriteTextLayout> lay;
            if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                    display.c_str(), static_cast<UINT32>(display.size()),
                    fontInput.Get(), 400.0f, 36.0f, &lay)) && lay) {
                DWRITE_TEXT_METRICS tm{};
                lay->GetMetrics(&tm);
                caretX = (std::min)(textArea.right - 2.0f, textArea.left + tm.widthIncludingTrailingWhitespace + 1.5f);
            }
        }
        lastCaretDipX = caretX;
        if (!isPreview) {
            UpdateImeCandidatePosition(surface.Handle(), lastCaretDipX, inputRect.top, inputRect.bottom, surface.Scale());
        }

        // Blinking caret
        if (caretVisible && !connecting) {
            brush->SetColor(focusCol);
            rt->DrawLine(D2D1::Point2F(caretX, inputRect.top + 9.0f), D2D1::Point2F(caretX, inputRect.bottom - 9.0f), brush.Get(), 1.6f);
        }

        // Eye toggle glyph
        const float ecx = (eyeRect.left + eyeRect.right) * 0.5f;
        const float ecy = (eyeRect.top + eyeRect.bottom) * 0.5f;
        if (hoveredBtn == "eye") {
            brush->SetColor(isDark ? Rgba(255, 255, 255, 0.12f) : Rgba(15, 23, 42, 0.08f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(eyeRect, 7.0f, 7.0f), brush.Get());
        }
        brush->SetColor(muted);
        ComPtr<ID2D1PathGeometry> eye;
        if (SUCCEEDED(ctx->D2DFactory()->CreatePathGeometry(&eye))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(eye->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(ecx - 6.8f, ecy), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(ecx, ecy - 5.0f), D2D1::Point2F(ecx + 6.8f, ecy)));
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(ecx, ecy + 5.0f), D2D1::Point2F(ecx - 6.8f, ecy)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
            }
            rt->DrawGeometry(eye.Get(), brush.Get(), 1.25f);
        }
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ecx, ecy), 2.0f, 2.0f), brush.Get());
        if (!showPlain) {
            rt->DrawLine(D2D1::Point2F(ecx - 5.5f, ecy + 4.2f), D2D1::Point2F(ecx + 5.5f, ecy - 4.2f), brush.Get(), 1.3f);
        }

        // Inline Apple-red error message right beneath input box
        if (hasErr) {
            brush->SetColor(appleRed);
            rt->DrawTextW(errorText.c_str(), static_cast<UINT32>(errorText.size()), fontErr.Get(),
                          D2D1::RectF(card.left + 16.0f, inputRect.bottom + 4.0f, card.right - 16.0f, inputRect.bottom + 24.0f),
                          brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // 4. Bottom dual capsule buttons: 取消 | 加入 / 正在连接…
        const float btnY = card.top + 184.0f;
        const float btnH = 34.0f;
        const float halfW = (card.right - card.left - 44.0f - 10.0f) * 0.5f;
        cancelRect = D2D1::RectF(card.left + 22.0f, btnY, card.left + 22.0f + halfW, btnY + btnH);
        joinRect = D2D1::RectF(cancelRect.right + 10.0f, btnY, card.right - 22.0f, btnY + btnH);

        brush->SetColor(hoveredBtn == "cancel"
            ? (isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f))
            : (isDark ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cancelRect, 10.0f, 10.0f), brush.Get());
        brush->SetColor(fg);
        rt->DrawTextW(L"取消", 2, fontBtn.Get(), cancelRect, brush.Get());

        const bool canJoin = !password.empty() && !connecting;
        if (canJoin) {
            brush->SetColor(hoveredBtn == "join" ? Rgba(0, 108, 232, 1.0f) : appleBlue);
        } else {
            brush->SetColor(isDark ? Rgba(0, 122, 255, 0.36f) : Rgba(0, 122, 255, 0.42f));
        }
        rt->FillRoundedRectangle(D2D1::RoundedRect(joinRect, 10.0f, 10.0f), brush.Get());
        const wchar_t* joinLabel = connecting ? L"正在连接…" : L"加入";
        brush->SetColor(D2D1::ColorF(1, 1, 1, canJoin ? 1.0f : 0.85f));
        rt->DrawTextW(joinLabel, static_cast<UINT32>(wcslen(joinLabel)), fontBtn.Get(), joinRect, brush.Get());

        surface.EndDrawAndPresent(updateWindow);
    }

    void PasteFromClipboard(HWND hwnd) {
        if (!OpenClipboard(hwnd)) return;
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(h));
            if (text) {
                for (const wchar_t* p = text; *p; ++p) {
                    if (*p >= 32 && password.size() < 128) password.push_back(*p);
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
    }
};

LRESULT CALLBACK PasswordModalWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<PasswordModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<PasswordModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st || st->isPreview) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_SETFOCUS:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
            UpdateImeCandidatePosition(hwnd, st->lastCaretDipX, st->inputRect.top, st->inputRect.bottom, scale);
            break;
        case kWmWifiConnectResult: {
            std::unique_ptr<WifiConnectResult> res(reinterpret_cast<WifiConnectResult*>(lParam));
            st->connecting = false;
            if (res && res->ok) {
                st->accepted = true;
                st->done = true;
            } else {
                st->errorText = (res && !res->error.empty()) ? res->error : L"密码不正确，请重试";
                st->caretVisible = true;
                st->Render(true);
                SetFocus(hwnd);
            }
            return 0;
        }
        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == 27) { // Esc always allowed
                st->accepted = false;
                st->done = true;
                return 0;
            }
            if (st->connecting) return 0;
            if (ch == L'\r' || ch == L'\n') {
                st->StartConnect();
                return 0;
            }
            if (ch == 8) { // Backspace
                if (!st->password.empty()) {
                    st->password.pop_back();
                    st->errorText.clear();
                    st->caretVisible = true;
                    st->Render(true);
                }
                return 0;
            }
            if (ch == 22) { // Ctrl+V
                st->PasteFromClipboard(hwnd);
                st->errorText.clear();
                st->caretVisible = true;
                st->Render(true);
                return 0;
            }
            if (ch >= 32 && st->password.size() < 128) {
                st->password.push_back(ch);
                st->errorText.clear();
                st->caretVisible = true;
                st->Render(true);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            std::string hov;
            if (PointInRectF(st->eyeRect, dx, dy)) hov = "eye";
            else if (PointInRectF(st->cancelRect, dx, dy)) hov = "cancel";
            else if (PointInRectF(st->joinRect, dx, dy)) hov = "join";
            if (hov != st->hoveredBtn) {
                st->hoveredBtn = hov;
                st->Render(true);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PointInRectF(st->eyeRect, dx, dy)) {
                st->showPlain = !st->showPlain;
                st->Render(true);
            } else if (PointInRectF(st->cancelRect, dx, dy)) {
                st->accepted = false;
                st->done = true;
            } else if (PointInRectF(st->joinRect, dx, dy)) {
                st->StartConnect();
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == PasswordModalState::kCaretTimer) {
                st->caretVisible = !st->caretVisible;
                st->Render(true);
            }
            return 0;
        case WM_CLOSE:
            st->accepted = false;
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool MenuBarWindow::PromptWifiPassword(const WifiNetworkEntry& net) {
    modalOpen_ = true;

    PasswordModalState st;
    st.ctx = &ctx_;
    st.net = net;
    st.ssid = net.ssid;
    st.isDark = isDark_;
    st.bridge = std::make_shared<WifiConnectBridge>();

    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int pxW = static_cast<int>(std::ceil(PasswordModalState::kWinW * scale));
    const int pxH = static_cast<int>(std::ceil(PasswordModalState::kWinH * scale));
    const int x = (GetSystemMetrics(SM_CXSCREEN) - pxW) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - pxH) / 2 - static_cast<int>(40 * scale);

    HRESULT hr = st.surface.Create(
        ctx_,
        hInstance_,
        L"DeskGridNativeV2_WifiPasswordGlass",
        L"加入 Wi-Fi 网络",
        x, y, pxW, pxH,
        WS_EX_TOPMOST,
        &PasswordModalWndProc,
        &st);
    if (FAILED(hr)) {
        modalOpen_ = false;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(st.bridge->mu);
        st.bridge->hwnd = st.surface.Handle();
    }
    st.surface.SetDpi(surface_.Dpi());
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), PasswordModalState::kCaretTimer, 530, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    {
        std::lock_guard<std::mutex> lock(st.bridge->mu);
        st.bridge->alive = false;
        st.bridge->hwnd = nullptr;
    }
    KillTimer(st.surface.Handle(), PasswordModalState::kCaretTimer);
    st.surface.Destroy();
    modalOpen_ = false;
    return st.accepted;
}

bool MenuBarWindow::RenderWifiDialogPreview(
    const std::wstring& ssid,
    bool forceDark,
    const std::wstring& pngPath,
    const std::wstring& errorText) {
    PasswordModalState st;
    st.ctx = &ctx_;
    st.ssid = ssid;
    st.password = L"12345678";
    st.errorText = errorText;
    st.isDark = forceDark;
    st.isPreview = true;
    st.showPlain = false;
    st.caretVisible = true;

    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int pxW = static_cast<int>(std::ceil(PasswordModalState::kWinW * scale));
    const int pxH = static_cast<int>(std::ceil(PasswordModalState::kWinH * scale));
    if (FAILED(st.surface.Create(
            ctx_, hInstance_,
            L"DeskGridNativeV2_WifiPasswordPreview",
            L"Preview",
            -32000, -32000, pxW, pxH,
            WS_EX_NOACTIVATE,
            &PasswordModalWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(surface_.Dpi());
    st.Render(false);
    const bool ok = SUCCEEDED(st.surface.SavePng(pngPath));
    st.surface.Destroy();
    return ok;
}

namespace {

struct CitySearchResult {
    std::vector<GeoLocationOption> items;
    std::wstring query;
};

struct CityModalBridge {
    std::mutex mu;
    HWND hwnd = nullptr;
    bool alive = true;
};

struct CityModalState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    bool caretVisible = true;
    bool searching = false;
    bool changed = false;
    bool done = false;
    std::wstring query;
    std::wstring statusText = L"输入城市名（如 上海、北京、Tokyo）回车搜索";
    std::vector<GeoLocationOption> results;
    std::string hoveredId;
    std::shared_ptr<CityModalBridge> bridge;

    D2D1_RECT_F inputRect{};
    D2D1_RECT_F searchBtnRect{};
    std::vector<D2D1_RECT_F> resultRects;
    D2D1_RECT_F autoBtnRect{};
    D2D1_RECT_F cancelBtnRect{};
    float lastCaretDipX = 28.0f;

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontBody;
    ComPtr<IDWriteTextFormat> fontSub;
    ComPtr<IDWriteTextFormat> fontBtn;

    static constexpr float kWinW = 392.0f;
    static constexpr float kWinH = 342.0f;
    static constexpr float kPad = 18.0f;
    static constexpr UINT_PTR kCaretTimer = 601;

    void EnsureResources() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        if (!rt || !dw) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        auto makeFmt = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha) {
            if (out) return;
            dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(ha);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        makeFmt(fontTitle, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontBody, 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
        makeFmt(fontSub, 11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
        makeFmt(fontBtn, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void StartSearch() {
        if (searching || query.empty()) return;
        searching = true;
        statusText = L"正在搜索城市…";
        results.clear();
        Render(true);

        auto br = bridge;
        const std::wstring q = query;
        std::thread([br, q]() {
            auto* res = new CitySearchResult();
            res->query = q;
            res->items = CalendarWeather::Instance().SearchCities(q);
            HWND postHwnd = nullptr;
            {
                std::lock_guard<std::mutex> lock(br->mu);
                if (br->alive && br->hwnd) postHwnd = br->hwnd;
            }
            if (postHwnd && PostMessageW(postHwnd, kWmCitySearchDone, 0, reinterpret_cast<LPARAM>(res))) {
                return;
            }
            delete res;
        }).detach();
    }

    void PasteFromClipboard(HWND hwnd) {
        if (!OpenClipboard(hwnd)) return;
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(h));
            if (text) {
                for (const wchar_t* p = text; *p; ++p) {
                    if (*p >= 32 && query.size() < 48) query.push_back(*p);
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
    }

    void Render(bool updateWindow) {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt) return;
        EnsureResources();
        rt = surface.BeginDraw();
        if (!rt) return;

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 4.0f, kWinW - kPad, kWinH - kPad - 4.0f);
        const float radius = 20.0f;

        // Soft 6-layer Liquid Glass shadow
        struct Sh { float ex; float oy; float a; };
        const Sh layers[] = {
            {12, 9, isDark ? 0.06f : 0.018f},
            {9,  7, isDark ? 0.07f : 0.022f},
            {6,  5, isDark ? 0.09f : 0.028f},
            {4,  3, isDark ? 0.10f : 0.030f},
            {2,  2, isDark ? 0.11f : 0.028f},
            {1,  1, isDark ? 0.09f : 0.024f},
        };
        for (const auto& s : layers) {
            brush->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ex * 0.35f,
                                card.right + s.ex, card.bottom + s.oy + s.ex * 0.65f),
                    radius + s.ex * 0.45f, radius + s.ex * 0.45f),
                brush.Get());
        }

        D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, isDark ? Rgba(46, 50, 62, 0.95f) : Rgba(252, 253, 255, 0.97f)},
            {1.0f, isDark ? Rgba(28, 31, 41, 0.93f) : Rgba(238, 243, 251, 0.95f)},
        };
        ComPtr<ID2D1GradientStopCollection> sc;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &sc))) {
            ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(card.left, card.top), D2D1::Point2F(card.left, card.bottom)),
                    sc.Get(), &grad))) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(card, radius, radius), grad.Get());
            }
        }
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, radius, radius), brush.Get(), 0.9f);

        const D2D1_COLOR_F fg = isDark ? Rgba(248, 250, 252, 0.96f) : Rgba(17, 24, 39, 0.96f);
        const D2D1_COLOR_F muted = isDark ? Rgba(241, 245, 249, 0.62f) : Rgba(15, 23, 42, 0.56f);
        const D2D1_COLOR_F appleBlue = Rgba(0, 122, 255, 1.0f);
        const D2D1_COLOR_F rowBg = isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(255, 255, 255, 0.78f);
        const D2D1_COLOR_F rowHov = Rgba(0, 122, 255, isDark ? 0.24f : 0.13f);

        brush->SetColor(fg);
        rt->DrawTextW(L"选择天气与日历地区", 10, fontTitle.Get(),
                      D2D1::RectF(card.left + 16.0f, card.top + 14.0f, card.right - 16.0f, card.top + 38.0f),
                      brush.Get());

        // Search input + Search button
        inputRect = D2D1::RectF(card.left + 18.0f, card.top + 48.0f, card.right - 84.0f, card.top + 82.0f);
        searchBtnRect = D2D1::RectF(inputRect.right + 8.0f, inputRect.top, card.right - 18.0f, inputRect.bottom);

        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.09f) : Rgba(255, 255, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(inputRect, 9.0f, 9.0f), brush.Get());
        brush->SetColor(appleBlue);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inputRect, 9.0f, 9.0f), brush.Get(), 1.3f);

        const D2D1_RECT_F textArea = D2D1::RectF(inputRect.left + 10.0f, inputRect.top, inputRect.right - 10.0f, inputRect.bottom);
        const std::wstring disp = query.empty() ? L"输入城市名（如 上海、北京、Tokyo）" : query;
        brush->SetColor(query.empty() ? muted : fg);
        rt->DrawTextW(disp.c_str(), static_cast<UINT32>(disp.size()), fontBody.Get(), textArea, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        float cx = textArea.left;
        if (!query.empty() && ctx->DWriteFactory()) {
            ComPtr<IDWriteTextLayout> lay;
            if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                    query.c_str(), static_cast<UINT32>(query.size()),
                    fontBody.Get(), 300.0f, 34.0f, &lay)) && lay) {
                DWRITE_TEXT_METRICS tm{};
                lay->GetMetrics(&tm);
                cx = (std::min)(textArea.right - 2.0f, textArea.left + tm.widthIncludingTrailingWhitespace + 1.5f);
            }
        }
        lastCaretDipX = cx;
        UpdateImeCandidatePosition(surface.Handle(), lastCaretDipX, inputRect.top, inputRect.bottom, surface.Scale());

        if (caretVisible) {
            brush->SetColor(appleBlue);
            rt->DrawLine(D2D1::Point2F(cx, inputRect.top + 8.0f), D2D1::Point2F(cx, inputRect.bottom - 8.0f), brush.Get(), 1.5f);
        }

        brush->SetColor(query.empty() || searching ? Rgba(0, 122, 255, 0.40f) : appleBlue);
        rt->FillRoundedRectangle(D2D1::RoundedRect(searchBtnRect, 9.0f, 9.0f), brush.Get());
        brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
        rt->DrawTextW(searching ? L"…" : L"搜索", searching ? 1 : 2, fontBtn.Get(), searchBtnRect, brush.Get());

        // Results list (up to 5 clickable rows)
        resultRects.clear();
        const float listTop = card.top + 92.0f;
        if (results.empty()) {
            brush->SetColor(muted);
            rt->DrawTextW(statusText.c_str(), static_cast<UINT32>(statusText.size()), fontSub.Get(),
                          D2D1::RectF(card.left + 22.0f, listTop + 20.0f, card.right - 22.0f, listTop + 50.0f),
                          brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            const int n = (std::min)(5, static_cast<int>(results.size()));
            for (int i = 0; i < n; ++i) {
                const auto& opt = results[static_cast<size_t>(i)];
                const float ry = listTop + static_cast<float>(i) * 34.0f;
                const D2D1_RECT_F rr = D2D1::RectF(card.left + 18.0f, ry, card.right - 18.0f, ry + 30.0f);
                resultRects.push_back(rr);
                const std::string hid = "res-" + std::to_string(i);
                brush->SetColor(hoveredId == hid ? rowHov : rowBg);
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 8.0f, 8.0f), brush.Get());

                std::wstring line = opt.name;
                if (!opt.admin.empty() && opt.admin != opt.name) {
                    line += L" · " + opt.admin;
                }
                if (!opt.countryCode.empty()) {
                    line += L" (" + AppLauncher::Utf8ToWide(opt.countryCode) + L")";
                }
                brush->SetColor(fg);
                rt->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), fontBody.Get(),
                              D2D1::RectF(rr.left + 10.0f, rr.top, rr.right - 10.0f, rr.bottom),
                              brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Bottom buttons: 自动定位 | 取消
        const float by = card.bottom - 48.0f;
        const float bh = 32.0f;
        const float halfW = (card.right - card.left - 36.0f - 10.0f) * 0.5f;
        autoBtnRect = D2D1::RectF(card.left + 18.0f, by, card.left + 18.0f + halfW, by + bh);
        cancelBtnRect = D2D1::RectF(autoBtnRect.right + 10.0f, by, card.right - 18.0f, by + bh);

        brush->SetColor(hoveredId == "auto" ? rowHov : rowBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(autoBtnRect, 9.0f, 9.0f), brush.Get());
        brush->SetColor(appleBlue);
        rt->DrawTextW(L"允许自动定位", 6, fontBtn.Get(), autoBtnRect, brush.Get());

        brush->SetColor(hoveredId == "cancel"
            ? (isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f))
            : rowBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(cancelBtnRect, 9.0f, 9.0f), brush.Get());
        brush->SetColor(fg);
        rt->DrawTextW(L"取消", 2, fontBtn.Get(), cancelBtnRect, brush.Get());

        surface.EndDrawAndPresent(updateWindow);
    }
};

LRESULT CALLBACK CityModalWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<CityModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<CityModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_SETFOCUS:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
            UpdateImeCandidatePosition(hwnd, st->lastCaretDipX, st->inputRect.top, st->inputRect.bottom, scale);
            break;
        case kWmCitySearchDone: {
            std::unique_ptr<CitySearchResult> res(reinterpret_cast<CitySearchResult*>(lParam));
            st->searching = false;
            if (res && !res->items.empty()) {
                st->results = std::move(res->items);
                st->statusText.clear();
            } else {
                st->results.clear();
                st->statusText = L"未找到匹配城市，请尝试中文名或英文名";
            }
            st->Render(true);
            return 0;
        }
        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == 27) { st->done = true; return 0; }
            if (ch == L'\r' || ch == L'\n') { st->StartSearch(); return 0; }
            if (ch == 8) {
                if (!st->query.empty()) {
                    st->query.pop_back();
                    st->caretVisible = true;
                    st->Render(true);
                }
                return 0;
            }
            if (ch == 22) {
                st->PasteFromClipboard(hwnd);
                st->caretVisible = true;
                st->Render(true);
                return 0;
            }
            if (ch >= 32 && st->query.size() < 48) {
                st->query.push_back(ch);
                st->caretVisible = true;
                st->Render(true);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            std::string hov;
            if (PointInRectF(st->autoBtnRect, dx, dy)) hov = "auto";
            else if (PointInRectF(st->cancelBtnRect, dx, dy)) hov = "cancel";
            else {
                for (size_t i = 0; i < st->resultRects.size(); ++i) {
                    if (PointInRectF(st->resultRects[i], dx, dy)) {
                        hov = "res-" + std::to_string(i);
                        break;
                    }
                }
            }
            if (hov != st->hoveredId) {
                st->hoveredId = hov;
                st->Render(true);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PointInRectF(st->searchBtnRect, dx, dy)) {
                st->StartSearch();
                return 0;
            }
            if (PointInRectF(st->autoBtnRect, dx, dy)) {
                CalendarWeather::Instance().EnableAutoLocationWithConsent();
                st->changed = true;
                st->done = true;
                return 0;
            }
            if (PointInRectF(st->cancelBtnRect, dx, dy)) {
                st->done = true;
                return 0;
            }
            for (size_t i = 0; i < st->resultRects.size() && i < st->results.size(); ++i) {
                if (PointInRectF(st->resultRects[i], dx, dy)) {
                    CalendarWeather::Instance().SetCustomLocation(st->results[i]);
                    st->changed = true;
                    st->done = true;
                    return 0;
                }
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == CityModalState::kCaretTimer) {
                st->caretVisible = !st->caretVisible;
                st->Render(true);
            }
            return 0;
        case WM_CLOSE:
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

void MenuBarWindow::OpenWeatherLocationPicker() {
    if (PromptWeatherLocation()) {
        weather_ = CalendarWeather::Instance().GetCachedWeather();
        if (weather_.locationMode != LocationMode::Unset) {
            weather_.loading = true;
            UpdateWindowBounds();
            RenderFrame(true);
            CalendarWeather::Instance().RefreshWeatherAsync(surface_.Handle(), kWmWeatherDone, true);
        } else {
            UpdateWindowBounds();
            RenderFrame(true);
        }
        if (callbacks_.onWeatherUpdated) {
            callbacks_.onWeatherUpdated();
        }
    }
}

bool MenuBarWindow::PromptWeatherLocation() {
    modalOpen_ = true;
    CityModalState st;
    st.ctx = &ctx_;
    st.isDark = isDark_;
    st.bridge = std::make_shared<CityModalBridge>();

    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int pxW = static_cast<int>(std::ceil(CityModalState::kWinW * scale));
    const int pxH = static_cast<int>(std::ceil(CityModalState::kWinH * scale));
    const int x = (GetSystemMetrics(SM_CXSCREEN) - pxW) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - pxH) / 2 - static_cast<int>(40 * scale);

    if (FAILED(st.surface.Create(
            ctx_, hInstance_,
            L"DeskGridNativeV2_CityPickerGlass",
            L"选择天气地区",
            x, y, pxW, pxH,
            WS_EX_TOPMOST,
            &CityModalWndProc,
            &st))) {
        modalOpen_ = false;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(st.bridge->mu);
        st.bridge->hwnd = st.surface.Handle();
    }
    st.surface.SetDpi(surface_.Dpi());
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), CityModalState::kCaretTimer, 530, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    {
        std::lock_guard<std::mutex> lock(st.bridge->mu);
        st.bridge->alive = false;
        st.bridge->hwnd = nullptr;
    }
    KillTimer(st.surface.Handle(), CityModalState::kCaretTimer);
    st.surface.Destroy();
    modalOpen_ = false;
    return st.changed;
}

void MenuBarWindow::DrawEthernetGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    const float hw = size * 0.44f;
    const float hh = size * 0.36f;
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh), 2.0f, 2.0f), brush_.Get(), 1.35f);
    rt->FillRectangle(D2D1::RectF(cx - 2.6f, cy - 1.2f, cx + 2.6f, cy + 2.5f), brush_.Get());
    rt->DrawLine(D2D1::Point2F(cx, cy + hh), D2D1::Point2F(cx, cy + hh + 2.2f), brush_.Get(), 1.3f);
}

void MenuBarWindow::DrawBatteryGlyph(
    ID2D1DCRenderTarget* rt, float x, float y, float w, float h, int pct, bool charging, D2D1_COLOR_F fg) {
    const D2D1_RECT_F outer = D2D1::RectF(x, y, x + w, y + h);
    brush_->SetColor(D2D1::ColorF(fg.r, fg.g, fg.b, 0.55f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(outer, 3.2f, 3.2f), brush_.Get(), 1.15f);

    // Positive terminal nub
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x + w + 1.2f, y + h * 0.30f, x + w + 3.0f, y + h * 0.70f), 1.0f, 1.0f),
        brush_.Get());

    const float pad = 2.0f;
    const float maxFillW = (std::max)(1.0f, w - pad * 2.0f);
    const float fillW = maxFillW * (static_cast<float>(std::clamp(pct, 0, 100)) / 100.0f);
    D2D1_COLOR_F fillCol = fg;
    if (charging) fillCol = Rgba(52, 199, 89, 1.0f);
    else if (pct <= 20) fillCol = Rgba(255, 59, 48, 1.0f);
    brush_->SetColor(fillCol);
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x + pad, y + pad, x + pad + fillW, y + h - pad), 1.6f, 1.6f),
        brush_.Get());

    if (charging) {
        const float cx = x + w * 0.5f;
        const float cy = y + h * 0.5f;
        ComPtr<ID2D1PathGeometry> bolt;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&bolt))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(bolt->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx + 1.2f, cy - 3.8f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx - 2.2f, cy + 0.4f));
                sink->AddLine(D2D1::Point2F(cx + 0.2f, cy + 0.4f));
                sink->AddLine(D2D1::Point2F(cx - 1.2f, cy + 3.8f));
                sink->AddLine(D2D1::Point2F(cx + 2.2f, cy - 0.4f));
                sink->AddLine(D2D1::Point2F(cx - 0.2f, cy - 0.4f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
            }
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
            rt->FillGeometry(bolt.Get(), brush_.Get());
        }
    }
}

void MenuBarWindow::DrawVolumeGlyph(
    ID2D1DCRenderTarget* rt, float cx, float cy, float size, int vol, bool muted, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    const float sx = size / 16.0f;
    ComPtr<ID2D1PathGeometry> cone;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&cone))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(cone->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 6.0f * sx, cy - 2.2f * sx), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(cx - 3.4f * sx, cy - 2.2f * sx));
            sink->AddLine(D2D1::Point2F(cx - 0.2f * sx, cy - 5.0f * sx));
            sink->AddLine(D2D1::Point2F(cx - 0.2f * sx, cy + 5.0f * sx));
            sink->AddLine(D2D1::Point2F(cx - 3.4f * sx, cy + 2.2f * sx));
            sink->AddLine(D2D1::Point2F(cx - 6.0f * sx, cy + 2.2f * sx));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }
        rt->FillGeometry(cone.Get(), brush_.Get());
    }

    if (muted || vol <= 0) {
        rt->DrawLine(D2D1::Point2F(cx + 2.0f * sx, cy - 2.6f * sx),
                     D2D1::Point2F(cx + 6.0f * sx, cy + 2.6f * sx), brush_.Get(), 1.35f);
        rt->DrawLine(D2D1::Point2F(cx + 6.0f * sx, cy - 2.6f * sx),
                     D2D1::Point2F(cx + 2.0f * sx, cy + 2.6f * sx), brush_.Get(), 1.35f);
        return;
    }

    auto drawArc = [&](float r) {
        ComPtr<ID2D1PathGeometry> arc;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&arc))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arc->Open(&sink))) {
                const float dx = r * 0.65f;
                const float dy = r * 0.72f;
                sink->BeginFigure(D2D1::Point2F(cx + 0.6f * sx + dx * 0.3f, cy - dy), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + 0.6f * sx + dx * 0.3f, cy + dy),
                    D2D1::SizeF(r, r), 0.0f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE,
                    D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
            }
            rt->DrawGeometry(arc.Get(), brush_.Get(), 1.25f);
        }
    };
    drawArc(3.2f * sx);
    if (vol >= 45) drawArc(5.6f * sx);
}

void MenuBarWindow::DrawControlCenterGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color) {
    // Iconic macOS Control Center double staggered mini toggle pills.
    brush_->SetColor(color);
    const D2D1_ROUNDED_RECT topPill = D2D1::RoundedRect(D2D1::RectF(cx - 6.5f, cy - 5.2f, cx + 6.5f, cy - 0.6f), 2.3f, 2.3f);
    rt->DrawRoundedRectangle(topPill, brush_.Get(), 1.15f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.1f, cy - 2.9f), 2.2f, 2.2f), brush_.Get());

    const D2D1_ROUNDED_RECT botPill = D2D1::RoundedRect(D2D1::RectF(cx - 6.5f, cy + 0.8f, cx + 6.5f, cy + 5.4f), 2.3f, 2.3f);
    rt->DrawRoundedRectangle(botPill, brush_.Get(), 1.15f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.1f, cy + 3.1f), 2.2f, 2.2f), brush_.Get());
}

void MenuBarWindow::DrawBellGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color) {
    const float s = size / 14.0f;
    ID2D1Factory* factory = ctx_.D2DFactory();
    brush_->SetColor(color);
    if (factory) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 5.2f * s, cy + 3.2f * s), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx - 4.0f * s, cy + 1.8f * s),
                    D2D1::Point2F(cx - 4.1f * s, cy - 1.4f * s),
                    D2D1::Point2F(cx - 3.6f * s, cy - 2.8f * s)));
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx - 2.8f * s, cy - 5.4f * s),
                    D2D1::Point2F(cx + 2.8f * s, cy - 5.4f * s),
                    D2D1::Point2F(cx + 3.6f * s, cy - 2.8f * s)));
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx + 4.1f * s, cy - 1.4f * s),
                    D2D1::Point2F(cx + 4.0f * s, cy + 1.8f * s),
                    D2D1::Point2F(cx + 5.2f * s, cy + 3.2f * s)));
                sink->AddLine(D2D1::Point2F(cx - 5.2f * s, cy + 3.2f * s));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(geo.Get(), brush_.Get(), 1.3f);
            }
        }
    } else {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 0.8f * s), 3.8f * s, 4.4f * s), brush_.Get(), 1.25f);
        rt->DrawLine(D2D1::Point2F(cx - 5.2f * s, cy + 3.2f * s), D2D1::Point2F(cx + 5.2f * s, cy + 3.2f * s), brush_.Get(), 1.25f);
    }
    // Small top knob & bottom clapper
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 5.3f * s), 0.9f * s, 0.9f * s), brush_.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 4.8f * s), 1.35f * s, 1.15f * s), brush_.Get());
}

void MenuBarWindow::DrawDesktopGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color, bool restored) {
    brush_->SetColor(color);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.5f, cy - 4.8f, cx + 6.5f, cy + 3.2f), 1.8f, 1.8f), brush_.Get(), 1.2f);
    rt->DrawLine(D2D1::Point2F(cx, cy + 3.2f), D2D1::Point2F(cx, cy + 5.5f), brush_.Get(), 1.2f);
    rt->DrawLine(D2D1::Point2F(cx - 3.5f, cy + 5.5f), D2D1::Point2F(cx + 3.5f, cy + 5.5f), brush_.Get(), 1.2f);
    if (restored) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.5f, cy - 2.2f, cx + 3.5f, cy + 1.0f), 0.8f, 0.8f), brush_.Get());
    }
}

void MenuBarWindow::DrawMoonGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float r, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
    brush_->SetColor(Rgba(88, 86, 214, 1.0f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + r * 0.42f, cy - r * 0.28f), r * 0.82f, r * 0.82f), brush_.Get());
}

void MenuBarWindow::DrawPowerGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color) {
    ID2D1Factory* factory = ctx_.D2DFactory();
    const float r = size * 0.44f;
    const float gapDeg = 38.0f;
    const float startRad = (-90.0f + gapDeg) * 3.14159265f / 180.0f;
    const float endRad = (-90.0f - gapDeg) * 3.14159265f / 180.0f;
    const D2D1_POINT_2F pStart = D2D1::Point2F(cx + std::cos(startRad) * r, cy + std::sin(startRad) * r);
    const D2D1_POINT_2F pEnd = D2D1::Point2F(cx + std::cos(endRad) * r, cy + std::sin(endRad) * r);

    brush_->SetColor(color);
    ComPtr<ID2D1PathGeometry> geo;
    if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(geo->Open(&sink)) && sink) {
            sink->BeginFigure(pStart, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                pEnd, D2D1::SizeF(r, r), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            rt->DrawGeometry(geo.Get(), brush_.Get(), 1.45f);
        }
    }
    rt->DrawLine(
        D2D1::Point2F(cx, cy - r - 1.2f),
        D2D1::Point2F(cx, cy - 0.6f),
        brush_.Get(), 1.45f);
}

void MenuBarWindow::DrawRestartGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color) {
    ID2D1Factory* factory = ctx_.D2DFactory();
    const float r = size * 0.43f;
    const float startRad = -45.0f * 3.14159265f / 180.0f;
    const float endRad = -110.0f * 3.14159265f / 180.0f;
    const D2D1_POINT_2F pStart = D2D1::Point2F(cx + std::cos(startRad) * r, cy + std::sin(startRad) * r);
    const D2D1_POINT_2F pEnd = D2D1::Point2F(cx + std::cos(endRad) * r, cy + std::sin(endRad) * r);

    brush_->SetColor(color);
    ComPtr<ID2D1PathGeometry> geo;
    if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(geo->Open(&sink)) && sink) {
            sink->BeginFigure(pStart, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                pEnd, D2D1::SizeF(r, r), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            rt->DrawGeometry(geo.Get(), brush_.Get(), 1.4f);
        }
    }
    // Arrowhead at pEnd pointing clockwise along tangent
    rt->DrawLine(pEnd, D2D1::Point2F(pEnd.x - 3.6f, pEnd.y - 0.8f), brush_.Get(), 1.4f);
    rt->DrawLine(pEnd, D2D1::Point2F(pEnd.x - 0.6f, pEnd.y + 3.4f), brush_.Get(), 1.4f);
}

void MenuBarWindow::DrawLogOffGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color) {
    const float hs = size * 0.44f;
    brush_->SetColor(color);
    // Open door frame on the left
    rt->DrawLine(D2D1::Point2F(cx - hs, cy - hs), D2D1::Point2F(cx - 0.6f, cy - hs), brush_.Get(), 1.35f);
    rt->DrawLine(D2D1::Point2F(cx - hs, cy - hs), D2D1::Point2F(cx - hs, cy + hs), brush_.Get(), 1.35f);
    rt->DrawLine(D2D1::Point2F(cx - hs, cy + hs), D2D1::Point2F(cx - 0.6f, cy + hs), brush_.Get(), 1.35f);
    // Rightward arrow exiting the frame
    const float ax0 = cx - 2.0f;
    const float ax1 = cx + hs + 0.6f;
    rt->DrawLine(D2D1::Point2F(ax0, cy), D2D1::Point2F(ax1, cy), brush_.Get(), 1.35f);
    rt->DrawLine(D2D1::Point2F(ax1, cy), D2D1::Point2F(ax1 - 3.0f, cy - 2.8f), brush_.Get(), 1.35f);
    rt->DrawLine(D2D1::Point2F(ax1, cy), D2D1::Point2F(ax1 - 3.0f, cy + 2.8f), brush_.Get(), 1.35f);
}

void MenuBarWindow::DrawSunGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float r, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.52f, r * 0.52f), brush_.Get());
    for (int i = 0; i < 8; ++i) {
        const float a = static_cast<float>(i) * 3.14159265f / 4.0f;
        const float c = std::cos(a);
        const float s = std::sin(a);
        rt->DrawLine(
            D2D1::Point2F(cx + c * r * 0.78f, cy + s * r * 0.78f),
            D2D1::Point2F(cx + c * r * 1.12f, cy + s * r * 1.12f),
            brush_.Get(), 1.35f);
    }
}

void MenuBarWindow::DrawWeatherGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, int wmoCode, bool isDay) {
    const float s = size / 36.0f;
    const bool isClear = (wmoCode == 0 || wmoCode == 1);
    const bool isPartly = (wmoCode == 2);
    const bool isRain = ((wmoCode >= 51 && wmoCode <= 67) || (wmoCode >= 80 && wmoCode <= 82) || wmoCode >= 95);
    const bool isSnow = ((wmoCode >= 71 && wmoCode <= 77) || wmoCode == 85 || wmoCode == 86);

    auto drawSun = [&](float sx, float sy, float r) {
        brush_->SetColor(Rgba(255, 196, 0, 1.0f));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), r, r), brush_.Get());
        for (int i = 0; i < 8; ++i) {
            const float a = static_cast<float>(i) * 3.14159265f / 4.0f;
            rt->DrawLine(
                D2D1::Point2F(sx + std::cos(a) * (r + 2.5f * s), sy + std::sin(a) * (r + 2.5f * s)),
                D2D1::Point2F(sx + std::cos(a) * (r + 5.8f * s), sy + std::sin(a) * (r + 5.8f * s)),
                brush_.Get(), (std::max)(1.2f, 2.0f * s));
        }
    };

    auto drawCloud = [&](float bx, float by, float scale) {
        const D2D1_COLOR_F cloudCol = isDark_ ? Rgba(226, 232, 240, 0.94f) : Rgba(248, 250, 252, 0.98f);
        const D2D1_COLOR_F outline = isDark_ ? Rgba(148, 163, 184, 0.45f) : Rgba(148, 163, 184, 0.55f);
        brush_->SetColor(cloudCol);
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(bx - 13.0f * scale, by - 3.0f * scale, bx + 13.0f * scale, by + 7.5f * scale),
            5.2f * scale, 5.2f * scale), brush_.Get());
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx - 5.0f * scale, by - 3.5f * scale), 7.5f * scale, 7.0f * scale), brush_.Get());
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx + 4.5f * scale, by - 2.0f * scale), 6.2f * scale, 5.8f * scale), brush_.Get());
        brush_->SetColor(outline);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(bx - 13.0f * scale, by - 3.0f * scale, bx + 13.0f * scale, by + 7.5f * scale),
            5.2f * scale, 5.2f * scale), brush_.Get(), 0.7f);
    };

    if (isClear) {
        if (isDay) {
            drawSun(cx, cy, 8.5f * s);
        } else {
            brush_->SetColor(Rgba(165, 180, 252, 1.0f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.5f * s, 10.5f * s), brush_.Get());
            brush_->SetColor(isDark_ ? Rgba(36, 42, 56, 1.0f) : Rgba(236, 244, 255, 1.0f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.5f * s, cy - 3.0f * s), 8.5f * s, 8.5f * s), brush_.Get());
        }
        return;
    }

    if (isPartly && isDay) {
        drawSun(cx + 6.0f * s, cy - 6.0f * s, 6.2f * s);
        drawCloud(cx - 2.0f * s, cy + 3.5f * s, 0.96f * s);
        return;
    }

    drawCloud(cx, cy - (isRain || isSnow ? 2.5f : 0.0f) * s, 1.04f * s);
    if (isRain) {
        brush_->SetColor(Rgba(56, 189, 248, 0.95f));
        for (int i = -1; i <= 1; ++i) {
            const float dx = static_cast<float>(i) * 6.5f * s;
            rt->DrawLine(D2D1::Point2F(cx + dx, cy + 7.5f * s),
                         D2D1::Point2F(cx + dx - 2.2f * s, cy + 12.5f * s),
                         brush_.Get(), (std::max)(1.3f, 1.8f * s));
        }
    } else if (isSnow) {
        brush_->SetColor(Rgba(186, 230, 253, 0.98f));
        for (int i = -1; i <= 1; ++i) {
            rt->FillEllipse(D2D1::Ellipse(
                D2D1::Point2F(cx + static_cast<float>(i) * 6.8f * s, cy + 10.5f * s),
                1.8f * s, 1.8f * s), brush_.Get());
        }
    }
}

void MenuBarWindow::DrawTrayChevron(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy + 1.8f), D2D1::Point2F(cx, cy - 2.2f), brush_.Get(), 1.5f);
    rt->DrawLine(D2D1::Point2F(cx, cy - 2.2f), D2D1::Point2F(cx + 4.0f, cy + 1.8f), brush_.Get(), 1.5f);
}

void MenuBarWindow::DrawCapsuleSlider(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& trackRect, int percent, bool muted) {
    const float h = trackRect.bottom - trackRect.top;
    const float r = h * 0.5f;
    const float w = trackRect.right - trackRect.left;
    const float ratio = muted ? 0.0f : std::clamp(static_cast<float>(percent) / 100.0f, 0.0f, 1.0f);

    // Track base
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.09f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(trackRect, r, r), brush_.Get());

    // Filled white capsule (macOS signature look)
    const float fillW = (std::max)(h, w * ratio);
    const D2D1_RECT_F fillRect = D2D1::RectF(trackRect.left, trackRect.top, trackRect.left + fillW, trackRect.bottom);
    brush_->SetColor(isDark_ ? Rgba(248, 250, 252, 0.94f) : Rgba(255, 255, 255, 0.98f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(fillRect, r, r), brush_.Get());

    // Subtle track border
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(trackRect, r, r), brush_.Get(), 0.8f);

    // Circular white knob with gentle shadow
    const float knobX = std::clamp(trackRect.left + w * ratio, trackRect.left + r, trackRect.right - r);
    const float knobY = (trackRect.top + trackRect.bottom) * 0.5f;
    brush_->SetColor(Rgba(15, 23, 42, 0.14f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, knobY + 1.0f), r - 0.5f, r - 0.5f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 1.0f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, knobY), r - 1.2f, r - 1.2f), brush_.Get());

    // Embedded mini speaker glyph inside left end
    DrawVolumeGlyph(rt, trackRect.left + r + 1.0f, knobY, 12.0f, percent, muted, Rgba(71, 85, 105, 0.90f));
}

void MenuBarWindow::DrawPopup(ID2D1DCRenderTarget* rt, float winW) {
    popupHits_.clear();
    lastSliderRect_ = D2D1::RectF(0, 0, 0, 0);
    if (popup_ == MenuBarPopup::None) {
        lastPopupRect_ = D2D1::RectF(0, 0, 0, 0);
        return;
    }

    const D2D1_RECT_F pr = ComputePopupRect(winW);
    lastPopupRect_ = pr;
    if (popup_ != MenuBarPopup::Weather && popup_ != MenuBarPopup::Clock) {
        DrawGlassPanel(rt, pr, 18.0f);
    }

    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(17, 24, 39, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(241, 245, 249, 0.62f) : Rgba(15, 23, 42, 0.58f);
    const D2D1_COLOR_F appleBlue = Rgba(0, 122, 255, 1.0f);
    const D2D1_COLOR_F offBadge = isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.11f);
    const D2D1_COLOR_F hoverBg = isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.06f);
    const D2D1_COLOR_F sepCol = isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.08f);

    auto drawText = [&](const std::wstring& t, IDWriteTextFormat* f, const D2D1_RECT_F& r, D2D1_COLOR_F col) {
        if (!f || t.empty()) return;
        brush_->SetColor(col);
        rt->DrawTextW(t.c_str(), static_cast<UINT32>(t.size()), f, r, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    if (popup_ == MenuBarPopup::Power) {
        const float padX = 8.0f;
        float y = pr.top + 8.0f;
        drawText(L"电源", fontSub_.Get(), D2D1::RectF(pr.left + 16.0f, y, pr.right - 16.0f, y + 22.0f), muted);
        y += 24.0f;
        brush_->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(pr.left + 12.0f, y + 2.0f), D2D1::Point2F(pr.right - 12.0f, y + 2.0f), brush_.Get(), 1.0f);
        y += 6.0f;

        auto drawSleepMoonOutline = [&](float mcx, float mcy, float mr, D2D1_COLOR_F col) {
            ID2D1Factory* factory = ctx_.D2DFactory();
            ComPtr<ID2D1PathGeometry> geo;
            if (!factory || FAILED(factory->CreatePathGeometry(&geo)) || !geo) return;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink)) || !sink) return;
            const D2D1_POINT_2F p1 = D2D1::Point2F(mcx + mr * 0.22f, mcy - mr * 0.92f);
            const D2D1_POINT_2F p2 = D2D1::Point2F(mcx + mr * 0.92f, mcy + mr * 0.28f);
            sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(p2, D2D1::SizeF(mr, mr), 0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
            sink->AddArc(D2D1::ArcSegment(p1, D2D1::SizeF(mr * 0.86f, mr * 0.86f), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            brush_->SetColor(col);
            rt->DrawGeometry(geo.Get(), brush_.Get(), 1.4f);
        };

        auto drawPowerRow = [&](const char* id, const wchar_t* label, const wchar_t* hint, bool danger, int iconKind) {
            const D2D1_RECT_F row = D2D1::RectF(pr.left + padX, y, pr.right - padX, y + 36.0f);
            popupHits_.push_back({id, row, -1, -1});
            const bool hov = (hoveredPopupId_ == id);
            if (hov) {
                brush_->SetColor(danger ? Rgba(239, 68, 68, isDark_ ? 0.22f : 0.12f) : hoverBg);
                rt->FillRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), brush_.Get());
            }
            const D2D1_COLOR_F rowCol = danger ? Rgba(239, 68, 68, 0.95f) : fg;
            const float icx = row.left + 20.0f;
            const float icy = (row.top + row.bottom) * 0.5f;
            if (iconKind == 0) drawSleepMoonOutline(icx, icy, 6.2f, rowCol);
            else if (iconKind == 1) DrawLogOffGlyph(rt, icx, icy, 13.5f, rowCol);
            else if (iconKind == 2) DrawRestartGlyph(rt, icx, icy, 13.5f, rowCol);
            else DrawPowerGlyph(rt, icx, icy, 13.5f, rowCol);

            drawText(label, fontBody_.Get(), D2D1::RectF(row.left + 38.0f, row.top, row.right - 44.0f, row.bottom), rowCol);
            if (hint && hint[0] != L'\0' && fontSub_) {
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawText(hint, fontSub_.Get(), D2D1::RectF(row.right - 48.0f, row.top, row.right - 12.0f, row.bottom), muted);
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
            y += 36.0f;
        };

        drawPowerRow("power-sleep", L"睡眠", L"立即", false, 0);
        drawPowerRow("power-logoff", L"注销…", L"", false, 1);

        y += 3.0f;
        brush_->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(pr.left + 12.0f, y), D2D1::Point2F(pr.right - 12.0f, y), brush_.Get(), 1.0f);
        y += 5.0f;

        drawPowerRow("power-restart", L"重新启动…", L"", false, 2);
        drawPowerRow("power-shutdown", L"关机…", L"", true, 3);
        return;
    }

    if (popup_ == MenuBarPopup::Notifications) {
        if (notifIconCacheRt_ != rt) {
            notifIconCache_.clear();
            notifIconCacheRt_ = rt;
        }
        const float pad = 12.0f;
        const D2D1_COLOR_F appleRed = Rgba(255, 59, 48, 1.0f);
        const D2D1_COLOR_F dndIndigo = Rgba(88, 86, 214, 1.0f);

        // Header
        const float headerY = pr.top + 10.0f;
        drawText(L"通知中心", fontTitle_.Get(),
                 D2D1::RectF(pr.left + 16.0f, headerY, pr.left + 110.0f, headerY + 26.0f), fg);
        if (notifUnreadCount_ > 0) {
            const std::wstring uStr = notifUnreadCount_ > 99 ? L"99+" : std::to_wstring(notifUnreadCount_);
            const float bw = notifUnreadCount_ > 99 ? 28.0f : (notifUnreadCount_ > 9 ? 22.0f : 18.0f);
            const D2D1_RECT_F badgeRc = D2D1::RectF(pr.left + 84.0f, headerY + 4.0f, pr.left + 84.0f + bw, headerY + 22.0f);
            brush_->SetColor(notifDnd_ ? dndIndigo : appleRed);
            rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 9.0f, 9.0f), brush_.Get());
            drawText(uStr, fontMicroCenter_.Get(), badgeRc, D2D1::ColorF(1, 1, 1, 1));
        }

        // Do Not Disturb pill toggle (right side beside Clear All)
        const D2D1_RECT_F dndRc = recentNotifs_.empty()
            ? D2D1::RectF(pr.right - 68.0f, headerY + 2.0f, pr.right - 14.0f, headerY + 24.0f)
            : D2D1::RectF(pr.right - 128.0f, headerY + 2.0f, pr.right - 76.0f, headerY + 24.0f);
        popupHits_.push_back({"notif-toggle-dnd", dndRc, -1, -1, 0});
        const bool dndHov = (hoveredPopupId_ == "notif-toggle-dnd");
        if (notifDnd_) {
            brush_->SetColor(dndHov ? Rgba(106, 104, 232, 1.0f) : dndIndigo);
            rt->FillRoundedRectangle(D2D1::RoundedRect(dndRc, 11.0f, 11.0f), brush_.Get());
            drawText(L"勿扰", fontMicroCenter_.Get(), dndRc, D2D1::ColorF(1, 1, 1, 1));
        } else {
            brush_->SetColor(dndHov
                                 ? (isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.11f))
                                 : (isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(dndRc, 11.0f, 11.0f), brush_.Get());
            drawText(L"勿扰", fontMicroCenter_.Get(), dndRc, dndHov ? fg : muted);
        }

        if (!recentNotifs_.empty()) {
            const D2D1_RECT_F clrRc = D2D1::RectF(pr.right - 70.0f, headerY + 1.0f, pr.right - 12.0f, headerY + 25.0f);
            popupHits_.push_back({"notif-clear-all", clrRc, -1, -1, 0});
            const bool clrHov = (hoveredPopupId_ == "notif-clear-all");
            if (clrHov) {
                brush_->SetColor(hoverBg);
                rt->FillRoundedRectangle(D2D1::RoundedRect(clrRc, 7.0f, 7.0f), brush_.Get());
            }
            drawText(L"全部清除", fontSmallCenter_.Get(), clrRc, clrHov ? appleBlue : muted);
        }

        const float sepY = pr.top + 42.0f;
        brush_->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(pr.left + 12.0f, sepY), D2D1::Point2F(pr.right - 12.0f, sepY), brush_.Get(), 1.0f);

        float dndBannerH = 0.0f;
        if (notifDnd_) {
            const D2D1_RECT_F stripRc = D2D1::RectF(pr.left + 12.0f, sepY + 6.0f, pr.right - 12.0f, sepY + 26.0f);
            brush_->SetColor(isDark_ ? Rgba(88, 86, 214, 0.22f) : Rgba(88, 86, 214, 0.12f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(stripRc, 6.0f, 6.0f), brush_.Get());
            drawText(L"勿扰模式已开启 · 横幅弹窗已静音", fontMicroCenter_.Get(), stripRc,
                     isDark_ ? Rgba(196, 195, 255, 0.96f) : Rgba(67, 56, 202, 0.94f));
            dndBannerH = 28.0f;
        }

        if (recentNotifs_.empty()) {
            notifScrollY_ = 0.0f;
            notifMaxScrollY_ = 0.0f;
            const float ecx = (pr.left + pr.right) * 0.5f;
            const float ecy = sepY + dndBannerH + 52.0f;
            DrawCircleBadge(rt, ecx, ecy, 22.0f, isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f));
            DrawBellGlyph(rt, ecx, ecy, 18.0f, muted);
            drawText(L"暂无新通知", fontSmallCenter_.Get(),
                     D2D1::RectF(pr.left + 20.0f, ecy + 28.0f, pr.right - 20.0f, ecy + 48.0f), fg);
            drawText(L"收到应用消息时会汇总显示在这里", fontMicroCenter_.Get(),
                     D2D1::RectF(pr.left + 20.0f, ecy + 47.0f, pr.right - 20.0f, ecy + 66.0f), muted);
            return;
        }

        auto formatAgo = [](std::chrono::system_clock::time_point tp) -> std::wstring {
            const auto diffSec = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now() - tp).count();
            if (diffSec < 15) return L"刚刚";
            if (diffSec < 60) return std::to_wstring(diffSec) + L" 秒前";
            const auto diffMin = diffSec / 60;
            if (diffMin < 60) return std::to_wstring(diffMin) + L" 分钟前";
            const auto diffHr = diffMin / 60;
            if (diffHr < 24) return std::to_wstring(diffHr) + L" 小时前";
            return L"较早";
        };

        const float listTop = sepY + dndBannerH + 8.0f;
        const float listBottom = pr.bottom - 10.0f;
        const float viewH = (std::max)(1.0f, listBottom - listTop);
        const float contentH = static_cast<float>(recentNotifs_.size()) * 70.0f - 8.0f;
        notifMaxScrollY_ = (std::max)(0.0f, contentH - viewH);
        notifScrollY_ = std::clamp(notifScrollY_, 0.0f, notifMaxScrollY_);
        const float cardRightPad = (notifMaxScrollY_ > 0.5f) ? 14.0f : (pad - 2.0f);

        rt->PushAxisAlignedClip(
            D2D1::RectF(pr.left + 4.0f, listTop - 2.0f, pr.right - 4.0f, listBottom + 2.0f),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        for (size_t i = 0; i < recentNotifs_.size(); ++i) {
            const float ry = listTop + static_cast<float>(i) * 70.0f - notifScrollY_;
            if (ry + 62.0f < listTop - 4.0f || ry > listBottom + 4.0f) {
                continue;
            }
            auto& n = recentNotifs_[i];
            const std::string rowHitId = "notif-open-" + std::to_string(n.id);
            const std::string disHitId = "notif-dismiss-" + std::to_string(n.id);
            const D2D1_RECT_F card = D2D1::RectF(pr.left + pad - 2.0f, ry, pr.right - cardRightPad, ry + 62.0f);
            const D2D1_RECT_F disRc = D2D1::RectF(card.right - 24.0f, card.top + 6.0f, card.right - 6.0f, card.top + 24.0f);
            const bool cardHov = (hoveredPopupId_ == rowHitId || hoveredPopupId_ == disHitId);
            const bool disHov = (hoveredPopupId_ == disHitId);

            // Subtle row background
            brush_->SetColor(cardHov
                                 ? (isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(255, 255, 255, 0.72f))
                                 : (isDark_ ? Rgba(255, 255, 255, 0.05f) : Rgba(255, 255, 255, 0.48f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), brush_.Get());
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), brush_.Get(), 0.8f);

            // Icon (real sender avatar / real app icon / neutral bell)
            const D2D1_RECT_F av = D2D1::RectF(card.left + 10.0f, card.top + 13.0f, card.left + 46.0f, card.top + 49.0f);
            ID2D1Bitmap* bmp = nullptr;
            auto cit = notifIconCache_.find(n.id);
            if (cit != notifIconCache_.end()) {
                bmp = cit->second.Get();
            } else {
                if (n.iconPbgra.empty()) {
                    NotificationCenter::PreloadIconPixels(n);
                }
                if (n.iconW > 0 && n.iconH > 0 &&
                    n.iconPbgra.size() >= static_cast<size_t>(n.iconW) * n.iconH * 4) {
                    ComPtr<ID2D1Bitmap> created;
                    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                        96.0f, 96.0f);
                    if (SUCCEEDED(rt->CreateBitmap(
                            D2D1::SizeU(static_cast<UINT32>(n.iconW), static_cast<UINT32>(n.iconH)),
                            n.iconPbgra.data(), static_cast<UINT32>(n.iconW * 4), props, &created)) && created) {
                        bmp = created.Get();
                        notifIconCache_[n.id] = std::move(created);
                    }
                }
            }
            if (bmp) {
                rt->DrawBitmap(bmp, av, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                if (n.iconIsPhoto) {
                    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f));
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(av, 10.0f, 10.0f), brush_.Get(), 0.8f);
                }
            } else {
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.08f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(av, 10.0f, 10.0f), brush_.Get());
                DrawBellGlyph(rt, (av.left + av.right) * 0.5f, (av.top + av.bottom) * 0.5f, 15.0f, muted);
            }

            const float textX = av.right + 10.0f;
            float appLeft = textX;
            if (n.unread) {
                brush_->SetColor(notifDnd_ ? dndIndigo : appleRed);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(textX + 3.0f, card.top + 12.0f), 3.0f, 3.0f), brush_.Get());
                appLeft = textX + 10.0f;
            }
            const std::wstring appLbl = n.appName.empty() ? L"通知" : n.appName;
            drawText(appLbl, fontSub_.Get(),
                     D2D1::RectF(appLeft, card.top + 5.0f, card.right - 72.0f, card.top + 20.0f), muted);
            if (!cardHov) {
                drawText(formatAgo(n.timestamp), fontSub_.Get(),
                         D2D1::RectF(card.right - 68.0f, card.top + 5.0f, card.right - 10.0f, card.top + 20.0f), muted);
            }
            const std::wstring titleStr = n.title.empty() ? appLbl : n.title;
            drawText(titleStr, fontBody_.Get(),
                     D2D1::RectF(textX, card.top + 19.0f, card.right - 10.0f, card.top + 37.0f), fg);
            std::wstring bodyLine = n.body;
            for (auto& ch : bodyLine) {
                if (ch == L'\r' || ch == L'\n') ch = L' ';
            }
            drawText(bodyLine, fontSub_.Get(),
                     D2D1::RectF(textX, card.top + 38.0f, card.right - 10.0f, card.bottom - 7.0f), muted);

            // Hit area: clip to visible list viewport so scrolled-out rows never intercept clicks
            if (cardHov) {
                brush_->SetColor(disHov
                                     ? Rgba(255, 59, 48, isDark_ ? 0.30f : 0.16f)
                                     : (isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.08f)));
                rt->FillEllipse(D2D1::Ellipse(
                    D2D1::Point2F((disRc.left + disRc.right) * 0.5f, (disRc.top + disRc.bottom) * 0.5f),
                    8.5f, 8.5f), brush_.Get());
                drawText(L"×", fontSmallCenter_.Get(), disRc, disHov ? appleRed : fg);
            }
            const D2D1_RECT_F clipDis = D2D1::RectF(
                disRc.left, (std::max)(disRc.top, listTop),
                disRc.right, (std::min)(disRc.bottom, listBottom));
            const D2D1_RECT_F clipCard = D2D1::RectF(
                card.left, (std::max)(card.top, listTop),
                card.right, (std::min)(card.bottom, listBottom));
            if (clipDis.bottom > clipDis.top) {
                popupHits_.push_back({disHitId, clipDis, -1, -1, n.id});
            }
            if (clipCard.bottom > clipCard.top) {
                popupHits_.push_back({rowHitId, clipCard, -1, -1, n.id});
            }
        }

        rt->PopAxisAlignedClip();

        // Sleek macOS scrollbar thumb when history exceeds 5 visible rows
        if (notifMaxScrollY_ > 0.5f) {
            const float thumbW = 3.5f;
            const float thumbX = pr.right - 7.5f;
            const float thumbH = (std::max)(24.0f, viewH * (viewH / contentH));
            const float thumbY = listTop + (notifScrollY_ / notifMaxScrollY_) * (viewH - thumbH);
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.28f) : Rgba(15, 23, 42, 0.22f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(thumbX, thumbY, thumbX + thumbW, thumbY + thumbH), 1.75f, 1.75f),
                brush_.Get());
        }
        return;
    }

    if (popup_ == MenuBarPopup::ControlCenter) {
        const float pad = 12.0f;
        const float leftW = 156.0f;
        const float rightX = pr.left + pad + leftW + 10.0f;
        const float rightW = pr.right - pad - rightX;
        const float topY = pr.top + pad;

        // Left Bento card: 3 signature macOS round-badge toggles
        const D2D1_RECT_F leftCard = D2D1::RectF(pr.left + pad, topY, pr.left + pad + leftW, topY + 148.0f);
        DrawBentoCard(rt, leftCard, 14.0f);

        const bool tbHidden = callbacks_.getTaskbarHidden ? callbacks_.getTaskbarHidden() : false;
        std::wstring netSub = L"未连接";
        if (network_.wifiConnected && !network_.wifiSsid.empty()) {
            netSub = network_.wifiSsid;
        } else if (network_.ethernetConnected) {
            netSub = network_.hasWifiHardware ? L"以太网 · Wi-Fi 可用" : L"以太网已连接";
        } else if (network_.hasWifiHardware && network_.wifiRadioOn) {
            netSub = L"Wi-Fi 已开启";
        }
        struct RowInfo { const char* id; std::wstring title; std::wstring sub; bool on; D2D1_COLOR_F col; int kind; };
        const RowInfo rows[3] = {
            {"cc-network", L"网络", netSub,
             network_.connected || network_.wifiRadioOn, appleBlue, 0},
            {"cc-taskbar", L"原生任务栏", tbHidden ? L"已强制隐藏" : L"已正常显示",
             tbHidden, appleBlue, 1},
            {"cc-theme", L"外观模式", isDark_ ? L"深色毛玻璃" : L"浅色毛玻璃",
             true, isDark_ ? Rgba(88, 86, 214, 1.0f) : Rgba(255, 149, 0, 1.0f), 2},
        };

        for (int i = 0; i < 3; ++i) {
            const float ry = leftCard.top + 8.0f + static_cast<float>(i) * 45.0f;
            const D2D1_RECT_F rowRect = D2D1::RectF(leftCard.left + 6.0f, ry, leftCard.right - 6.0f, ry + 41.0f);
            popupHits_.push_back({rows[i].id, rowRect, -1});
            if (hoveredPopupId_ == rows[i].id) {
                brush_->SetColor(hoverBg);
                rt->FillRoundedRectangle(D2D1::RoundedRect(rowRect, 9.0f, 9.0f), brush_.Get());
            }
            const float bcx = rowRect.left + 20.0f;
            const float bcy = (rowRect.top + rowRect.bottom) * 0.5f;
            DrawCircleBadge(rt, bcx, bcy, 14.0f, rows[i].on ? rows[i].col : offBadge);

            const D2D1_COLOR_F glyphCol = rows[i].on ? D2D1::ColorF(1, 1, 1, 1) : fg;
            if (rows[i].kind == 0) {
                if (network_.type == "ethernet") DrawEthernetGlyph(rt, bcx, bcy, 14.0f, glyphCol);
                else DrawWifiGlyph(rt, bcx, bcy, 14.0f, glyphCol, network_.connected);
            } else if (rows[i].kind == 1) {
                DrawDesktopGlyph(rt, bcx, bcy, glyphCol, tbHidden);
            } else {
                if (isDark_) DrawMoonGlyph(rt, bcx, bcy, 7.0f, D2D1::ColorF(1, 1, 1, 1));
                else DrawSunGlyph(rt, bcx, bcy, 6.2f, D2D1::ColorF(1, 1, 1, 1));
            }

            drawText(rows[i].title, fontBody_.Get(), D2D1::RectF(rowRect.left + 41.0f, rowRect.top + 3.0f, rowRect.right - 4.0f, rowRect.top + 22.0f), fg);
            drawText(rows[i].sub, fontSub_.Get(), D2D1::RectF(rowRect.left + 41.0f, rowRect.top + 21.0f, rowRect.right - 4.0f, rowRect.bottom - 2.0f), muted);
        }

        // Right top mini card: Show Desktop toggle
        const bool deskShown = SystemStatus::Instance().IsDesktopShown();
        const D2D1_RECT_F deskCard = D2D1::RectF(rightX, topY, rightX + rightW, topY + 69.0f);
        DrawBentoCard(rt, deskCard, 14.0f, deskShown || hoveredPopupId_ == "cc-desktop");
        popupHits_.push_back({"cc-desktop", deskCard, -1});
        DrawCircleBadge(rt, deskCard.left + 26.0f, (deskCard.top + deskCard.bottom) * 0.5f, 14.0f, deskShown ? appleBlue : offBadge);
        DrawDesktopGlyph(rt, deskCard.left + 26.0f, (deskCard.top + deskCard.bottom) * 0.5f, deskShown ? D2D1::ColorF(1, 1, 1, 1) : fg, deskShown);
        drawText(deskShown ? L"恢复窗口" : L"显示桌面", fontBody_.Get(),
                 D2D1::RectF(deskCard.left + 47.0f, deskCard.top + 14.0f, deskCard.right - 8.0f, deskCard.top + 36.0f), fg);
        drawText(L"一键切换", fontSub_.Get(),
                 D2D1::RectF(deskCard.left + 47.0f, deskCard.top + 35.0f, deskCard.right - 8.0f, deskCard.bottom - 12.0f), muted);

        // Right bottom mini card: Live Refresh Rate status
        const D2D1_RECT_F hzCard = D2D1::RectF(rightX, topY + 79.0f, rightX + rightW, topY + 148.0f);
        DrawBentoCard(rt, hzCard, 14.0f);
        const int effHz = callbacks_.getTargetHz ? static_cast<int>(std::round(callbacks_.getTargetHz())) : 60;
        const int div = callbacks_.getDivisor ? callbacks_.getDivisor() : 1;
        wchar_t hzTitle[32]{};
        swprintf_s(hzTitle, L"%d Hz", effHz);
        drawText(L"刷新率", fontSub_.Get(), D2D1::RectF(hzCard.left + 14.0f, hzCard.top + 11.0f, hzCard.right - 10.0f, hzCard.top + 28.0f), muted);
        drawText(hzTitle, fontTitle_.Get(), D2D1::RectF(hzCard.left + 14.0f, hzCard.top + 26.0f, hzCard.right - 10.0f, hzCard.top + 48.0f), fg);
        drawText(div <= 1 ? L"跟随屏幕原生" : L"自动封顶保护", fontSub_.Get(),
                 D2D1::RectF(hzCard.left + 14.0f, hzCard.top + 46.0f, hzCard.right - 10.0f, hzCard.bottom - 8.0f), muted);

        // Middle full-width Sound module with iconic 24px macOS capsule slider
        const D2D1_RECT_F soundCard = D2D1::RectF(pr.left + pad, topY + 158.0f, pr.right - pad, topY + 220.0f);
        DrawBentoCard(rt, soundCard, 14.0f);
        drawText(L"声音", fontTitle_.Get(), D2D1::RectF(soundCard.left + 12.0f, soundCard.top + 6.0f, soundCard.left + 90.0f, soundCard.top + 26.0f), fg);
        wchar_t volTxt[32]{};
        if (volume_.muted) wcscpy_s(volTxt, L"已静音");
        else swprintf_s(volTxt, L"%d%%", volume_.volume);
        if (fontSub_) {
            fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            drawText(volTxt, fontSub_.Get(), D2D1::RectF(soundCard.right - 80.0f, soundCard.top + 6.0f, soundCard.right - 14.0f, soundCard.top + 26.0f), muted);
            fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        lastSliderRect_ = D2D1::RectF(soundCard.left + 12.0f, soundCard.top + 29.0f, soundCard.right - 12.0f, soundCard.top + 53.0f);
        DrawCapsuleSlider(rt, lastSliderRect_, volume_.volume, volume_.muted);

        // Bottom triple action pills (设置 | 重载配置 | 退出)
        const float actY = topY + 230.0f;
        const float btnGap = 8.0f;
        const float thirdW = (pr.right - pr.left - pad * 2.0f - btnGap * 2.0f) / 3.0f;
        const D2D1_RECT_F setBtn = D2D1::RectF(pr.left + pad, actY, pr.left + pad + thirdW, actY + 32.0f);
        const D2D1_RECT_F reloadBtn = D2D1::RectF(setBtn.right + btnGap, actY, setBtn.right + btnGap + thirdW, actY + 32.0f);
        const D2D1_RECT_F quitBtn = D2D1::RectF(reloadBtn.right + btnGap, actY, pr.right - pad, actY + 32.0f);
        DrawBentoCard(rt, setBtn, 10.0f, hoveredPopupId_ == "cc-settings");
        DrawBentoCard(rt, reloadBtn, 10.0f, hoveredPopupId_ == "cc-reload");
        DrawBentoCard(rt, quitBtn, 10.0f, hoveredPopupId_ == "cc-quit");
        popupHits_.push_back({"cc-settings", setBtn, -1});
        popupHits_.push_back({"cc-reload", reloadBtn, -1});
        popupHits_.push_back({"cc-quit", quitBtn, -1});
        drawText(L"设置", fontSmallCenter_.Get(), setBtn, Rgba(0, 122, 255, 1.0f));
        drawText(L"重载配置", fontSmallCenter_.Get(), reloadBtn, fg);
        drawText(L"退出", fontSmallCenter_.Get(), quitBtn, Rgba(255, 59, 48, 0.95f));
        return;
    }

    if (popup_ == MenuBarPopup::Tray) {
        const float pad = 10.0f;
        const float cell = 34.0f;
        const float gap = 6.0f;
        const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;

        // Compact header: live hovered icon name (or total count), NO native tray button.
        std::wstring headerText;
        if (hoveredPopupId_.rfind("tray-", 0) == 0) {
            const int hovIdx = std::atoi(hoveredPopupId_.c_str() + 5);
            if (hovIdx >= 0 && hovIdx < static_cast<int>(trayItems_.size())) {
                headerText = trayItems_[static_cast<size_t>(hovIdx)].entry.label;
            }
        }
        if (headerText.empty()) {
            wchar_t head[64]{};
            swprintf_s(head, L"后台图标 (%zu)", trayItems_.size());
            headerText = head;
        }
        drawText(headerText, fontSub_.Get(),
                 D2D1::RectF(pr.left + pad, pr.top + 8.0f, pr.right - pad, pr.top + 28.0f), muted);

        // Compact horizontal uniform-size icon bar (max 8 per row, ALL icons strictly uniform 16 DIP).
        const float gridTop = pr.top + 34.0f;
        const int maxItems = (std::min)(16, static_cast<int>(trayItems_.size()));
        const float uniformDip = 16.0f;
        const float snappedSz = std::round(uniformDip * scale) / scale;

        for (int i = 0; i < maxItems; ++i) {
            const int row = i / 8;
            const int col = i % 8;
            const float cx = pr.left + pad + static_cast<float>(col) * (cell + gap);
            const float cy = gridTop + static_cast<float>(row) * (cell + gap);
            const D2D1_RECT_F tile = D2D1::RectF(cx, cy, cx + cell, cy + cell);
            const std::string hitId = "tray-" + std::to_string(i);
            popupHits_.push_back({hitId, tile, i, -1});

            const bool isHov = (hoveredPopupId_ == hitId);
            DrawBentoCard(rt, tile, 9.0f, isHov);

            const auto& tv = trayItems_[static_cast<size_t>(i)];
            const float ix = std::round((cx + (cell - snappedSz) * 0.5f) * scale) / scale;
            const float iy = std::round((cy + (cell - snappedSz) * 0.5f) * scale) / scale;
            const D2D1_RECT_F iconRect = D2D1::RectF(ix, iy, ix + snappedSz, iy + snappedSz);

            if (tv.entry.ownerPid == GetCurrentProcessId()) {
                DrawDeskGridLogoGlyph(rt, iconRect);
            } else if (tv.bitmap) {
                const float nativePx = static_cast<float>(tv.entry.icon.width);
                const bool isExact1to1 = (std::abs(snappedSz * scale - nativePx) < 0.5f);
                rt->DrawBitmap(tv.bitmap.Get(), iconRect, 1.0f,
                               isExact1to1 ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                           : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                DrawCircleBadge(rt, cx + cell * 0.5f, cy + cell * 0.5f, 7.5f, appleBlue);
            }
        }
        return;
    }

    if (popup_ == MenuBarPopup::Clock) {
        const float radius = 20.0f;
        // 8-layer silky floating shadow matching Atmospheric Aurora design
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh layers[] = {
            {14.0f, 14.0f, 10.0f, isDark_ ? 0.08f : 0.022f},
            {11.0f, 11.0f,  8.0f, isDark_ ? 0.09f : 0.026f},
            { 9.0f,  9.0f,  7.0f, isDark_ ? 0.10f : 0.030f},
            { 7.0f,  7.0f,  5.0f, isDark_ ? 0.11f : 0.032f},
            { 5.0f,  5.0f,  4.0f, isDark_ ? 0.12f : 0.034f},
            { 3.0f,  3.0f,  2.0f, isDark_ ? 0.12f : 0.032f},
            { 1.5f,  1.5f,  1.5f, isDark_ ? 0.12f : 0.028f},
            { 0.5f,  0.5f,  0.5f, isDark_ ? 0.10f : 0.024f},
        };
        for (const auto& s : layers) {
            brush_->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(pr.left - s.ex, pr.top + s.oy - s.ey * 0.35f,
                                pr.right + s.ex, pr.bottom + s.oy + s.ey * 0.65f),
                    radius + s.ex * 0.45f, radius + s.ey * 0.45f),
                brush_.Get());
        }
        D2D1_GRADIENT_STOP cStops[2] = {
            {0.0f, isDark_ ? Rgba(22, 34, 58, 0.92f) : Rgba(255, 255, 255, 0.92f)},
            {1.0f, isDark_ ? Rgba(15, 23, 42, 0.94f) : Rgba(235, 244, 255, 0.88f)},
        };
        ComPtr<ID2D1GradientStopCollection> csc;
        if (SUCCEEDED(rt->CreateGradientStopCollection(cStops, 2, &csc))) {
            ComPtr<ID2D1LinearGradientBrush> cg;
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(pr.left, pr.top), D2D1::Point2F(pr.left, pr.bottom)),
                    csc.Get(), &cg))) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(pr, radius, radius), cg.Get());
            }
        }
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.22f) : Rgba(255, 255, 255, 0.94f));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pr.left + 1.0f, pr.top + 1.0f, pr.right - 1.0f, pr.bottom - 1.0f),
                              radius - 1.0f, radius - 1.0f),
            brush_.Get(), 1.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(pr, radius, radius), brush_.Get(), 0.9f);

        const float pad = 13.0f;
        std::time_t now = std::time(nullptr);
        std::tm tmLocal{};
        localtime_s(&tmLocal, &now);
        const int todayYear = tmLocal.tm_year + 1900;
        const int todayMon = tmLocal.tm_mon + 1;
        const int todayDay = tmLocal.tm_mday;
        if (calViewYear_ <= 0 || calViewMonth_ <= 0) {
            calViewYear_ = todayYear;
            calViewMonth_ = todayMon;
        }
        const int viewYear = calViewYear_;
        const int viewMon = calViewMonth_;
        const bool isCurrentMonth = (viewYear == todayYear && viewMon == todayMon);
        const std::string cc = weather_.countryCode.empty()
            ? CalendarWeather::DetectFallbackCountryCode()
            : weather_.countryCode;

        static const wchar_t* kWeekFull[] = {
            L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"
        };
        static const wchar_t* kWeekShort[] = {L"日", L"一", L"二", L"三", L"四", L"五", L"六"};

        const D2D1_COLOR_F holidayCol = Rgba(255, 59, 48, 0.98f);
        const D2D1_COLOR_F termCol = isDark_ ? Rgba(56, 189, 248, 0.96f) : Rgba(2, 132, 199, 0.98f);
        const D2D1_COLOR_F weekendCol = isDark_ ? Rgba(226, 232, 240, 0.62f) : Rgba(15, 23, 42, 0.50f);

        auto drawAuroraSubCard = [&](const D2D1_RECT_F& r, float cr, bool hov = false) {
            if (isDark_) {
                brush_->SetColor(hov ? Rgba(255, 255, 255, 0.18f) : Rgba(255, 255, 255, 0.09f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, cr, cr), brush_.Get());
                brush_->SetColor(Rgba(255, 255, 255, 0.14f));
            } else {
                brush_->SetColor(hov ? Rgba(15, 23, 42, 0.08f) : Rgba(255, 255, 255, 0.66f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, cr, cr), brush_.Get());
                brush_->SetColor(Rgba(255, 255, 255, 0.84f));
            }
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, cr, cr), brush_.Get(), 0.85f);
        };

        // Top: Enlarged Hero Time & Date Card
        const D2D1_RECT_F heroCard = D2D1::RectF(pr.left + pad, pr.top + pad, pr.right - pad, pr.top + pad + 84.0f);
        drawAuroraSubCard(heroCard, 14.5f);

        wchar_t timeBuf[32]{};
        swprintf_s(timeBuf, L"%02d:%02d:%02d", tmLocal.tm_hour, tmLocal.tm_min, tmLocal.tm_sec);
        drawText(timeBuf, fontClockHero_.Get(),
                 D2D1::RectF(heroCard.left + 8.0f, heroCard.top + 6.0f, heroCard.right - 8.0f, heroCard.top + 50.0f),
                 fg);

        const DayTag todayTag = CalendarWeather::GetDayTag(todayYear, todayMon, todayDay, cc);
        wchar_t dateBuf[96]{};
        if (todayTag.kind != DayTagKind::None) {
            swprintf_s(dateBuf, L"%d年%d月%d日 · %s · %s",
                       todayYear, todayMon, todayDay, kWeekFull[tmLocal.tm_wday % 7], todayTag.label.c_str());
        } else {
            swprintf_s(dateBuf, L"%d年%d月%d日 · %s",
                       todayYear, todayMon, todayDay, kWeekFull[tmLocal.tm_wday % 7]);
        }
        drawText(dateBuf, fontCalDateSub_.Get(),
                 D2D1::RectF(heroCard.left + 8.0f, heroCard.top + 52.0f, heroCard.right - 8.0f, heroCard.bottom - 8.0f),
                 todayTag.kind == DayTagKind::Holiday ? holidayCol : muted);

        // Bottom: Enlarged Interactive Monthly Calendar Card
        const D2D1_RECT_F calCard = D2D1::RectF(pr.left + pad, heroCard.bottom + 10.0f, pr.right - pad, pr.bottom - pad);
        drawAuroraSubCard(calCard, 14.5f);

        wchar_t monthBuf[32]{};
        swprintf_s(monthBuf, L"%d年 %d月", viewYear, viewMon);
        drawText(monthBuf, fontCalMonth_.Get(),
                 D2D1::RectF(calCard.left + 12.0f, calCard.top + 8.0f, calCard.left + 150.0f, calCard.top + 34.0f),
                 fg);

        const D2D1_RECT_F nextBtn = D2D1::RectF(calCard.right - 36.0f, calCard.top + 9.0f, calCard.right - 10.0f, calCard.top + 33.0f);
        const D2D1_RECT_F prevBtn = D2D1::RectF(nextBtn.left - 30.0f, calCard.top + 9.0f, nextBtn.left - 4.0f, calCard.top + 33.0f);
        drawAuroraSubCard(prevBtn, 7.0f, hoveredPopupId_ == "cal-prev");
        drawAuroraSubCard(nextBtn, 7.0f, hoveredPopupId_ == "cal-next");
        popupHits_.push_back({"cal-prev", prevBtn, -1, -1});
        popupHits_.push_back({"cal-next", nextBtn, -1, -1});
        drawText(L"‹", fontCalDayNum_.Get(), D2D1::RectF(prevBtn.left, prevBtn.top - 1.5f, prevBtn.right, prevBtn.bottom - 0.5f), fg);
        drawText(L"›", fontCalDayNum_.Get(), D2D1::RectF(nextBtn.left, nextBtn.top - 1.5f, nextBtn.right, nextBtn.bottom - 0.5f), fg);

        if (!isCurrentMonth) {
            const D2D1_RECT_F todayBtn = D2D1::RectF(prevBtn.left - 48.0f, calCard.top + 9.0f, prevBtn.left - 4.0f, calCard.top + 33.0f);
            drawAuroraSubCard(todayBtn, 7.0f, hoveredPopupId_ == "cal-today");
            popupHits_.push_back({"cal-today", todayBtn, -1, -1});
            drawText(L"今天", fontCalWeekday_.Get(), todayBtn, appleBlue);
        }

        const float gridLeft = calCard.left + 8.0f;
        const float gridW = (calCard.right - 8.0f) - gridLeft;
        const float colW = gridW / 7.0f;

        for (int c = 0; c < 7; ++c) {
            const float cx0 = gridLeft + static_cast<float>(c) * colW;
            drawText(kWeekShort[c], fontCalWeekday_.Get(),
                     D2D1::RectF(cx0, calCard.top + 35.0f, cx0 + colW, calCard.top + 56.0f),
                     muted);
        }

        std::tm firstDay{};
        firstDay.tm_year = viewYear - 1900;
        firstDay.tm_mon = viewMon - 1;
        firstDay.tm_mday = 1;
        firstDay.tm_hour = 12;
        std::mktime(&firstDay);
        const int startCol = firstDay.tm_wday;
        const bool isLeap = (viewYear % 4 == 0 && viewYear % 100 != 0) || (viewYear % 400 == 0);
        static const int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        const int totalDays = (viewMon == 2 && isLeap) ? 29 : kDaysInMonth[(viewMon - 1) % 12];

        const float rowTop = calCard.top + 58.0f;
        const float rowH = 34.5f;

        for (int d = 1; d <= totalDays; ++d) {
            const int cellIdx = startCol + (d - 1);
            const int r = cellIdx / 7;
            const int c = cellIdx % 7;
            if (r >= 6) break;

            const float cx0 = gridLeft + static_cast<float>(c) * colW;
            const float cy0 = rowTop + static_cast<float>(r) * rowH;
            const DayTag tag = CalendarWeather::GetDayTag(viewYear, viewMon, d, cc);
            const bool isToday = (isCurrentMonth && d == todayDay);
            const bool isWeekend = (c == 0 || c == 6);

            if (isToday) {
                const float badgeY = tag.kind != DayTagKind::None ? (cy0 + 11.2f) : (cy0 + rowH * 0.45f);
                DrawCircleBadge(rt, cx0 + colW * 0.5f, badgeY, 11.2f, appleBlue);
            }
            wchar_t dBuf[8]{};
            swprintf_s(dBuf, L"%d", d);
            const D2D1_RECT_F numRect = tag.kind != DayTagKind::None
                ? D2D1::RectF(cx0, cy0 + 0.5f, cx0 + colW, cy0 + 22.0f)
                : D2D1::RectF(cx0, cy0, cx0 + colW, cy0 + rowH * 0.90f);
            const D2D1_COLOR_F numCol = isToday ? D2D1::ColorF(1, 1, 1, 1) : (isWeekend ? weekendCol : fg);
            drawText(dBuf, fontCalDayNum_.Get(), numRect, numCol);

            if (tag.kind != DayTagKind::None && fontCalTag_) {
                const D2D1_COLOR_F tCol = (tag.kind == DayTagKind::Holiday) ? holidayCol : termCol;
                drawText(tag.label, fontCalTag_.Get(),
                         D2D1::RectF(cx0 - 2.0f, cy0 + 20.5f, cx0 + colW + 2.0f, cy0 + rowH + 1.0f),
                         tCol);
            }
        }
        return;
    }

    if (popup_ == MenuBarPopup::Weather) {
        const float radius = 20.0f;
        // 8-layer silky floating shadow
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh layers[] = {
            {14.0f, 14.0f, 10.0f, 0.032f},
            {11.0f, 11.0f,  8.0f, 0.038f},
            { 9.0f,  9.0f,  7.0f, 0.044f},
            { 7.0f,  7.0f,  5.0f, 0.048f},
            { 5.0f,  5.0f,  4.0f, 0.052f},
            { 3.0f,  3.0f,  2.0f, 0.052f},
            { 1.5f,  1.5f,  1.5f, 0.046f},
            { 0.5f,  0.5f,  0.5f, 0.036f},
        };
        for (const auto& s : layers) {
            brush_->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(pr.left - s.ex, pr.top + s.oy - s.ey * 0.35f,
                                pr.right + s.ex, pr.bottom + s.oy + s.ey * 0.65f),
                    radius + s.ex * 0.45f, radius + s.ey * 0.45f),
                brush_.Get());
        }

        // Dynamic Atmospheric Aurora 3-stop sky gradient matching live weather condition
        const bool isConsent = (weather_.locationMode == LocationMode::Unset && !weather_.ok);
        D2D1_COLOR_F g0, g1, g2;
        if (isConsent || !weather_.ok) {
            g0 = Rgba(29, 78, 137, 0.96f);
            g1 = Rgba(45, 111, 168, 0.95f);
            g2 = Rgba(79, 142, 196, 0.95f);
        } else if (!weather_.isDay) {
            g0 = Rgba(17, 25, 54, 0.96f);
            g1 = Rgba(29, 43, 87, 0.96f);
            g2 = Rgba(47, 67, 120, 0.95f);
        } else if (weather_.wmoCode <= 1) {
            g0 = Rgba(29, 126, 216, 0.96f);
            g1 = Rgba(58, 160, 242, 0.95f);
            g2 = Rgba(124, 196, 250, 0.95f);
        } else if (weather_.wmoCode >= 51) {
            g0 = Rgba(38, 54, 77, 0.96f);
            g1 = Rgba(58, 80, 109, 0.95f);
            g2 = Rgba(86, 110, 141, 0.95f);
        } else {
            g0 = Rgba(45, 95, 141, 0.96f);
            g1 = Rgba(75, 127, 176, 0.95f);
            g2 = Rgba(133, 169, 203, 0.95f);
        }

        D2D1_GRADIENT_STOP wStops[3] = {
            {0.0f, g0},
            {0.55f, g1},
            {1.0f, g2},
        };
        ComPtr<ID2D1GradientStopCollection> wsc;
        if (SUCCEEDED(rt->CreateGradientStopCollection(wStops, 3, &wsc))) {
            ComPtr<ID2D1LinearGradientBrush> wg;
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(pr.left, pr.top), D2D1::Point2F(pr.right, pr.bottom)),
                    wsc.Get(), &wg))) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(pr, radius, radius), wg.Get());
            }
        }
        brush_->SetColor(Rgba(255, 255, 255, 0.34f));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pr.left + 1.0f, pr.top + 1.0f, pr.right - 1.0f, pr.bottom - 1.0f),
                              radius - 1.0f, radius - 1.0f),
            brush_.Get(), 0.95f);
        brush_->SetColor(Rgba(255, 255, 255, 0.28f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(pr, radius, radius), brush_.Get(), 0.95f);

        const D2D1_COLOR_F wFg = Rgba(255, 255, 255, 0.98f);
        const D2D1_COLOR_F wMuted = Rgba(255, 255, 255, 0.78f);
        const D2D1_COLOR_F wSep = Rgba(255, 255, 255, 0.16f);

        auto drawAuroraCard = [&](const D2D1_RECT_F& r, float cr, bool hov = false) {
            brush_->SetColor(hov ? Rgba(255, 255, 255, 0.26f) : Rgba(255, 255, 255, 0.14f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, cr, cr), brush_.Get());
            brush_->SetColor(Rgba(255, 255, 255, 0.20f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, cr, cr), brush_.Get(), 0.85f);
        };

        const float pad = 14.0f;
        const D2D1_RECT_F inner = D2D1::RectF(pr.left + pad, pr.top + pad, pr.right - pad, pr.bottom - pad);

        // Strict Privacy Gate: Ask user consent before ever touching IP geolocation!
        if (isConsent) {
            const float wcx = (inner.left + inner.right) * 0.5f;
            DrawWeatherGlyph(rt, wcx, inner.top + 32.0f, 44.0f, 2, true);
            if (fontTitle_) {
                fontTitle_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                drawText(L"天气位置授权", fontTitle_.Get(),
                         D2D1::RectF(inner.left + 8.0f, inner.top + 58.0f, inner.right - 8.0f, inner.top + 84.0f),
                         wFg);
                fontTitle_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
            drawText(L"为保护隐私，不会擅自获取您的位置", fontSmallCenter_.Get(),
                     D2D1::RectF(inner.left + 4.0f, inner.top + 85.0f, inner.right - 4.0f, inner.top + 104.0f),
                     wMuted);
            drawText(L"请手动添加城市，或授权自动定位", fontSmallCenter_.Get(),
                     D2D1::RectF(inner.left + 4.0f, inner.top + 103.0f, inner.right - 4.0f, inner.top + 122.0f),
                     wMuted);

            const D2D1_RECT_F manualBtn = D2D1::RectF(inner.left + 10.0f, inner.top + 132.0f, inner.right - 10.0f, inner.top + 166.0f);
            const D2D1_RECT_F autoBtn = D2D1::RectF(inner.left + 10.0f, inner.top + 174.0f, inner.right - 10.0f, inner.top + 206.0f);
            popupHits_.push_back({"weather-location", manualBtn, -1, -1});
            popupHits_.push_back({"weather-consent-auto", autoBtn, -1, -1});

            brush_->SetColor(hoveredPopupId_ == "weather-location" ? Rgba(0, 108, 232, 1.0f) : appleBlue);
            rt->FillRoundedRectangle(D2D1::RoundedRect(manualBtn, 10.0f, 10.0f), brush_.Get());
            drawText(L"手动选择城市", fontCalWeekday_.Get(), manualBtn, wFg);

            drawAuroraCard(autoBtn, 10.0f, hoveredPopupId_ == "weather-consent-auto");
            drawText(L"允许自动定位", fontCalWeekday_.Get(), autoBtn, wFg);
            return;
        }

        // Dedicated Atmospheric Aurora 5-day live Weather view
        const std::string cc = weather_.countryCode.empty()
            ? CalendarWeather::DetectFallbackCountryCode()
            : weather_.countryCode;
        const std::wstring regName = CalendarWeather::RegionDisplayName(cc);

        const D2D1_RECT_F refBtn = D2D1::RectF(inner.right - 42.0f, inner.top + 2.0f, inner.right, inner.top + 24.0f);
        const D2D1_RECT_F locBtn = D2D1::RectF(refBtn.left - 46.0f, inner.top + 2.0f, refBtn.left - 5.0f, inner.top + 24.0f);
        drawAuroraCard(locBtn, 7.0f, hoveredPopupId_ == "weather-location");
        drawAuroraCard(refBtn, 7.0f, hoveredPopupId_ == "weather-refresh");
        popupHits_.push_back({"weather-location", locBtn, -1, -1});
        popupHits_.push_back({"weather-refresh", refBtn, -1, -1});
        drawText(L"切换", fontSmallCenter_.Get(), locBtn, wFg);
        drawText(L"刷新", fontSmallCenter_.Get(), refBtn, wFg);

        const std::wstring cityLabel = weather_.city.empty() ? regName : weather_.city;
        drawText(cityLabel, fontWeatherCity_.Get(),
                 D2D1::RectF(inner.left + 2.0f, inner.top, locBtn.left - 8.0f, inner.top + 26.0f),
                 wFg);

        if (weather_.ok) {
            // Hero weather card
            const D2D1_RECT_F heroCard = D2D1::RectF(inner.left, inner.top + 34.0f, inner.right, inner.top + 104.0f);
            drawAuroraCard(heroCard, 14.5f);
            DrawWeatherGlyph(rt, heroCard.left + 34.0f, (heroCard.top + heroCard.bottom) * 0.5f, 40.0f, weather_.wmoCode, weather_.isDay);

            wchar_t tempBuf[24]{};
            swprintf_s(tempBuf, L"%d°", static_cast<int>(std::lround(weather_.tempC)));
            drawText(tempBuf, fontWeatherTemp_.Get(),
                     D2D1::RectF(heroCard.left + 62.0f, heroCard.top + 8.0f, heroCard.left + 150.0f, heroCard.bottom - 8.0f),
                     wFg);

            drawText(weather_.conditionText, fontWeatherCond_.Get(),
                     D2D1::RectF(heroCard.left + 144.0f, heroCard.top + 16.0f, heroCard.right - 12.0f, heroCard.top + 36.0f),
                     wFg);
            wchar_t hlBuf[40]{};
            swprintf_s(hlBuf, L"最高 %d° · 最低 %d°",
                       static_cast<int>(std::lround(weather_.tempMaxC)),
                       static_cast<int>(std::lround(weather_.tempMinC)));
            if (fontSub_) {
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawText(hlBuf, fontSub_.Get(),
                         D2D1::RectF(heroCard.left + 132.0f, heroCard.top + 36.0f, heroCard.right - 12.0f, heroCard.top + 54.0f),
                         wMuted);
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }

            // 3-column Bento metric cards (compactMetrics = true)
            const float mTop = heroCard.bottom + 9.0f;
            const float mH = 46.0f;
            const float mGap = 8.0f;
            const float mW = ((inner.right - inner.left) - mGap * 2.0f) / 3.0f;
            struct MetricItem { const wchar_t* label; wchar_t val[24]; };
            MetricItem metrics[3] = {
                {L"体感", {}},
                {L"湿度", {}},
                {L"风速", {}},
            };
            swprintf_s(metrics[0].val, L"%d°", static_cast<int>(std::lround(weather_.feelsLikeC)));
            swprintf_s(metrics[1].val, L"%d%%", weather_.humidity);
            swprintf_s(metrics[2].val, L"%.0fkm/h", weather_.windKmh);

            for (int m = 0; m < 3; ++m) {
                const float mx = inner.left + static_cast<float>(m) * (mW + mGap);
                const D2D1_RECT_F mc = D2D1::RectF(mx, mTop, mx + mW, mTop + mH);
                drawAuroraCard(mc, 12.0f);
                drawText(metrics[m].label, fontSmallCenter_.Get(),
                         D2D1::RectF(mc.left + 2.0f, mc.top + 5.0f, mc.right - 2.0f, mc.top + 21.0f),
                         wMuted);
                drawText(metrics[m].val, fontWeatherMetricVal_.Get(),
                         D2D1::RectF(mc.left + 2.0f, mc.top + 20.0f, mc.right - 2.0f, mc.bottom - 5.0f),
                         wFg);
            }

            // 5-day forecast card with Apple Weather temperature range gradient bars
            const D2D1_RECT_F fCard = D2D1::RectF(inner.left, mTop + mH + 9.0f, inner.right, inner.bottom - 20.0f);
            drawAuroraCard(fCard, 14.5f);
            drawText(L"未来 5 天预报", fontSub_.Get(),
                     D2D1::RectF(fCard.left + 12.0f, fCard.top + 7.0f, fCard.right - 12.0f, fCard.top + 25.0f),
                     wMuted);

            const size_t nDays = (std::min)(size_t{5}, weather_.daily.size());
            double allMin = 1e9;
            double allMax = -1e9;
            for (size_t i = 0; i < nDays; ++i) {
                allMin = (std::min)(allMin, weather_.daily[i].tempMinC);
                allMax = (std::max)(allMax, weather_.daily[i].tempMaxC);
            }
            const double span = (std::max)(1.0, allMax - allMin);

            // Gradient stops for Apple Weather temperature range capsule (#38BDF8 -> #FBBF24 -> #F97316)
            ComPtr<ID2D1GradientStopCollection> barStops;
            D2D1_GRADIENT_STOP tStops[3] = {
                {0.0f, Rgba(56, 189, 248, 1.0f)},
                {0.55f, Rgba(251, 191, 36, 1.0f)},
                {1.0f, Rgba(249, 115, 22, 1.0f)},
            };
            rt->CreateGradientStopCollection(tStops, 3, &barStops);

            const float fTop = fCard.top + 27.0f;
            const float fRowH = 29.0f;
            const float barLeft = fCard.left + 118.0f;
            const float barRight = fCard.right - 46.0f;
            const float barW = barRight - barLeft;

            for (size_t i = 0; i < nDays; ++i) {
                const auto& df = weather_.daily[i];
                const float ry = fTop + static_cast<float>(i) * fRowH;
                if (i > 0) {
                    brush_->SetColor(wSep);
                    rt->DrawLine(D2D1::Point2F(fCard.left + 12.0f, ry),
                                 D2D1::Point2F(fCard.right - 12.0f, ry), brush_.Get(), 0.75f);
                }
                drawText(df.dayLabel, fontBody_.Get(),
                         D2D1::RectF(fCard.left + 12.0f, ry, fCard.left + 58.0f, ry + fRowH),
                         (i == 0) ? wFg : wMuted);
                DrawWeatherGlyph(rt, fCard.left + 69.0f, ry + fRowH * 0.5f, 18.0f, df.wmoCode, true);

                wchar_t minBuf[16]{}, maxBuf[16]{};
                swprintf_s(minBuf, L"%d°", static_cast<int>(std::lround(df.tempMinC)));
                swprintf_s(maxBuf, L"%d°", static_cast<int>(std::lround(df.tempMaxC)));

                if (fontBody_) {
                    fontBody_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    drawText(minBuf, fontBody_.Get(),
                             D2D1::RectF(fCard.left + 84.0f, ry, barLeft - 7.0f, ry + fRowH),
                             wMuted);
                    fontBody_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }

                // Capsule track + gradient range fill
                const float barMidY = ry + fRowH * 0.5f;
                const float barH = 4.8f;
                const D2D1_RECT_F track = D2D1::RectF(barLeft, barMidY - barH * 0.5f, barRight, barMidY + barH * 0.5f);
                brush_->SetColor(Rgba(255, 255, 255, 0.22f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(track, barH * 0.5f, barH * 0.5f), brush_.Get());

                const double p0 = std::clamp((df.tempMinC - allMin) / span, 0.0, 1.0);
                const double p1 = std::clamp((df.tempMaxC - allMin) / span, 0.0, 1.0);
                const float segW = (std::max)(barW * 0.16f, static_cast<float>((p1 - p0) * barW));
                float segL = barLeft + static_cast<float>(p0 * barW);
                if (segL + segW > barRight) segL = barRight - segW;
                const D2D1_RECT_F fill = D2D1::RectF(segL, track.top, segL + segW, track.bottom);

                if (barStops) {
                    ComPtr<ID2D1LinearGradientBrush> tg;
                    if (SUCCEEDED(rt->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(segL, barMidY), D2D1::Point2F(segL + segW, barMidY)),
                            barStops.Get(), &tg))) {
                        rt->FillRoundedRectangle(D2D1::RoundedRect(fill, barH * 0.5f, barH * 0.5f), tg.Get());
                    }
                }

                drawText(maxBuf, fontBody_.Get(),
                         D2D1::RectF(barRight + 8.0f, ry, fCard.right - 10.0f, ry + fRowH),
                         wFg);
            }
        } else {
            const std::wstring msg = weather_.loading ? L"正在获取实时天气…" :
                (!weather_.errorText.empty() ? weather_.errorText : L"点击右上角刷新");
            drawText(msg, fontSmallCenter_.Get(),
                     D2D1::RectF(inner.left + 8.0f, inner.top + 120.0f, inner.right - 8.0f, inner.top + 180.0f),
                     wMuted);
        }

        if (fontMicroCenter_) {
            const std::wstring footer = std::wstring(L"Open-Meteo · ") +
                (weather_.isCustomLocation ? L"已手动指定地区" : L"已授权自动定位");
            drawText(footer, fontMicroCenter_.Get(),
                     D2D1::RectF(inner.left, inner.bottom - 16.0f, inner.right, inner.bottom),
                     wMuted);
        }
        return;
    }

    if (popup_ == MenuBarPopup::Volume) {
        const float pad = 14.0f;
        drawText(L"声音", fontTitle_.Get(), D2D1::RectF(pr.left + pad, pr.top + 12.0f, pr.left + 60.0f, pr.top + 34.0f), fg);
        const D2D1_RECT_F muteBtn = D2D1::RectF(pr.right - pad - 56.0f, pr.top + 12.0f, pr.right - pad, pr.top + 34.0f);
        wchar_t volTxt[32]{};
        if (volume_.muted) wcscpy_s(volTxt, L"已静音");
        else swprintf_s(volTxt, L"%d%%", volume_.volume);
        if (fontBody_) {
            fontBody_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            drawText(volTxt, fontBody_.Get(),
                     D2D1::RectF(pr.left + 62.0f, pr.top + 12.0f, muteBtn.left - 10.0f, pr.top + 34.0f),
                     volume_.muted ? Rgba(255, 59, 48, 0.92f) : muted);
            fontBody_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        DrawBentoCard(rt, muteBtn, 11.0f, volume_.muted || hoveredPopupId_ == "toggle-mute");
        popupHits_.push_back({"toggle-mute", muteBtn, -1});
        drawText(volume_.muted ? L"已静音" : L"静音", fontSmallCenter_.Get(), muteBtn, volume_.muted ? appleBlue : fg);

        lastSliderRect_ = D2D1::RectF(pr.left + pad, pr.top + 48.0f, pr.right - pad, pr.top + 72.0f);
        DrawCapsuleSlider(rt, lastSliderRect_, volume_.volume, volume_.muted);

        brush_->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(pr.left + pad, pr.top + 88.0f), D2D1::Point2F(pr.right - pad, pr.top + 88.0f), brush_.Get(), 1.0f);
        const D2D1_RECT_F setRow = D2D1::RectF(pr.left + 8.0f, pr.top + 96.0f, pr.right - 8.0f, pr.bottom - 10.0f);
        popupHits_.push_back({"open-sound-settings", setRow, -1});
        if (hoveredPopupId_ == "open-sound-settings") {
            brush_->SetColor(hoverBg);
            rt->FillRoundedRectangle(D2D1::RoundedRect(setRow, 8.0f, 8.0f), brush_.Get());
        }
        drawText(L"声音设置…", fontBody_.Get(), D2D1::RectF(setRow.left + 10.0f, setRow.top, setRow.right - 10.0f, setRow.bottom), fg);
        return;
    }

    if (popup_ == MenuBarPopup::Battery) {
        const float pad = 14.0f;
        drawText(L"电池", fontTitle_.Get(), D2D1::RectF(pr.left + pad, pr.top + 12.0f, pr.left + 100.0f, pr.top + 34.0f), fg);
        wchar_t pctBuf[32]{};
        swprintf_s(pctBuf, L"%d%%", battery_.percent);
        drawText(pctBuf, fontBigPct_.Get(), D2D1::RectF(pr.right - pad - 90.0f, pr.top + 8.0f, pr.right - pad, pr.top + 40.0f), fg);
        drawText(battery_.charging ? L"电源适配器供电 · 正在充电" : (battery_.acOnline ? L"电源适配器供电" : L"正在使用电池"),
                 fontSub_.Get(), D2D1::RectF(pr.left + pad, pr.top + 38.0f, pr.right - pad, pr.top + 56.0f), muted);

        // 3-segment macOS power mode picker
        const float segTop = pr.top + 66.0f;
        const float segW = (pr.right - pr.left - pad * 2.0f) / 3.0f;
        const D2D1_RECT_F segBg = D2D1::RectF(pr.left + pad, segTop, pr.right - pad, segTop + 34.0f);
        DrawBentoCard(rt, segBg, 10.0f);
        struct Plan { const char* id; const char* key; const wchar_t* label; };
        const Plan plans[3] = {
            {"plan-saver", "saver", L"节能"},
            {"plan-balanced", "balanced", L"平衡"},
            {"plan-performance", "performance", L"高性能"},
        };
        for (int i = 0; i < 3; ++i) {
            const D2D1_RECT_F btn = D2D1::RectF(segBg.left + 3.0f + i * segW, segBg.top + 3.0f,
                                                segBg.left + (i + 1) * segW - 3.0f, segBg.bottom - 3.0f);
            popupHits_.push_back({plans[i].id, btn, -1});
            const bool active = (battery_.powerPlan == plans[i].key);
            if (active) {
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.22f) : D2D1::ColorF(1, 1, 1, 0.96f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(btn, 7.0f, 7.0f), brush_.Get());
            } else if (hoveredPopupId_ == plans[i].id) {
                brush_->SetColor(hoverBg);
                rt->FillRoundedRectangle(D2D1::RoundedRect(btn, 7.0f, 7.0f), brush_.Get());
            }
            drawText(plans[i].label, fontSmallCenter_.Get(), btn, active ? fg : muted);
        }

        brush_->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(pr.left + pad, pr.top + 116.0f), D2D1::Point2F(pr.right - pad, pr.top + 116.0f), brush_.Get(), 1.0f);
        const D2D1_RECT_F setRow = D2D1::RectF(pr.left + 8.0f, pr.top + 124.0f, pr.right - 8.0f, pr.bottom - 10.0f);
        popupHits_.push_back({"open-power-settings", setRow, -1});
        if (hoveredPopupId_ == "open-power-settings") {
            brush_->SetColor(hoverBg);
            rt->FillRoundedRectangle(D2D1::RoundedRect(setRow, 8.0f, 8.0f), brush_.Get());
        }
        drawText(L"电池与电源设置…", fontBody_.Get(), D2D1::RectF(setRow.left + 10.0f, setRow.top, setRow.right - 10.0f, setRow.bottom), fg);
        return;
    }

    if (popup_ == MenuBarPopup::Network) {
        const float pad = 14.0f;

        // Desktop PC without Wi-Fi hardware: keep clean compact Ethernet card.
        if (!network_.hasWifiHardware) {
            const float cx = pr.left + pad + 16.0f;
            const float cy = pr.top + 38.0f;
            DrawCircleBadge(rt, cx, cy, 16.0f, network_.connected ? appleBlue : offBadge);
            DrawEthernetGlyph(rt, cx, cy, 15.0f, D2D1::ColorF(1, 1, 1, 1));

            drawText(network_.connected ? L"以太网已连接" : L"网络未连接",
                     fontTitle_.Get(), D2D1::RectF(pr.left + 58.0f, pr.top + 18.0f, pr.right - pad, pr.top + 40.0f), fg);
            drawText(network_.adapterName.empty() ? L"未检测到 Wi-Fi 网卡" : network_.adapterName,
                     fontSub_.Get(), D2D1::RectF(pr.left + 58.0f, pr.top + 38.0f, pr.right - pad, pr.top + 56.0f), muted);

            const D2D1_RECT_F ipCard = D2D1::RectF(pr.left + pad, pr.top + 66.0f, pr.right - pad, pr.top + 96.0f);
            DrawBentoCard(rt, ipCard, 9.0f);
            drawText(L"IPv4 地址", fontSub_.Get(), D2D1::RectF(ipCard.left + 10.0f, ipCard.top, ipCard.left + 90.0f, ipCard.bottom), muted);
            drawText(network_.ipv4.empty() ? L"—" : network_.ipv4, fontBody_.Get(),
                     D2D1::RectF(ipCard.left + 84.0f, ipCard.top, ipCard.right - 10.0f, ipCard.bottom), fg);

            brush_->SetColor(sepCol);
            rt->DrawLine(D2D1::Point2F(pr.left + pad, pr.top + 106.0f), D2D1::Point2F(pr.right - pad, pr.top + 106.0f), brush_.Get(), 1.0f);
            const D2D1_RECT_F setRow = D2D1::RectF(pr.left + 8.0f, pr.top + 112.0f, pr.right - 8.0f, pr.bottom - 8.0f);
            popupHits_.push_back({"open-net-settings", setRow, -1, -1});
            if (hoveredPopupId_ == "open-net-settings") {
                brush_->SetColor(hoverBg);
                rt->FillRoundedRectangle(D2D1::RoundedRect(setRow, 8.0f, 8.0f), brush_.Get());
            }
            drawText(L"网络设置…", fontBody_.Get(), D2D1::RectF(setRow.left + 10.0f, setRow.top, setRow.right - 10.0f, setRow.bottom), fg);
            return;
        }

        // Laptop / PC WITH Wi-Fi hardware: full macOS Wi-Fi & Network panel!
        float curY = pr.top + 10.0f;
        drawText(L"Wi-Fi", fontTitle_.Get(), D2D1::RectF(pr.left + pad, curY, pr.left + 90.0f, curY + 26.0f), fg);

        // Rescan pill button
        if (network_.wifiRadioOn) {
            const D2D1_RECT_F scanBtn = D2D1::RectF(pr.right - pad - 96.0f, curY + 2.0f, pr.right - pad - 50.0f, curY + 24.0f);
            DrawBentoCard(rt, scanBtn, 7.0f, hoveredPopupId_ == "wifi-rescan");
            popupHits_.push_back({"wifi-rescan", scanBtn, -1, -1});
            drawText(L"刷新", fontSmallCenter_.Get(), scanBtn, fg);
        }

        // macOS capsule toggle switch
        const D2D1_RECT_F swRect = D2D1::RectF(pr.right - pad - 42.0f, curY + 2.0f, pr.right - pad, curY + 24.0f);
        DrawToggleSwitch(rt, swRect, network_.wifiRadioOn);
        popupHits_.push_back({"wifi-toggle", swRect, -1, -1});
        curY += 34.0f;

        // Compact Ethernet status strip (when cable is plugged in alongside Wi-Fi!)
        if (network_.ethernetConnected) {
            const D2D1_RECT_F ethCard = D2D1::RectF(pr.left + pad, curY, pr.right - pad, curY + 36.0f);
            DrawBentoCard(rt, ethCard, 10.0f, false);
            DrawCircleBadge(rt, ethCard.left + 19.0f, (ethCard.top + ethCard.bottom) * 0.5f, 11.0f, Rgba(52, 199, 89, 1.0f));
            DrawEthernetGlyph(rt, ethCard.left + 19.0f, (ethCard.top + ethCard.bottom) * 0.5f, 11.0f, D2D1::ColorF(1, 1, 1, 1));
            drawText(L"以太网已连接", fontBody_.Get(),
                     D2D1::RectF(ethCard.left + 38.0f, ethCard.top, ethCard.left + 138.0f, ethCard.bottom), fg);
            if (fontSub_ && !network_.ethernetIpv4.empty()) {
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawText(network_.ethernetIpv4, fontSub_.Get(),
                         D2D1::RectF(ethCard.left + 130.0f, ethCard.top, ethCard.right - 10.0f, ethCard.bottom), muted);
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
            curY += 44.0f;
        }

        // Connected Wi-Fi card
        if (network_.wifiRadioOn && network_.wifiConnected) {
            const D2D1_RECT_F curCard = D2D1::RectF(pr.left + pad, curY, pr.right - pad, curY + 46.0f);
            DrawBentoCard(rt, curCard, 11.0f, true);
            const int bars = network_.wifiSignal >= 66 ? 3 : (network_.wifiSignal >= 33 ? 2 : 1);
            DrawCircleBadge(rt, curCard.left + 21.0f, (curCard.top + curCard.bottom) * 0.5f, 13.0f, appleBlue);
            DrawWifiGlyph(rt, curCard.left + 21.0f, (curCard.top + curCard.bottom) * 0.5f, 12.0f, D2D1::ColorF(1, 1, 1, 1), true, bars);
            drawText(network_.wifiSsid.empty() ? L"Wi-Fi" : network_.wifiSsid, fontBody_.Get(),
                     D2D1::RectF(curCard.left + 42.0f, curCard.top + 5.0f, curCard.right - 64.0f, curCard.top + 25.0f), fg);
            const std::wstring sigTxt = std::wstring(L"已连接 · ") + SystemStatus::WifiSignalLabel(network_.wifiSignal);
            drawText(sigTxt, fontSub_.Get(),
                     D2D1::RectF(curCard.left + 42.0f, curCard.top + 23.0f, curCard.right - 64.0f, curCard.bottom - 4.0f), muted);

            const D2D1_RECT_F discBtn = D2D1::RectF(curCard.right - 56.0f, curCard.top + 11.0f, curCard.right - 8.0f, curCard.bottom - 11.0f);
            DrawBentoCard(rt, discBtn, 7.0f, hoveredPopupId_ == "wifi-disconnect");
            popupHits_.push_back({"wifi-disconnect", discBtn, -1, -1});
            popupHits_.push_back({"wifi-connected-card", curCard, -1, -1});
            drawText(L"断开", fontSmallCenter_.Get(), discBtn, fg);
            curY += 54.0f;
        }

        // Nearby Wi-Fi list
        if (network_.wifiRadioOn) {
            drawText(L"附近网络", fontSub_.Get(), D2D1::RectF(pr.left + pad, curY, pr.left + 120.0f, curY + 22.0f), muted);
            if (!wifiStatusText_.empty() && fontSub_) {
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                drawText(wifiStatusText_, fontSub_.Get(), D2D1::RectF(pr.left + 120.0f, curY, pr.right - pad, curY + 22.0f), appleBlue);
                fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
            curY += 24.0f;

            int shown = 0;
            for (int i = 0; i < static_cast<int>(wifiNetworks_.size()) && shown < 6; ++i) {
                const auto& wn = wifiNetworks_[static_cast<size_t>(i)];
                if (wn.connected) continue;

                const D2D1_RECT_F row = D2D1::RectF(pr.left + 8.0f, curY, pr.right - 8.0f, curY + 32.0f);
                const std::string hitId = "wifi-" + std::to_string(i);
                popupHits_.push_back({hitId, row, -1, i});
                if (hoveredPopupId_ == hitId) {
                    brush_->SetColor(hoverBg);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(row, 8.0f, 8.0f), brush_.Get());
                }

                const int bars = wn.signalQuality >= 66 ? 3 : (wn.signalQuality >= 33 ? 2 : 1);
                DrawCircleBadge(rt, row.left + 20.0f, (row.top + row.bottom) * 0.5f, 11.0f, offBadge);
                DrawWifiGlyph(rt, row.left + 20.0f, (row.top + row.bottom) * 0.5f, 11.0f, fg, true, bars);

                const float rightReserve = (wn.hasProfile ? 52.0f : 12.0f) + (wn.secured ? 18.0f : 0.0f);
                drawText(wn.ssid, fontBody_.Get(),
                         D2D1::RectF(row.left + 38.0f, row.top, row.right - rightReserve, row.bottom), fg);

                if (wn.hasProfile && fontSub_) {
                    fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    drawText(L"已保存", fontSub_.Get(),
                             D2D1::RectF(row.right - 66.0f, row.top, row.right - (wn.secured ? 24.0f : 8.0f), row.bottom), muted);
                    fontSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }
                if (wn.secured) {
                    DrawLockGlyph(rt, row.right - 14.0f, (row.top + row.bottom) * 0.5f, muted);
                }

                curY += 34.0f;
                ++shown;
            }
            if (shown == 0) {
                drawText(L"未发现其他 Wi-Fi 网络", fontSub_.Get(),
                         D2D1::RectF(pr.left + pad, curY, pr.right - pad, curY + 26.0f), muted);
                curY += 30.0f;
            }
        } else {
            drawText(L"Wi-Fi 已关闭", fontSub_.Get(),
                     D2D1::RectF(pr.left + pad, curY + 4.0f, pr.right - pad, curY + 30.0f), muted);
            curY += 36.0f;
        }

        brush_->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(pr.left + pad, pr.bottom - 40.0f), D2D1::Point2F(pr.right - pad, pr.bottom - 40.0f), brush_.Get(), 1.0f);
        const D2D1_RECT_F setRow = D2D1::RectF(pr.left + 8.0f, pr.bottom - 35.0f, pr.right - 8.0f, pr.bottom - 6.0f);
        popupHits_.push_back({"open-net-settings", setRow, -1, -1});
        if (hoveredPopupId_ == "open-net-settings") {
            brush_->SetColor(hoverBg);
            rt->FillRoundedRectangle(D2D1::RoundedRect(setRow, 8.0f, 8.0f), brush_.Get());
        }
        drawText(L"Wi-Fi 设置…", fontBody_.Get(), D2D1::RectF(setRow.left + 10.0f, setRow.top, setRow.right - 10.0f, setRow.bottom), fg);
    }
}

bool MenuBarWindow::RenderFrame(bool updateWindow) {
    if (!surface_.RenderTarget()) return false;
    EnsureResources();

    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return false;

    const float winW = static_cast<float>(surface_.Width()) / surface_.Scale();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    // 100% uniform frosted top bar across Desktop and ALL applications (consistent visual identity).
    brush_->SetColor(isDark_ ? Rgba(24, 27, 36, 0.88f) : Rgba(246, 248, 252, 0.90f));
    rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, winW, kBarHeightDip), brush_.Get());
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawLine(D2D1::Point2F(0.0f, kBarHeightDip - 0.5f), D2D1::Point2F(winW, kBarHeightDip - 0.5f), brush_.Get(), 1.0f);

    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(17, 24, 39, 0.96f);
    const D2D1_COLOR_F hoverBg = isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(15, 23, 42, 0.08f);
    const D2D1_COLOR_F activeBg = isDark_ ? Rgba(255, 255, 255, 0.20f) : Rgba(15, 23, 42, 0.13f);

    // Left: Active app name (offset to leave breathing room for top-left power icon).
    if (fontBarBold_ && !activeAppName_.empty()) {
        brush_->SetColor(fg);
        rt->DrawTextW(activeAppName_.c_str(), static_cast<UINT32>(activeAppName_.size()),
                      fontBarBold_.Get(),
                      D2D1::RectF(44.0f, 0.0f, 340.0f, kBarHeightDip),
                      brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // Right: Tray, IME, Network, Battery, Volume, Control Center, Clock, Show Desktop.
    BuildBarHitLayout(winW);
    for (const auto& h : barHits_) {
        const bool isActive =
            (h.id == "power" && popup_ == MenuBarPopup::Power) ||
            (h.id == "tray" && popup_ == MenuBarPopup::Tray) ||
            (h.id == "network" && popup_ == MenuBarPopup::Network) ||
            (h.id == "battery" && popup_ == MenuBarPopup::Battery) ||
            (h.id == "volume" && popup_ == MenuBarPopup::Volume) ||
            (h.id == "notif" && popup_ == MenuBarPopup::Notifications) ||
            (h.id == "control" && popup_ == MenuBarPopup::ControlCenter) ||
            (h.id == "clock" && popup_ == MenuBarPopup::Clock) ||
            (h.id == "weather" && popup_ == MenuBarPopup::Weather);
        if (isActive || hoveredBarId_ == h.id) {
            brush_->SetColor(isActive ? activeBg : hoverBg);
            rt->FillRoundedRectangle(D2D1::RoundedRect(h.rect, 6.0f, 6.0f), brush_.Get());
        }

        const float cx = (h.rect.left + h.rect.right) * 0.5f;
        const float cy = (h.rect.top + h.rect.bottom) * 0.5f;

        if (h.id == "power") {
            DrawPowerGlyph(rt, cx, cy, 13.5f, fg);
        } else if (h.id == "tray") {
            DrawTrayChevron(rt, cx, cy, fg);
        } else if (h.id == "ime") {
            const D2D1_RECT_F box = D2D1::RectF(cx - 8.5f, cy - 8.0f, cx + 8.5f, cy + 8.0f);
            brush_->SetColor(D2D1::ColorF(fg.r, fg.g, fg.b, 0.85f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 3.8f, 3.8f), brush_.Get(), 1.25f);
            if (fontIme_) {
                brush_->SetColor(fg);
                rt->DrawTextW(ime_.label.c_str(), static_cast<UINT32>(ime_.label.size()), fontIme_.Get(), box, brush_.Get());
            }
        } else if (h.id == "network") {
            if (network_.wifiConnected) {
                const int bars = network_.wifiSignal >= 66 ? 3 : (network_.wifiSignal >= 33 ? 2 : 1);
                DrawWifiGlyph(rt, cx, cy, 14.0f, fg, true, bars);
            } else if (network_.ethernetConnected) {
                DrawEthernetGlyph(rt, cx, cy, 14.0f, fg);
            } else if (network_.hasWifiHardware) {
                DrawWifiGlyph(rt, cx, cy, 14.0f, fg, network_.wifiRadioOn, network_.wifiRadioOn ? 2 : 0);
            } else {
                DrawEthernetGlyph(rt, cx, cy, 14.0f, D2D1::ColorF(fg.r, fg.g, fg.b, 0.45f));
            }
        } else if (h.id == "battery") {
            wchar_t pct[16]{};
            swprintf_s(pct, L"%d%%", battery_.percent);
            if (fontBar_) {
                brush_->SetColor(fg);
                rt->DrawTextW(pct, static_cast<UINT32>(wcslen(pct)), fontBar_.Get(),
                              D2D1::RectF(h.rect.left + 4.0f, 0.0f, h.rect.left + 36.0f, kBarHeightDip), brush_.Get());
            }
            DrawBatteryGlyph(rt, h.rect.right - 26.0f, cy - 5.2f, 20.0f, 10.4f, battery_.percent, battery_.charging, fg);
        } else if (h.id == "volume") {
            DrawVolumeGlyph(rt, cx, cy, 15.0f, volume_.volume, volume_.muted, fg);
        } else if (h.id == "notif") {
            const float bellCx = notifUnreadCount_ > 0 ? (h.rect.left + 11.0f) : cx;
            const D2D1_COLOR_F bellCol = notifDnd_ ? D2D1::ColorF(fg.r, fg.g, fg.b, 0.62f) : fg;
            DrawBellGlyph(rt, bellCx, cy, 13.5f, bellCol);
            if (notifDnd_) {
                brush_->SetColor(bellCol);
                rt->DrawLine(D2D1::Point2F(bellCx - 5.8f, cy - 5.5f),
                             D2D1::Point2F(bellCx + 5.8f, cy + 5.5f),
                             brush_.Get(), 1.35f);
            }
            if (notifUnreadCount_ > 0) {
                const std::wstring uStr = notifUnreadCount_ > 99 ? L"99+" : std::to_wstring(notifUnreadCount_);
                const float pw = notifUnreadCount_ > 99 ? 22.0f : (notifUnreadCount_ > 9 ? 18.0f : 14.0f);
                const D2D1_RECT_F badgeRc = D2D1::RectF(h.rect.right - pw - 2.0f, cy - 7.0f, h.rect.right - 2.0f, cy + 7.0f);
                brush_->SetColor(notifDnd_ ? Rgba(88, 86, 214, 0.92f) : Rgba(255, 59, 48, 1.0f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 7.0f, 7.0f), brush_.Get());
                if (fontMicroCenter_) {
                    brush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
                    rt->DrawTextW(uStr.c_str(), static_cast<UINT32>(uStr.size()), fontMicroCenter_.Get(), badgeRc, brush_.Get());
                }
            }
        } else if (h.id == "control") {
            DrawControlCenterGlyph(rt, cx, cy, fg);
        } else if (h.id == "weather") {
            DrawWeatherGlyph(rt, h.rect.left + 13.0f, cy, 14.0f, weather_.ok ? weather_.wmoCode : 2, weather_.ok ? weather_.isDay : true);
            std::wstring pillTxt = L"天气";
            if (weather_.ok) {
                wchar_t tBuf[16]{};
                swprintf_s(tBuf, L"%d°", static_cast<int>(std::lround(weather_.tempC)));
                pillTxt = tBuf;
            }
            if (fontBar_) {
                brush_->SetColor(fg);
                rt->DrawTextW(pillTxt.c_str(), static_cast<UINT32>(pillTxt.size()), fontBar_.Get(),
                              D2D1::RectF(h.rect.left + 23.0f, 0.0f, h.rect.right - 3.0f, kBarHeightDip), brush_.Get());
            }
        } else if (h.id == "clock") {
            if (fontBar_ && !clockText_.empty()) {
                brush_->SetColor(fg);
                rt->DrawTextW(clockText_.c_str(), static_cast<UINT32>(clockText_.size()), fontBar_.Get(),
                              D2D1::RectF(h.rect.left + 6.0f, 0.0f, h.rect.right - 4.0f, kBarHeightDip), brush_.Get());
            }
        } else if (h.id == "desktop") {
            DrawDesktopGlyph(rt, cx, cy, fg, SystemStatus::Instance().IsDesktopShown());
        }
    }

    DrawPopup(rt, winW);

    const HRESULT hr = surface_.EndDrawAndPresent(updateWindow);
    return SUCCEEDED(hr);
}

bool MenuBarWindow::RenderPreview(MenuBarPopup popup, bool forceDark, const std::wstring& pngPath) {
    isDark_ = forceDark;
    popup_ = popup;
    activeAppName_ = L"Google Chrome";
    RefreshSystemSnapshot(popup == MenuBarPopup::Tray);
    if (popup == MenuBarPopup::Network && network_.hasWifiHardware && network_.wifiRadioOn) {
        wifiNetworks_ = SystemStatus::Instance().ListWifiNetworks(false);
    }
    if (popup == MenuBarPopup::Clock) {
        std::time_t now = std::time(nullptr);
        std::tm tmLocal{};
        localtime_s(&tmLocal, &now);
        calViewYear_ = tmLocal.tm_year + 1900;
        calViewMonth_ = tmLocal.tm_mon + 1;
        weather_ = CalendarWeather::Instance().GetCachedWeather();
    }
    if (popup == MenuBarPopup::Notifications) {
        recentNotifs_ = NotificationCenter::Instance().RecentNotifications(30);
        notifUnreadCount_ = NotificationCenter::Instance().TotalUnreadCount();
        notifDnd_ = NotificationCenter::Instance().IsDoNotDisturb();
        notifScrollY_ = 0.0f;
        if (recentNotifs_.empty()) {
            const auto now = std::chrono::system_clock::now();
            const std::wstring qqExe = NotificationCenter::Instance().ResolveAppExePath(L"qq");
            auto makeSample = [&](uint64_t id, const wchar_t* app, const wchar_t* stem,
                                  const wchar_t* title, const wchar_t* body, bool unread, int minsAgo) {
                AppNotification n;
                n.id = id;
                n.appName = app;
                n.exeStem = stem;
                n.title = title;
                n.body = body;
                n.unread = unread;
                n.timestamp = now - std::chrono::minutes(minsAgo);
                if (wcscmp(stem, L"qq") == 0) n.appExePath = qqExe;
                NotificationCenter::PreloadIconPixels(n);
                return n;
            };
            recentNotifs_ = {
                makeSample(1, L"QQ", L"qq", L"W.", L"晚上一起开黑吗？", true, 0),
                makeSample(2, L"QQ", L"qq", L"研发协作群", L"最新构建已验证通过，准备发版。", true, 4),
                makeSample(3, L"QQ", L"qq", L"新邮件来自 uSMART盈立证券", L"【2026年度回顾】「盈」接机遇「立」新高度", true, 9),
                makeSample(4, L"系统通知", L"system", L"DeskGrid", L"已接管 Windows 10 原生弹窗，通知中心已就绪。", false, 18),
                makeSample(5, L"微信", L"wechat", L"工作号", L"周报模板已经发到群里了。", false, 25),
                makeSample(6, L"飞书", L"feishu", L"日程提醒", L"15:00 产品评审会即将开始。", false, 42),
                makeSample(7, L"系统通知", L"system", L"DeskGrid", L"滚轮可浏览更多历史通知消息。", false, 65),
            };
            notifUnreadCount_ = 3;
        }
    }
    if (popup == MenuBarPopup::Weather) {
        weather_ = CalendarWeather::Instance().GetCachedWeather();
        if (!weather_.ok && weather_.locationMode != LocationMode::Unset) {
            weather_.ok = true;
            weather_.isDay = true;
            weather_.wmoCode = 2;
            weather_.city = L"上海";
            weather_.tempC = 13.0;
            weather_.feelsLikeC = 11.0;
            weather_.tempMaxC = 15.0;
            weather_.tempMinC = 8.0;
            weather_.humidity = 58;
            weather_.windKmh = 12.0;
            weather_.conditionText = L"晴间多云";
            weather_.daily = {
                {L"今天", 2, 8.0, 15.0},
                {L"周六", 0, 7.0, 16.0},
                {L"周日", 3, 9.0, 14.0},
                {L"周一", 61, 6.0, 11.0},
                {L"周二", 2, 5.0, 13.0},
            };
        }
    }
    UpdateWindowBounds();
    const bool ok = RenderFrame(false);
    if (!ok) return false;
    return SUCCEEDED(surface_.SavePng(pngPath));
}

} // namespace dg
