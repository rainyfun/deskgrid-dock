#include "ui/settings_window.h"

#include <Psapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app/config_store.h"
#include "sys/app_launcher.h"
#include "sys/file_index.h"
#include "sys/update_checker.h"

using Microsoft::WRL::ComPtr;

namespace dg {

namespace {

inline D2D1_COLOR_F Rgba(int r, int g, int b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

void FillGradRect(
    ID2D1DCRenderTarget* rt,
    const D2D1_RECT_F& rc,
    float radius,
    D2D1_COLOR_F c0,
    D2D1_COLOR_F c1,
    bool diagonal = true) {
    D2D1_GRADIENT_STOP stops[2] = {{0.0f, c0}, {1.0f, c1}};
    ComPtr<ID2D1GradientStopCollection> sc;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, &sc)) || !sc) return;
    ComPtr<ID2D1LinearGradientBrush> gb;
    const D2D1_POINT_2F p0 = D2D1::Point2F(rc.left, rc.top);
    const D2D1_POINT_2F p1 = diagonal ? D2D1::Point2F(rc.right, rc.bottom) : D2D1::Point2F(rc.left, rc.bottom);
    if (SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), sc.Get(), &gb)) && gb) {
        if (radius > 0.0f) rt->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), gb.Get());
        else rt->FillRectangle(rc, gb.Get());
    }
}

const wchar_t* TabLabel(SettingsTab t) {
    switch (t) {
        case SettingsTab::Appearance: return L"外观";
        case SettingsTab::Dock:       return L"Dock 栏";
        case SettingsTab::Bars:       return L"顶栏与任务栏";
        case SettingsTab::Widgets:    return L"卡片组件";
        case SettingsTab::System:     return L"系统与启动";
        case SettingsTab::Shortcuts:  return L"快捷操作";
        case SettingsTab::SearchIndex:return L"搜索索引";
        case SettingsTab::About:      return L"关于";
    }
    return L"设置";
}

const wchar_t* NewWindowTriggerLabel(const std::string& trigger) {
    if (trigger == "middle") return L"仅鼠标中键";
    if (trigger == "shift")  return L"仅 Shift+左键";
    if (trigger == "ctrl")   return L"Ctrl+左键";
    if (trigger == "off")    return L"已关闭";
    return L"中键 / Shift+左键";
}

std::string FormatCapturedHotkey(UINT vk) {
    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt   = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    if (!ctrl && !alt && !shift) return "";

    std::string key;
    if (vk >= 'A' && vk <= 'Z') {
        key.push_back(static_cast<char>(vk));
    } else if (vk >= '0' && vk <= '9') {
        key.push_back(static_cast<char>(vk));
    } else if (vk >= VK_F1 && vk <= VK_F12) {
        key = "F" + std::to_string(vk - VK_F1 + 1);
    } else {
        switch (vk) {
            case VK_OEM_COMMA:  key = ","; break;
            case VK_OEM_PERIOD: key = "."; break;
            case VK_OEM_2:      key = "/"; break;
            case VK_OEM_1:      key = ";"; break;
            case VK_OEM_MINUS:  key = "-"; break;
            case VK_OEM_PLUS:   key = "="; break;
            case VK_SPACE:      key = "Space"; break;
            case VK_TAB:        key = "Tab"; break;
            default: return "";
        }
    }

    std::string out;
    if (ctrl)  out += "Ctrl+";
    if (alt)   out += "Alt+";
    if (shift) out += "Shift+";
    out += key;
    return out;
}

double QueryOwnPrivateMB() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
    }
    return 20.0;
}

} // namespace

SettingsWindow::SettingsWindow(D2DContext& ctx)
    : ctx_(ctx) {}

SettingsWindow::~SettingsWindow() {
    Destroy();
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void SettingsWindow::ShowOrFocus(
    HINSTANCE hInstance,
    const AppSettings& settings,
    bool isDark,
    SettingsCallbacks callbacks) {
    hInstance_ = hInstance;
    settings_ = settings;
    isDark_ = isDark;
    callbacks_ = std::move(callbacks);

    POINT cur{};
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }

    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const int pxW = static_cast<int>(std::ceil((kWinW + kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((kWinH + kPad * 2.0f) * scale));
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - pxW) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - pxH) / 2;

    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_SettingsWindow",
                L"DeskGrid 设置",
                x, y, pxW, pxH,
                WS_EX_TOPMOST,
                &SettingsWindow::WndProc,
                this))) {
            return;
        }
        created_ = true;
    } else if (!visible_) {
        if (hasCustomPosition_) {
            const int minX = mi.rcWork.left;
            const int maxX = (std::max)(minX, static_cast<int>(mi.rcWork.right) - pxW);
            const int minY = mi.rcWork.top;
            const int maxY = (std::max)(minY, static_cast<int>(mi.rcWork.bottom) - pxH);
            const int clampedX = std::clamp(surface_.X(), minX, maxX);
            const int clampedY = std::clamp(surface_.Y(), minY, maxY);
            surface_.SetBounds(clampedX, clampedY, pxW, pxH);
        } else {
            surface_.SetBounds(x, y, pxW, pxH);
        }
    }

    if (!visible_) {
        activeTab_ = SettingsTab::Appearance;
        recordingHotkey_ = HitKind::None;
    }
    fixedDrives_ = FileIndex::EnumerateFixedDrives();
    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    Render(true);
    surface_.Show(SW_SHOW);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(surface_.Handle());
    SetForegroundWindow(surface_.Handle());
    SetFocus(surface_.Handle());
    visible_ = true;
}

void SettingsWindow::UpdateTheme(bool isDark) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (visible_ && created_) Render(true);
}

void SettingsWindow::UpdateSettingsSnapshot(const AppSettings& settings) {
    settings_ = settings;
    if (visible_ && created_) Render(true);
}

void SettingsWindow::ShowToast(bool success, const std::wstring& title, const std::wstring& detail) {
    toastSuccess_ = success;
    toastTitle_ = title;
    toastDetail_ = detail;
    toastVisible_ = true;
    if (created_ && surface_.Handle()) {
        SetTimer(surface_.Handle(), kTimerToast, 3200, nullptr);
        if (visible_) Render(true);
    }
}

void SettingsWindow::Hide() {
    if (!created_ || !visible_) return;
    draggingSlider_ = HitKind::None;
    recordingHotkey_ = HitKind::None;
    toastVisible_ = false;
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerIndexRefresh);
        KillTimer(surface_.Handle(), kTimerToast);
    }
    if (GetCapture() == surface_.Handle()) ReleaseCapture();
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
    ReleaseResources();
    surface_.ReleaseTransientBuffers();
    HeapCompact(GetProcessHeap(), 0);
}

void SettingsWindow::Destroy() {
    visible_ = false;
    toastVisible_ = false;
    draggingSlider_ = HitKind::None;
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerIndexRefresh);
        KillTimer(surface_.Handle(), kTimerToast);
    }
    ReleaseResources();
    if (created_) {
        surface_.Destroy();
        created_ = false;
    }
}

bool SettingsWindow::RenderPreview(
    HINSTANCE hInstance,
    const AppSettings& settings,
    SettingsTab tab,
    bool isDark,
    const std::wstring& pngPath) {
    hInstance_ = hInstance;
    settings_ = settings;
    activeTab_ = tab;
    isDark_ = isDark;
    fixedDrives_ = FileIndex::EnumerateFixedDrives();
    if (fixedDrives_.empty()) {
        fixedDrives_ = {L"C", L"D", L"E"};
    }

    const UINT dpi = 96;
    const int pxW = static_cast<int>(kWinW + kPad * 2.0f);
    const int pxH = static_cast<int>(kWinH + kPad * 2.0f);
    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_SettingsPreview",
                L"DeskGrid 设置预览",
                -32000, -32000, pxW, pxH,
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                &SettingsWindow::WndProc,
                this))) {
            return false;
        }
        created_ = true;
    }
    surface_.SetDpi(static_cast<float>(dpi));
    Render(false);
    const bool ok = SUCCEEDED(surface_.SavePng(pngPath));
    Destroy();
    return ok;
}

void SettingsWindow::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!rt || !dw) return;
    if (!brush_) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);

    auto mk = [&](ComPtr<IDWriteTextFormat>& out, const wchar_t* face, float sz,
                  DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha, bool ellipsis = false) {
        if (out) return;
        dw->CreateTextFormat(face, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
        if (out) {
            out->SetTextAlignment(ha);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (ellipsis) {
                DWRITE_TRIMMING trim{};
                trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(out.Get(), &ell)) && ell) {
                    out->SetTrimming(&trim, ell.Get());
                }
            }
        }
    };

    mk(fontBrand_, L"Segoe UI", 13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontBrandSub_, L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontNav_, L"Segoe UI", 13.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontNavBold_, L"Segoe UI", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontHeading_, L"Segoe UI", 16.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontSection_, L"Segoe UI", 11.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontRowTitle_, L"Segoe UI", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontRowSub_, L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    if (!fontWrapSub_) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"zh-CN", &fontWrapSub_);
        if (fontWrapSub_) {
            fontWrapSub_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            fontWrapSub_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fontWrapSub_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
    }
    mk(fontCenter_, L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontCenterBold_, L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontValueRight_, L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
    mk(fontBadge_, L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontMono_, L"Consolas", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    mk(fontHeroTitle_, L"Segoe UI", 16.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontClose_, L"Segoe UI", 15.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void SettingsWindow::ReleaseResources() {
    brush_.Reset();
    fontBrand_.Reset();
    fontBrandSub_.Reset();
    fontNav_.Reset();
    fontNavBold_.Reset();
    fontHeading_.Reset();
    fontSection_.Reset();
    fontRowTitle_.Reset();
    fontRowSub_.Reset();
    fontWrapSub_.Reset();
    fontCenter_.Reset();
    fontCenterBold_.Reset();
    fontValueRight_.Reset();
    fontBadge_.Reset();
    fontMono_.Reset();
    fontHeroTitle_.Reset();
    fontClose_.Reset();
}

void SettingsWindow::RefreshIfVisible() {
    if (created_ && visible_) {
        Render(true);
    }
}

void SettingsWindow::EmitSettingsApplied() {
    if (callbacks_.onSettingsApplied) {
        callbacks_.onSettingsApplied(settings_);
    }
}

void SettingsWindow::ApplySliderAtX(HitKind slider, float dipX) {
    const D2D1_RECT_F* tr = nullptr;
    if (slider == HitKind::SliderIconSize) tr = &sliderTrackIcon_;
    else if (slider == HitKind::SliderMagnify) tr = &sliderTrackMag_;
    else if (slider == HitKind::SliderBottomOffset) tr = &sliderTrackOffset_;
    else if (slider == HitKind::SliderGlassOpacity) tr = &sliderTrackOpacity_;
    if (!tr || tr->right <= tr->left) return;

    const float t = std::clamp((dipX - tr->left) / (tr->right - tr->left), 0.0f, 1.0f);
    if (slider == HitKind::SliderIconSize) {
        const int v = static_cast<int>(std::round(36.0f + t * 36.0f));
        if (v != settings_.iconSize) {
            settings_.iconSize = v;
            EmitSettingsApplied();
            Render(true);
        }
    } else if (slider == HitKind::SliderMagnify) {
        const double raw = 1.0 + static_cast<double>(t) * 1.2;
        const double snapped = std::round(raw * 20.0) / 20.0;
        if (std::abs(snapped - settings_.magnifyScale) > 0.001) {
            settings_.magnifyScale = snapped;
            EmitSettingsApplied();
            Render(true);
        }
    } else if (slider == HitKind::SliderBottomOffset) {
        const int v = static_cast<int>(std::round(4.0f + t * 76.0f));
        if (v != settings_.dockBottomOffset) {
            settings_.dockBottomOffset = v;
            EmitSettingsApplied();
            Render(true);
        }
    } else if (slider == HitKind::SliderGlassOpacity) {
        const double raw = 0.55 + static_cast<double>(t) * 0.43;
        const double snapped = std::round(raw * 100.0) / 100.0;
        if (std::abs(snapped - settings_.dockGlassOpacity) > 0.004) {
            settings_.dockGlassOpacity = snapped;
            EmitSettingsApplied();
            Render(true);
        }
    }
}

LRESULT SettingsWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const UINT vk = static_cast<UINT>(wParam);
            if (recordingHotkey_ != HitKind::None) {
                if (vk == VK_ESCAPE) {
                    recordingHotkey_ = HitKind::None;
                    Render(true);
                    return 0;
                }
                if (vk == VK_BACK || vk == VK_DELETE) {
                    if (recordingHotkey_ == HitKind::HotkeySettings) settings_.settingsShortcut.clear();
                    else if (recordingHotkey_ == HitKind::HotkeyDockReveal) settings_.dockRevealShortcut.clear();
                    else if (recordingHotkey_ == HitKind::HotkeySpotlight) settings_.spotlightShortcut.clear();
                    recordingHotkey_ = HitKind::None;
                    EmitSettingsApplied();
                    Render(true);
                    return 0;
                }
                if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
                    vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
                    vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
                    vk == VK_LWIN    || vk == VK_RWIN) {
                    return 0;
                }
                const std::string formatted = FormatCapturedHotkey(vk);
                if (!formatted.empty()) {
                    if (recordingHotkey_ == HitKind::HotkeySettings) settings_.settingsShortcut = formatted;
                    else if (recordingHotkey_ == HitKind::HotkeyDockReveal) settings_.dockRevealShortcut = formatted;
                    else if (recordingHotkey_ == HitKind::HotkeySpotlight) settings_.spotlightShortcut = formatted;
                    recordingHotkey_ = HitKind::None;
                    EmitSettingsApplied();
                    Render(true);
                }
                return 0;
            }
            if (vk == VK_ESCAPE) {
                Hide();
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            Hide();
            return 0;
        case WM_DPICHANGED: {
            const UINT newDpi = HIWORD(wParam) ? HIWORD(wParam) : LayeredSurface::QueryWindowDpi(hwnd);
            const float newScale = static_cast<float>(newDpi > 0 ? newDpi : 96) / 96.0f;
            const int pxW = static_cast<int>(std::ceil((kWinW + kPad * 2.0f) * newScale));
            const int pxH = static_cast<int>(std::ceil((kWinH + kPad * 2.0f) * newScale));
            const auto* sug = reinterpret_cast<const RECT*>(lParam);
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(mon, &mi)) {
                mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
            }
            const int minX = mi.rcWork.left;
            const int maxX = (std::max)(minX, static_cast<int>(mi.rcWork.right) - pxW);
            const int minY = mi.rcWork.top;
            const int maxY = (std::max)(minY, static_cast<int>(mi.rcWork.bottom) - pxH);
            const int x = std::clamp<int>(sug ? sug->left : surface_.X(), minX, maxX);
            const int y = std::clamp<int>(sug ? sug->top : surface_.Y(), minY, maxY);
            surface_.SetDpi(static_cast<float>(newDpi > 0 ? newDpi : 96));
            surface_.SetBounds(x, y, pxW, pxH);
            if (visible_) Render(true);
            return 0;
        }
        case WM_DISPLAYCHANGE: {
            if (visible_) {
                HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (!GetMonitorInfoW(mon, &mi)) {
                    mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
                }
                const UINT newDpi = LayeredSurface::QueryMonitorDpi(mon);
                const float newScale = static_cast<float>(newDpi > 0 ? newDpi : 96) / 96.0f;
                const int pxW = static_cast<int>(std::ceil((kWinW + kPad * 2.0f) * newScale));
                const int pxH = static_cast<int>(std::ceil((kWinH + kPad * 2.0f) * newScale));
                const int minX = mi.rcWork.left;
                const int maxX = (std::max)(minX, static_cast<int>(mi.rcWork.right) - pxW);
                const int minY = mi.rcWork.top;
                const int maxY = (std::max)(minY, static_cast<int>(mi.rcWork.bottom) - pxH);
                const int x = std::clamp(surface_.X(), minX, maxX);
                const int y = std::clamp(surface_.Y(), minY, maxY);
                surface_.SetDpi(static_cast<float>(newDpi > 0 ? newDpi : 96));
                surface_.SetBounds(x, y, pxW, pxH);
                Render(true);
            }
            return 0;
        }
        case WM_MOVE:
        case WM_EXITSIZEMOVE: {
            RECT rc{};
            if (GetWindowRect(hwnd, &rc)) {
                surface_.SyncPosition(rc.left, rc.top);
                if (visible_) hasCustomPosition_ = true;
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (draggingSlider_ != HitKind::None) {
                ApplySliderAtX(draggingSlider_, dx);
                return 0;
            }
            HitKind hk = HitKind::None;
            int hi = -1;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (PtInRectF(it->rect, dx, dy)) {
                    hk = it->kind;
                    hi = it->index;
                    break;
                }
            }
            if (hk != hoverKind_ || hi != hoverIndex_) {
                hoverKind_ = hk;
                hoverIndex_ = hi;
                Render(true);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
                switch (it->kind) {
                    case HitKind::ToastCard:
                        toastVisible_ = false;
                        KillTimer(hwnd, kTimerToast);
                        Render(true);
                        return 0;
                    case HitKind::Close:
                        Hide();
                        return 0;
                    case HitKind::DragArea:
                        ReleaseCapture();
                        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                        return 0;
                    case HitKind::Tab: {
                        const auto nextTab = static_cast<SettingsTab>(it->index);
                        if (nextTab != activeTab_) {
                            activeTab_ = nextTab;
                            recordingHotkey_ = HitKind::None;
                            if (activeTab_ == SettingsTab::SearchIndex) {
                                fixedDrives_ = FileIndex::EnumerateFixedDrives();
                                SetTimer(hwnd, kTimerIndexRefresh, 500, nullptr);
                            } else {
                                KillTimer(hwnd, kTimerIndexRefresh);
                            }
                            Render(true);
                        }
                        return 0;
                    }
                    case HitKind::ThemeCard: {
                        const char* modes[3] = {"system", "light", "dark"};
                        if (it->index >= 0 && it->index < 3) {
                            settings_.theme = modes[it->index];
                            if (it->index == 1) isDark_ = false;
                            else if (it->index == 2) isDark_ = true;
                            EmitSettingsApplied();
                            Render(true);
                        }
                        return 0;
                    }
                    case HitKind::SwitchTopMenuBar:
                        settings_.topMenuBar = !settings_.topMenuBar;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchTopBarHideFs:
                        settings_.topBarHideOnFullscreen = !settings_.topBarHideOnFullscreen;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchTopBarModule:
                        switch (it->index) {
                            case 0: settings_.topBarShowWeather = !settings_.topBarShowWeather; break;
                            case 1: settings_.topBarShowNetwork = !settings_.topBarShowNetwork; break;
                            case 2: settings_.topBarShowVolume  = !settings_.topBarShowVolume;  break;
                            case 3: settings_.topBarShowBattery = !settings_.topBarShowBattery; break;
                            case 4: settings_.topBarShowIme     = !settings_.topBarShowIme;     break;
                            case 5: settings_.topBarShowSeconds = !settings_.topBarShowSeconds; break;
                            default: break;
                        }
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchHideTaskbar:
                        settings_.hideTaskbar = !settings_.hideTaskbar;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchLaunchAtLogin:
                        settings_.launchAtLogin = !settings_.launchAtLogin;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchDesktopWidgets:
                        settings_.desktopWidgetsEnabled = !settings_.desktopWidgetsEnabled;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchWidgetCard: {
                        const bool curOn = callbacks_.getWidgetCardEnabled ? callbacks_.getWidgetCardEnabled(it->index) : true;
                        if (!settings_.desktopWidgetsEnabled) {
                            settings_.desktopWidgetsEnabled = true;
                            EmitSettingsApplied();
                            if (callbacks_.onWidgetCardToggled) {
                                callbacks_.onWidgetCardToggled(it->index, true);
                            }
                        } else if (callbacks_.onWidgetCardToggled) {
                            callbacks_.onWidgetCardToggled(it->index, !curOn);
                        }
                        Render(true);
                        return 0;
                    }
                    case HitKind::BtnResetWidgetsLayout:
                        if (callbacks_.onResetWidgetsLayout) callbacks_.onResetWidgetsLayout();
                        return 0;
                    case HitKind::BtnRebuildIndex:
                        if (callbacks_.onRebuildIndex) callbacks_.onRebuildIndex();
                        SetTimer(hwnd, kTimerIndexRefresh, 400, nullptr);
                        Render(true);
                        return 0;
                    case HitKind::DriveChip: {
                        if (it->index >= 0 && static_cast<size_t>(it->index) < fixedDrives_.size()) {
                            std::string target(1, static_cast<char>(fixedDrives_[static_cast<size_t>(it->index)][0]));
                            std::vector<std::string> next = settings_.indexDrives;
                            if (next.empty()) {
                                for (const auto& d : fixedDrives_) {
                                    if (!d.empty()) next.emplace_back(1, static_cast<char>(d[0]));
                                }
                            }
                            auto found = std::find(next.begin(), next.end(), target);
                            if (found != next.end()) {
                                if (next.size() > 1) {
                                    next.erase(found);
                                } else {
                                    return 0; // keep at least one drive enabled
                                }
                            } else {
                                next.push_back(target);
                                std::sort(next.begin(), next.end());
                            }
                            settings_.indexDrives = std::move(next);
                            EmitSettingsApplied();
                            SetTimer(hwnd, kTimerIndexRefresh, 400, nullptr);
                            Render(true);
                        }
                        return 0;
                    }
                    case HitKind::BtnAddExcludeDir:
                        if (callbacks_.onAddIndexExcludeDir) callbacks_.onAddIndexExcludeDir();
                        SetTimer(hwnd, kTimerIndexRefresh, 400, nullptr);
                        return 0;
                    case HitKind::BtnRemoveExcludeDir:
                        if (callbacks_.onRemoveIndexExcludeDir) callbacks_.onRemoveIndexExcludeDir(it->index);
                        SetTimer(hwnd, kTimerIndexRefresh, 400, nullptr);
                        return 0;
                    case HitKind::BtnCheckUpdate:
                        if (callbacks_.onCheckUpdate) callbacks_.onCheckUpdate();
                        Render(true);
                        return 0;
                    case HitKind::BtnDownloadUpdate:
                        if (callbacks_.onOpenUpdateDownload) callbacks_.onOpenUpdateDownload();
                        return 0;
                    case HitKind::BtnOpenWebsite:
                        if (callbacks_.onOpenWebsite) callbacks_.onOpenWebsite();
                        return 0;
                    case HitKind::SliderIconSize:
                    case HitKind::SliderMagnify:
                    case HitKind::SliderBottomOffset:
                    case HitKind::SliderGlassOpacity:
                        draggingSlider_ = it->kind;
                        SetCapture(hwnd);
                        ApplySliderAtX(draggingSlider_, dx);
                        return 0;
                    case HitKind::SwitchAutoHide:
                        settings_.autoHide = !settings_.autoHide;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::DockSpanSeg: {
                        static const double kSpans[4] = {0.65, 0.75, 0.85, 0.92};
                        if (it->index >= 0 && it->index < 4 &&
                            std::abs(settings_.dockMaxSpanRatio - kSpans[it->index]) > 0.004) {
                            settings_.dockMaxSpanRatio = kSpans[it->index];
                            EmitSettingsApplied();
                            Render(true);
                        }
                        return 0;
                    }
                    case HitKind::BtnOpenConfigDir:
                        if (callbacks_.onOpenConfigDir) callbacks_.onOpenConfigDir();
                        return 0;
                    case HitKind::BtnReloadConfig:
                        if (callbacks_.onReloadConfig) callbacks_.onReloadConfig();
                        return 0;
                    case HitKind::BtnExportConfig:
                        if (callbacks_.onExportConfig) callbacks_.onExportConfig();
                        return 0;
                    case HitKind::BtnImportConfig:
                        if (callbacks_.onImportConfig) callbacks_.onImportConfig();
                        return 0;
                    case HitKind::BtnBrowseOrganizeDir:
                        if (callbacks_.onBrowseOrganizeDir) callbacks_.onBrowseOrganizeDir();
                        return 0;
                    case HitKind::BtnResetOrganizeDir:
                        if (callbacks_.onResetOrganizeDir) callbacks_.onResetOrganizeDir();
                        return 0;
                    case HitKind::HotkeySettings:
                    case HitKind::HotkeyDockReveal:
                    case HitKind::HotkeySpotlight:
                        recordingHotkey_ = (recordingHotkey_ == it->kind) ? HitKind::None : it->kind;
                        Render(true);
                        return 0;
                    case HitKind::BtnResetShortcuts:
                        recordingHotkey_ = HitKind::None;
                        settings_.settingsShortcut = "Alt+,";
                        settings_.dockRevealShortcut = "Alt+D";
                        settings_.spotlightShortcut = "Alt+Space";
                        settings_.newWindowTrigger = "middle-or-shift";
                        settings_.hoverSwitcherEnabled = true;
                        settings_.dragReorderEnabled = true;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::CycleNewWindowTrigger: {
                        static const char* kModes[5] = {"middle-or-shift", "middle", "shift", "ctrl", "off"};
                        int cur = 0;
                        for (int m = 0; m < 5; ++m) {
                            if (settings_.newWindowTrigger == kModes[m]) { cur = m; break; }
                        }
                        settings_.newWindowTrigger = kModes[(cur + 1) % 5];
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    }
                    case HitKind::SwitchHoverSwitcher:
                        settings_.hoverSwitcherEnabled = !settings_.hoverSwitcherEnabled;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    case HitKind::SwitchDragReorder:
                        settings_.dragReorderEnabled = !settings_.dragReorderEnabled;
                        EmitSettingsApplied();
                        Render(true);
                        return 0;
                    default:
                        break;
                }
            }
            if (recordingHotkey_ != HitKind::None) {
                recordingHotkey_ = HitKind::None;
                Render(true);
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (draggingSlider_ != HitKind::None) {
                draggingSlider_ = HitKind::None;
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            return 0;
        case WM_CAPTURECHANGED:
            draggingSlider_ = HitKind::None;
            return 0;
        case WM_TIMER:
            if (wParam == kTimerToast) {
                KillTimer(hwnd, kTimerToast);
                toastVisible_ = false;
                if (visible_) Render(true);
                return 0;
            }
            if (wParam == kTimerIndexRefresh) {
                if (visible_ && activeTab_ == SettingsTab::SearchIndex) {
                    Render(true);
                    const bool busy = callbacks_.isIndexScanning ? callbacks_.isIndexScanning() : false;
                    if (!busy) {
                        KillTimer(hwnd, kTimerIndexRefresh);
                    }
                } else {
                    KillTimer(hwnd, kTimerIndexRefresh);
                }
                return 0;
            }
            break;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void SettingsWindow::DrawInsetCard(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, kCardRadius, kCardRadius);
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.06f) : Rgba(255, 255, 255, 0.78f));
    rt->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.07f));
    rt->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);
}

void SettingsWindow::DrawSwitch(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, bool on) {
    const float h = rc.bottom - rc.top;
    const float r = h * 0.5f;
    brush_->SetColor(on ? Rgba(0, 122, 255, 1.0f) : Rgba(100, 116, 139, isDark_ ? 0.36f : 0.28f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rc, r, r), brush_.Get());
    const float knobR = r - 2.0f;
    const float kx = on ? (rc.right - 2.0f - knobR) : (rc.left + 2.0f + knobR);
    const float ky = (rc.top + rc.bottom) * 0.5f;
    brush_->SetColor(Rgba(0, 0, 0, 0.16f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky + 1.0f), knobR, knobR), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky), knobR, knobR), brush_.Get());
}

void SettingsWindow::DrawSlider(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& tr, float ratio) {
    const float t = std::clamp(ratio, 0.0f, 1.0f);
    const float cy = (tr.top + tr.bottom) * 0.5f;
    const float trackH = 4.0f;
    const D2D1_RECT_F bg = D2D1::RectF(tr.left, cy - trackH * 0.5f, tr.right, cy + trackH * 0.5f);
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.12f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(bg, 2.0f, 2.0f), brush_.Get());

    const float kx = tr.left + (tr.right - tr.left) * t;
    const D2D1_RECT_F fill = D2D1::RectF(tr.left, cy - trackH * 0.5f, kx, cy + trackH * 0.5f);
    brush_->SetColor(Rgba(0, 122, 255, 1.0f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(fill, 2.0f, 2.0f), brush_.Get());

    brush_->SetColor(Rgba(0, 0, 0, 0.20f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cy + 1.0f), 8.2f, 8.2f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cy), 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(Rgba(0, 122, 255, 0.25f));
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(kx, cy), 8.0f, 8.0f), brush_.Get(), 0.9f);
}

void SettingsWindow::DrawTabIcon(ID2D1DCRenderTarget* rt, SettingsTab tab, const D2D1_RECT_F& rc) {
    D2D1_COLOR_F c0 = Rgba(0, 122, 255), c1 = Rgba(88, 86, 214);
    switch (tab) {
        case SettingsTab::Appearance: c0 = Rgba(168, 85, 247); c1 = Rgba(236, 72, 153); break;
        case SettingsTab::Dock:       c0 = Rgba(14, 165, 233); c1 = Rgba(37, 99, 235);  break;
        case SettingsTab::Bars:       c0 = Rgba(16, 185, 129); c1 = Rgba(5, 150, 105);  break;
        case SettingsTab::Widgets:    c0 = Rgba(99, 102, 241); c1 = Rgba(139, 92, 246); break;
        case SettingsTab::System:     c0 = Rgba(245, 158, 11); c1 = Rgba(234, 88, 12);  break;
        case SettingsTab::Shortcuts:  c0 = Rgba(6, 182, 212);  c1 = Rgba(59, 130, 246); break;
        case SettingsTab::SearchIndex:c0 = Rgba(79, 70, 229);  c1 = Rgba(124, 58, 237); break;
        case SettingsTab::About:      c0 = Rgba(100, 116, 139); c1 = Rgba(51, 65, 85);  break;
    }
    FillGradRect(rt, rc, 6.0f, c0, c1, true);
    const float cx = (rc.left + rc.right) * 0.5f;
    const float cy = (rc.top + rc.bottom) * 0.5f;
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
    switch (tab) {
        case SettingsTab::Appearance:
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.6f, 3.6f), brush_.Get(), 1.4f);
            for (int i = 0; i < 8; ++i) {
                const float a = static_cast<float>(i) * 0.785398f;
                rt->DrawLine(D2D1::Point2F(cx + std::cos(a) * 5.2f, cy + std::sin(a) * 5.2f),
                             D2D1::Point2F(cx + std::cos(a) * 6.8f, cy + std::sin(a) * 6.8f), brush_.Get(), 1.2f);
            }
            break;
        case SettingsTab::Dock:
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, cy - 4.5f, cx + 6.0f, cy + 4.5f), 2.0f, 2.0f), brush_.Get(), 1.4f);
            rt->DrawLine(D2D1::Point2F(cx - 3.6f, cy + 2.0f), D2D1::Point2F(cx - 2.0f, cy + 2.0f), brush_.Get(), 1.5f);
            rt->DrawLine(D2D1::Point2F(cx - 0.8f, cy + 2.0f), D2D1::Point2F(cx + 0.8f, cy + 2.0f), brush_.Get(), 1.5f);
            rt->DrawLine(D2D1::Point2F(cx + 2.0f, cy + 2.0f), D2D1::Point2F(cx + 3.6f, cy + 2.0f), brush_.Get(), 1.5f);
            break;
        case SettingsTab::Bars:
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6.0f, cy - 5.2f, cx + 6.0f, cy + 5.2f), 2.0f, 2.0f), brush_.Get(), 1.4f);
            rt->DrawLine(D2D1::Point2F(cx - 5.5f, cy - 2.0f), D2D1::Point2F(cx + 5.5f, cy - 2.0f), brush_.Get(), 1.2f);
            rt->DrawLine(D2D1::Point2F(cx - 5.5f, cy + 2.6f), D2D1::Point2F(cx + 5.5f, cy + 2.6f), brush_.Get(), 1.2f);
            break;
        case SettingsTab::Widgets:
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy - 5.5f, cx - 1.0f, cy - 1.0f), 1.3f, 1.3f), brush_.Get(), 1.3f);
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.0f, cy - 5.5f, cx + 5.5f, cy - 1.0f), 1.3f, 1.3f), brush_.Get(), 1.3f);
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy + 1.0f, cx - 1.0f, cy + 5.5f), 1.3f, 1.3f), brush_.Get(), 1.3f);
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.0f, cy + 1.0f, cx + 5.5f, cy + 5.5f), 1.3f, 1.3f), brush_.Get(), 1.3f);
            break;
        case SettingsTab::System:
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 4.6f, 4.6f), brush_.Get(), 1.5f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.8f, 1.8f), brush_.Get());
            break;
        case SettingsTab::Shortcuts: {
            // Minimalist command/key glyph inside badge
            const float o = 2.6f;
            const float r = 2.1f;
            rt->DrawRectangle(D2D1::RectF(cx - o, cy - o, cx + o, cy + o), brush_.Get(), 1.35f);
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx - o - 1.5f, cy - o - 1.5f), r, r), brush_.Get(), 1.25f);
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx + o + 1.5f, cy - o - 1.5f), r, r), brush_.Get(), 1.25f);
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx - o - 1.5f, cy + o + 1.5f), r, r), brush_.Get(), 1.25f);
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx + o + 1.5f, cy + o + 1.5f), r, r), brush_.Get(), 1.25f);
            break;
        }
        case SettingsTab::SearchIndex:
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 1.4f, cy - 1.4f), 4.4f, 4.4f), brush_.Get(), 1.6f);
            rt->DrawLine(D2D1::Point2F(cx + 1.9f, cy + 1.9f), D2D1::Point2F(cx + 5.6f, cy + 5.6f), brush_.Get(), 1.8f);
            break;
        case SettingsTab::About:
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.6f, 5.6f), brush_.Get(), 1.4f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 2.6f), 0.9f, 0.9f), brush_.Get());
            rt->DrawLine(D2D1::Point2F(cx, cy - 0.5f), D2D1::Point2F(cx, cy + 3.4f), brush_.Get(), 1.5f);
            break;
    }
}

void SettingsWindow::DrawTabAppearance(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F blue = isDark_ ? Rgba(96, 165, 250, 1.0f) : Rgba(0, 102, 220, 1.0f);

    brush_->SetColor(muted);
    rt->DrawTextW(L"主题外观", 4, fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top, body.right, body.top + 18.0f), brush_.Get());

    const float gap = 10.0f;
    const float cw = (body.right - body.left - gap * 2.0f) / 3.0f;
    const float cy = body.top + 24.0f;
    const float ch = 98.0f;
    const wchar_t* labels[3] = {L"跟随系统", L"浅色模式", L"深色模式"};
    const char* keys[3] = {"system", "light", "dark"};

    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F card = D2D1::RectF(body.left + i * (cw + gap), cy, body.left + i * (cw + gap) + cw, cy + ch);
        const bool sel = (settings_.theme == keys[i]);
        brush_->SetColor(sel
            ? Rgba(0, 122, 255, isDark_ ? 0.18f : 0.10f)
            : (isDark_ ? Rgba(255, 255, 255, 0.05f) : Rgba(255, 255, 255, 0.65f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, kCardRadius, kCardRadius), brush_.Get());
        brush_->SetColor(sel ? Rgba(0, 122, 255, 0.92f) : (isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.08f)));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, kCardRadius, kCardRadius), brush_.Get(), sel ? 2.0f : 1.0f);

        const D2D1_RECT_F thumb = D2D1::RectF(card.left + 8.0f, card.top + 8.0f, card.right - 8.0f, card.top + 66.0f);
        if (i == 0) {
            const float mid = (thumb.left + thumb.right) * 0.5f;
            FillGradRect(rt, D2D1::RectF(thumb.left, thumb.top, mid, thumb.bottom), 6.0f, Rgba(248, 250, 252), Rgba(219, 234, 254), true);
            FillGradRect(rt, D2D1::RectF(mid - 2.0f, thumb.top, thumb.right, thumb.bottom), 6.0f, Rgba(15, 23, 42), Rgba(30, 41, 59), true);
        } else if (i == 1) {
            FillGradRect(rt, thumb, 8.0f, Rgba(248, 250, 252), Rgba(219, 234, 254), true);
        } else {
            FillGradRect(rt, thumb, 8.0f, Rgba(15, 23, 42), Rgba(30, 41, 59), true);
        }
        const D2D1_RECT_F miniBar = D2D1::RectF(thumb.left + 22.0f, thumb.bottom - 16.0f, thumb.right - 22.0f, thumb.bottom - 6.0f);
        brush_->SetColor(i == 2 ? Rgba(71, 85, 105, 0.85f) : Rgba(255, 255, 255, 0.88f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(miniBar, 4.0f, 4.0f), brush_.Get());

        brush_->SetColor(sel ? blue : fg);
        rt->DrawTextW(labels[i], static_cast<UINT32>(wcslen(labels[i])), fontCenterBold_.Get(),
                      D2D1::RectF(card.left, card.top + 68.0f, card.right, card.bottom - 4.0f), brush_.Get());
        hits_.push_back({HitKind::ThemeCard, card, i});
    }

    const float s2y = cy + ch + 18.0f;
    brush_->SetColor(muted);
    rt->DrawTextW(L"显示", 2, fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    const D2D1_RECT_F card2 = D2D1::RectF(body.left, s2y + 24.0f, body.right, s2y + 24.0f + 62.0f);
    DrawInsetCard(rt, card2);

    // Refresh rate readout
    const D2D1_RECT_F r2 = D2D1::RectF(card2.left, card2.top, card2.right, card2.bottom);
    brush_->SetColor(fg);
    rt->DrawTextW(L"刷新率策略", 5, fontRowTitle_.Get(), D2D1::RectF(r2.left + 14.0f, r2.top + 11.0f, r2.left + 210.0f, r2.top + 31.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* rrSub = L"自动跟随当前屏幕（最高 200Hz 丝滑同步）";
    rt->DrawTextW(rrSub, static_cast<UINT32>(wcslen(rrSub)), fontRowSub_.Get(), D2D1::RectF(r2.left + 14.0f, r2.top + 31.0f, r2.right - 90.0f, r2.top + 51.0f), brush_.Get());
    const double hz = callbacks_.getDisplayHz ? callbacks_.getDisplayHz() : 60.0;
    wchar_t hzBuf[32]{};
    swprintf_s(hzBuf, L"%.0f Hz", hz);
    brush_->SetColor(blue);
    rt->DrawTextW(hzBuf, static_cast<UINT32>(wcslen(hzBuf)), fontValueRight_.Get(),
                  D2D1::RectF(r2.right - 96.0f, r2.top, r2.right - 16.0f, r2.bottom), brush_.Get());
}

void SettingsWindow::DrawTabWidgets(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);

    // Section 1: Master switch + Reset positions
    const wchar_t* s1 = L"总开关与布局";
    brush_->SetColor(muted);
    rt->DrawTextW(s1, static_cast<UINT32>(wcslen(s1)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top, body.right, body.top + 18.0f), brush_.Get());

    const D2D1_RECT_F card1 = D2D1::RectF(body.left, body.top + 20.0f, body.right, body.top + 74.0f);
    DrawInsetCard(rt, card1);

    brush_->SetColor(fg);
    const wchar_t* mTitle = L"启用桌面小组件";
    rt->DrawTextW(mTitle, static_cast<UINT32>(wcslen(mTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(card1.left + 14.0f, card1.top + 8.0f, card1.right - 156.0f, card1.top + 27.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* mSub = L"贴合壁纸层显示的桌面卡片（无阴影、防重叠）";
    rt->DrawTextW(mSub, static_cast<UINT32>(wcslen(mSub)), fontRowSub_.Get(),
                  D2D1::RectF(card1.left + 14.0f, card1.top + 28.0f, card1.right - 156.0f, card1.top + 46.0f), brush_.Get());

    const D2D1_RECT_F resetBtn = D2D1::RectF(card1.right - 144.0f, card1.top + 13.0f, card1.right - 68.0f, card1.top + 41.0f);
    const bool hovReset = (hoverKind_ == HitKind::BtnResetWidgetsLayout);
    brush_->SetColor(hovReset
        ? Rgba(0, 122, 255, isDark_ ? 0.24f : 0.12f)
        : (isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(255, 255, 255, 0.92f)));
    rt->FillRoundedRectangle(D2D1::RoundedRect(resetBtn, 8.0f, 8.0f), brush_.Get());
    brush_->SetColor(hovReset
        ? Rgba(0, 122, 255, 0.85f)
        : (isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.12f)));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(resetBtn, 8.0f, 8.0f), brush_.Get(), 1.0f);
    brush_->SetColor(hovReset ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220)) : fg);
    const wchar_t* resetLbl = L"重置位置";
    rt->DrawTextW(resetLbl, static_cast<UINT32>(wcslen(resetLbl)), fontCenterBold_.Get(), resetBtn, brush_.Get());
    hits_.push_back({HitKind::BtnResetWidgetsLayout, resetBtn, 0});

    const D2D1_RECT_F swMaster = D2D1::RectF(card1.right - 56.0f, card1.top + 15.0f, card1.right - 16.0f, card1.top + 39.0f);
    DrawSwitch(rt, swMaster, settings_.desktopWidgetsEnabled);
    hits_.push_back({HitKind::SwitchDesktopWidgets, D2D1::RectF(swMaster.left - 8.0f, swMaster.top - 8.0f, swMaster.right + 8.0f, swMaster.bottom + 8.0f), 0});

    // Section 2: Per-card switches (compact 44px rows so all 6 cards + hint fit cleanly)
    const float s2y = body.top + 84.0f;
    const wchar_t* s2 = L"卡片组件开关";
    brush_->SetColor(muted);
    rt->DrawTextW(s2, static_cast<UINT32>(wcslen(s2)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    const D2D1_RECT_F card2 = D2D1::RectF(body.left, body.top + 105.0f, body.right, body.top + 105.0f + 264.0f);
    DrawInsetCard(rt, card2);

    struct CardSpec {
        const wchar_t* title;
        const wchar_t* sub;
    };
    const CardSpec specs[6] = {
        {L"时钟与日历", L"实时数字时钟、农历日期及大卡片节假日月历"},
        {L"实时天气",   L"同步顶栏地区授权的当前天气与未来预报"},
        {L"系统监控",   L"CPU、内存、磁盘、电量与实时网速"},
        {L"待办清单",   L"快捷勾选、中文输入法添加与 0.8 秒悬停预览"},
        {L"速记便签",   L"桌面随手记、四色顶栏与中文输入法多行编辑"},
        {L"媒体控制",   L"同步音乐软件与网页音视频、独立应用音量与一键跳转"},
    };
    for (int i = 0; i < 6; ++i) {
        const float y0 = card2.top + i * 44.0f;
        const D2D1_RECT_F rowRc = D2D1::RectF(card2.left, y0, card2.right, y0 + 44.0f);
        if (i > 0) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
            rt->DrawLine(D2D1::Point2F(card2.left + 14.0f, y0 + 0.5f), D2D1::Point2F(card2.right - 14.0f, y0 + 0.5f), brush_.Get(), 1.0f);
        }
        brush_->SetColor(fg);
        rt->DrawTextW(specs[i].title, static_cast<UINT32>(wcslen(specs[i].title)), fontRowTitle_.Get(),
                      D2D1::RectF(rowRc.left + 14.0f, rowRc.top + 5.0f, rowRc.right - 74.0f, rowRc.top + 22.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(specs[i].sub, static_cast<UINT32>(wcslen(specs[i].sub)), fontRowSub_.Get(),
                      D2D1::RectF(rowRc.left + 14.0f, rowRc.top + 23.0f, rowRc.right - 74.0f, rowRc.top + 39.0f), brush_.Get());

        const bool cardOn = callbacks_.getWidgetCardEnabled ? callbacks_.getWidgetCardEnabled(i) : true;
        const D2D1_RECT_F swRc = D2D1::RectF(rowRc.right - 56.0f, rowRc.top + 10.0f, rowRc.right - 16.0f, rowRc.top + 34.0f);
        DrawSwitch(rt, swRc, settings_.desktopWidgetsEnabled && cardOn);
        hits_.push_back({HitKind::SwitchWidgetCard, D2D1::RectF(swRc.left - 8.0f, swRc.top - 8.0f, swRc.right + 8.0f, swRc.bottom + 8.0f), i});
    }

    const wchar_t* hint = L"提示：桌面右键任意卡片可切换小 / 中 / 大尺寸或临时隐藏，随时可在此重新开启。";
    brush_->SetColor(muted);
    rt->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), fontRowSub_.Get(),
                  D2D1::RectF(body.left + 4.0f, card2.bottom + 7.0f, body.right - 4.0f, card2.bottom + 25.0f), brush_.Get());
}

void SettingsWindow::DrawTabDock(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F blue = isDark_ ? Rgba(96, 165, 250, 1.0f) : Rgba(0, 102, 220, 1.0f);

    brush_->SetColor(muted);
    rt->DrawTextW(L"尺寸与外观", 5, fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top, body.right, body.top + 18.0f), brush_.Get());

    const D2D1_RECT_F card = D2D1::RectF(body.left, body.top + 22.0f, body.right, body.top + 22.0f + 208.0f);
    DrawInsetCard(rt, card);

    struct SliderSpec {
        const wchar_t* title;
        const wchar_t* sub;
        float ratio;
        std::wstring valStr;
        HitKind kind;
        D2D1_RECT_F* trackOut;
    };
    wchar_t b1[32]{}, b2[32]{}, b3[32]{}, b4[32]{};
    swprintf_s(b1, L"%d px", settings_.iconSize);
    swprintf_s(b2, L"%.2f×", settings_.magnifyScale);
    swprintf_s(b3, L"%d px", settings_.dockBottomOffset);
    swprintf_s(b4, L"%d%%", static_cast<int>(std::round(std::clamp(settings_.dockGlassOpacity, 0.55, 0.98) * 100.0)));

    std::wstring iconSub = L"调整未悬停时的基础图标尺寸";
    if (callbacks_.getEffectiveIconSize) {
        const double eff = callbacks_.getEffectiveIconSize();
        if (eff > 1.0 && eff < static_cast<double>(settings_.iconSize) - 0.8) {
            iconSub = L"受最大宽度限制，当前实际显示 " +
                      std::to_wstring(static_cast<int>(std::round(eff))) +
                      L" px（可调大下方宽度限制）";
        }
    }

    SliderSpec specs[4] = {
        {L"图标默认大小", iconSub.c_str(),
         std::clamp((settings_.iconSize - 36.0f) / 36.0f, 0.0f, 1.0f), b1, HitKind::SliderIconSize, &sliderTrackIcon_},
        {L"悬停与拖拽放大倍率", L"鼠标正上方图标及拖拽排序时的最大倍率",
         std::clamp(static_cast<float>((settings_.magnifyScale - 1.0) / 1.2), 0.0f, 1.0f), b2, HitKind::SliderMagnify, &sliderTrackMag_},
        {L"距屏幕底部高度偏移", L"微调 Dock 栏悬浮距离，避免贴底",
         std::clamp((settings_.dockBottomOffset - 4.0f) / 76.0f, 0.0f, 1.0f), b3, HitKind::SliderBottomOffset, &sliderTrackOffset_},
        {L"毛玻璃透明度", L"调整 Dock 栏背景的不透明度",
         std::clamp(static_cast<float>((settings_.dockGlassOpacity - 0.55) / 0.43), 0.0f, 1.0f), b4, HitKind::SliderGlassOpacity, &sliderTrackOpacity_},
    };

    for (int i = 0; i < 4; ++i) {
        const float y0 = card.top + i * 52.0f;
        const D2D1_RECT_F rr = D2D1::RectF(card.left, y0, card.right, y0 + 52.0f);
        if (i > 0) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
            rt->DrawLine(D2D1::Point2F(card.left + 14.0f, y0 + 0.5f), D2D1::Point2F(card.right - 14.0f, y0 + 0.5f), brush_.Get(), 1.0f);
        }
        brush_->SetColor(fg);
        rt->DrawTextW(specs[i].title, static_cast<UINT32>(wcslen(specs[i].title)), fontRowTitle_.Get(),
                      D2D1::RectF(rr.left + 14.0f, rr.top + 7.0f, rr.left + 250.0f, rr.top + 25.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(specs[i].sub, static_cast<UINT32>(wcslen(specs[i].sub)), fontRowSub_.Get(),
                      D2D1::RectF(rr.left + 14.0f, rr.top + 26.0f, rr.right - 220.0f, rr.top + 44.0f), brush_.Get());

        const D2D1_RECT_F tr = D2D1::RectF(rr.right - 208.0f, rr.top + 13.0f, rr.right - 72.0f, rr.top + 39.0f);
        *specs[i].trackOut = tr;
        DrawSlider(rt, tr, specs[i].ratio);
        hits_.push_back({specs[i].kind, D2D1::RectF(tr.left - 8.0f, tr.top - 4.0f, tr.right + 8.0f, tr.bottom + 4.0f), i});

        brush_->SetColor(blue);
        rt->DrawTextW(specs[i].valStr.c_str(), static_cast<UINT32>(specs[i].valStr.size()), fontValueRight_.Get(),
                      D2D1::RectF(rr.right - 68.0f, rr.top, rr.right - 14.0f, rr.bottom), brush_.Get());
    }

    // Section 2: Behavior & width limit
    const float s2y = card.bottom + 14.0f;
    const wchar_t* s2Title = L"行为与宽度限制";
    brush_->SetColor(muted);
    rt->DrawTextW(s2Title, static_cast<UINT32>(wcslen(s2Title)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    const D2D1_RECT_F card2 = D2D1::RectF(body.left, s2y + 22.0f, body.right, s2y + 22.0f + 116.0f);
    DrawInsetCard(rt, card2);

    // Row 1: Always auto-hide switch
    const D2D1_RECT_F rHide = D2D1::RectF(card2.left, card2.top, card2.right, card2.top + 58.0f);
    brush_->SetColor(fg);
    const wchar_t* ahTitle = L"始终自动隐藏 Dock";
    rt->DrawTextW(ahTitle, static_cast<UINT32>(wcslen(ahTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(rHide.left + 14.0f, rHide.top + 9.0f, rHide.right - 80.0f, rHide.top + 28.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* ahSub = L"平时沉底让出桌面，鼠标触碰屏幕底边平滑弹起";
    rt->DrawTextW(ahSub, static_cast<UINT32>(wcslen(ahSub)), fontRowSub_.Get(),
                  D2D1::RectF(rHide.left + 14.0f, rHide.top + 30.0f, rHide.right - 80.0f, rHide.top + 48.0f), brush_.Get());
    const float swCy = (rHide.top + rHide.bottom) * 0.5f;
    const D2D1_RECT_F swHide = D2D1::RectF(rHide.right - 52.0f, swCy - 11.0f, rHide.right - 14.0f, swCy + 11.0f);
    DrawSwitch(rt, swHide, settings_.autoHide);
    hits_.push_back({HitKind::SwitchAutoHide, D2D1::RectF(swHide.left - 8.0f, swHide.top - 8.0f, swHide.right + 8.0f, swHide.bottom + 8.0f), 0});

    // Divider
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
    rt->DrawLine(D2D1::Point2F(card2.left + 14.0f, rHide.bottom + 0.5f), D2D1::Point2F(card2.right - 14.0f, rHide.bottom + 0.5f), brush_.Get(), 1.0f);

    // Row 2: Max span ratio segmented control
    const D2D1_RECT_F rSpan = D2D1::RectF(card2.left, rHide.bottom, card2.right, card2.bottom);
    brush_->SetColor(fg);
    const wchar_t* spTitle = L"Dock 最大宽度限制";
    rt->DrawTextW(spTitle, static_cast<UINT32>(wcslen(spTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(rSpan.left + 14.0f, rSpan.top + 9.0f, rSpan.right - 296.0f, rSpan.top + 28.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* spSub = L"应用过多时优先保基础图标";
    rt->DrawTextW(spSub, static_cast<UINT32>(wcslen(spSub)), fontRowSub_.Get(),
                  D2D1::RectF(rSpan.left + 14.0f, rSpan.top + 30.0f, rSpan.right - 296.0f, rSpan.top + 48.0f), brush_.Get());

    const float segBgW = 276.0f;
    const float segBgH = 30.0f;
    const float segCy = (rSpan.top + rSpan.bottom) * 0.5f;
    const D2D1_RECT_F segBg = D2D1::RectF(rSpan.right - 14.0f - segBgW, segCy - segBgH * 0.5f, rSpan.right - 14.0f, segCy + segBgH * 0.5f);
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(segBg, 8.0f, 8.0f), brush_.Get());

    const double spanVals[4] = {0.65, 0.75, 0.85, 0.92};
    const wchar_t* spanLabels[4] = {L"紧凑 65%", L"均衡 75%", L"宽松 85%", L"自适应 92%"};
    int activeSeg = 1;
    double bestDiff = 999.0;
    for (int i = 0; i < 4; ++i) {
        const double d = std::abs(settings_.dockMaxSpanRatio - spanVals[i]);
        if (d < bestDiff) { bestDiff = d; activeSeg = i; }
    }
    const float segItemW = (segBgW - 6.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        const float sx0 = segBg.left + 3.0f + i * segItemW;
        const D2D1_RECT_F sRc = D2D1::RectF(sx0, segBg.top + 3.0f, sx0 + segItemW, segBg.bottom - 3.0f);
        const bool sel = (i == activeSeg);
        const bool hov = (hoverKind_ == HitKind::DockSpanSeg && hoverIndex_ == i);
        if (sel) {
            brush_->SetColor(Rgba(0, 122, 255, 0.95f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(sRc, 6.0f, 6.0f), brush_.Get());
        } else if (hov) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.07f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(sRc, 6.0f, 6.0f), brush_.Get());
        }
        brush_->SetColor(sel ? D2D1::ColorF(1, 1, 1, 1) : fg);
        rt->DrawTextW(spanLabels[i], static_cast<UINT32>(wcslen(spanLabels[i])), fontBadge_.Get(), sRc, brush_.Get());
        hits_.push_back({HitKind::DockSpanSeg, sRc, i});
    }
}

void SettingsWindow::DrawTabBars(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);

    brush_->SetColor(muted);
    const wchar_t* s1 = L"顶栏与任务栏核心";
    rt->DrawTextW(s1, static_cast<UINT32>(wcslen(s1)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top, body.right, body.top + 18.0f), brush_.Get());

    const D2D1_RECT_F c1 = D2D1::RectF(body.left, body.top + 22.0f, body.right, body.top + 22.0f + 156.0f);
    DrawInsetCard(rt, c1);

    auto drawRow = [&](const D2D1_RECT_F& rr, bool sep, const wchar_t* title, const wchar_t* sub,
                       bool onVal, HitKind swKind) {
        if (sep) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
            rt->DrawLine(D2D1::Point2F(rr.left + 14.0f, rr.top + 0.5f), D2D1::Point2F(rr.right - 14.0f, rr.top + 0.5f), brush_.Get(), 1.0f);
        }
        brush_->SetColor(fg);
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fontRowTitle_.Get(),
                      D2D1::RectF(rr.left + 14.0f, rr.top + 7.0f, rr.right - 76.0f, rr.top + 26.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), fontRowSub_.Get(),
                      D2D1::RectF(rr.left + 14.0f, rr.top + 27.0f, rr.right - 76.0f, rr.top + 45.0f), brush_.Get());
        const float cy = (rr.top + rr.bottom) * 0.5f;
        const D2D1_RECT_F swRc = D2D1::RectF(rr.right - 52.0f, cy - 11.0f, rr.right - 14.0f, cy + 11.0f);
        DrawSwitch(rt, swRc, onVal);
        hits_.push_back({swKind, D2D1::RectF(swRc.left - 8.0f, swRc.top - 8.0f, swRc.right + 8.0f, swRc.bottom + 8.0f), 0});
    };

    drawRow(D2D1::RectF(c1.left, c1.top, c1.right, c1.top + 52.0f), false,
            L"显示顶部状态栏", L"统一毛玻璃顶栏，含天气、日历、Wi-Fi、音量与托盘",
            settings_.topMenuBar, HitKind::SwitchTopMenuBar);
    drawRow(D2D1::RectF(c1.left, c1.top + 52.0f, c1.right, c1.top + 104.0f), true,
            L"全屏应用时自动隐藏顶栏", L"播放全屏视频或游戏时让出顶部完整画面",
            settings_.topBarHideOnFullscreen, HitKind::SwitchTopBarHideFs);
    drawRow(D2D1::RectF(c1.left, c1.top + 104.0f, c1.right, c1.bottom), true,
            L"运行时隐藏原生任务栏", L"仅在软件运行期间隐藏，退出软件自动完整恢复",
            settings_.hideTaskbar, HitKind::SwitchHideTaskbar);

    const float s2y = c1.bottom + 14.0f;
    brush_->SetColor(muted);
    const wchar_t* s2 = L"顶栏状态模块";
    rt->DrawTextW(s2, static_cast<UINT32>(wcslen(s2)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    const D2D1_RECT_F c2 = D2D1::RectF(body.left, s2y + 22.0f, body.right, s2y + 22.0f + 168.0f);
    DrawInsetCard(rt, c2);

    struct ModSpec {
        const wchar_t* title;
        const wchar_t* sub;
        bool on;
    };
    const ModSpec mods[6] = {
        {L"天气胶囊",     L"温度与预报入口",   settings_.topBarShowWeather},
        {L"网络 / Wi-Fi", L"连接状态与切网",   settings_.topBarShowNetwork},
        {L"音量控制",     L"快捷滑块与静音",   settings_.topBarShowVolume},
        {L"电池电量",     L"百分比与电源模式", settings_.topBarShowBattery},
        {L"输入法指示",   L"中/英状态徽标",    settings_.topBarShowIme},
        {L"时钟显示秒数", L"精确到秒实时时间", settings_.topBarShowSeconds},
    };

    const float colW = (c2.right - c2.left) * 0.5f;
    const float rowH = 56.0f;
    const float midX = c2.left + colW;

    // Subtle internal grid dividers
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.06f) : Rgba(15, 23, 42, 0.055f));
    rt->DrawLine(D2D1::Point2F(midX, c2.top + 12.0f), D2D1::Point2F(midX, c2.bottom - 12.0f), brush_.Get(), 1.0f);
    rt->DrawLine(D2D1::Point2F(c2.left + 14.0f, c2.top + rowH + 0.5f), D2D1::Point2F(c2.right - 14.0f, c2.top + rowH + 0.5f), brush_.Get(), 1.0f);
    rt->DrawLine(D2D1::Point2F(c2.left + 14.0f, c2.top + rowH * 2.0f + 0.5f), D2D1::Point2F(c2.right - 14.0f, c2.top + rowH * 2.0f + 0.5f), brush_.Get(), 1.0f);

    for (int i = 0; i < 6; ++i) {
        const int col = i % 2;
        const int row = i / 2;
        const float x0 = c2.left + col * colW;
        const float y0 = c2.top + row * rowH;
        const D2D1_RECT_F cell = D2D1::RectF(x0, y0, x0 + colW, y0 + rowH);

        brush_->SetColor(fg);
        rt->DrawTextW(mods[i].title, static_cast<UINT32>(wcslen(mods[i].title)), fontRowTitle_.Get(),
                      D2D1::RectF(cell.left + 14.0f, cell.top + 9.0f, cell.right - 64.0f, cell.top + 28.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(mods[i].sub, static_cast<UINT32>(wcslen(mods[i].sub)), fontRowSub_.Get(),
                      D2D1::RectF(cell.left + 14.0f, cell.top + 29.0f, cell.right - 64.0f, cell.top + 47.0f), brush_.Get());

        const float cy = (cell.top + cell.bottom) * 0.5f;
        const D2D1_RECT_F swRc = D2D1::RectF(cell.right - 52.0f, cy - 11.0f, cell.right - 14.0f, cy + 11.0f);
        DrawSwitch(rt, swRc, mods[i].on);
        hits_.push_back({HitKind::SwitchTopBarModule, D2D1::RectF(swRc.left - 8.0f, swRc.top - 8.0f, swRc.right + 8.0f, swRc.bottom + 8.0f), i});
    }
}

void SettingsWindow::DrawTabSystem(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);

    brush_->SetColor(muted);
    rt->DrawTextW(L"启动与行为", 5, fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top, body.right, body.top + 18.0f), brush_.Get());

    const D2D1_RECT_F c1 = D2D1::RectF(body.left, body.top + 22.0f, body.right, body.top + 22.0f + 116.0f);
    DrawInsetCard(rt, c1);

    // Row 1: Launch at login
    const D2D1_RECT_F r1 = D2D1::RectF(c1.left, c1.top, c1.right, c1.top + 58.0f);
    brush_->SetColor(fg);
    rt->DrawTextW(L"开机自动启动", 6, fontRowTitle_.Get(), D2D1::RectF(r1.left + 14.0f, r1.top + 9.0f, r1.right - 80.0f, r1.top + 29.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* loginSub = L"仅保留唯一一条纯净注册表启动项，无重复项";
    rt->DrawTextW(loginSub, static_cast<UINT32>(wcslen(loginSub)), fontRowSub_.Get(), D2D1::RectF(r1.left + 14.0f, r1.top + 30.0f, r1.right - 80.0f, r1.top + 49.0f), brush_.Get());
    const float swY = (r1.top + r1.bottom) * 0.5f;
    const D2D1_RECT_F swRc = D2D1::RectF(r1.right - 52.0f, swY - 11.0f, r1.right - 14.0f, swY + 11.0f);
    DrawSwitch(rt, swRc, settings_.launchAtLogin);
    hits_.push_back({HitKind::SwitchLaunchAtLogin, D2D1::RectF(swRc.left - 8.0f, swRc.top - 8.0f, swRc.right + 8.0f, swRc.bottom + 8.0f), 0});

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
    rt->DrawLine(D2D1::Point2F(c1.left + 14.0f, r1.bottom + 0.5f), D2D1::Point2F(c1.right - 14.0f, r1.bottom + 0.5f), brush_.Get(), 1.0f);

    auto drawBtn = [&](const D2D1_RECT_F& btn, const wchar_t* label, HitKind hk) {
        const bool hov = (hoverKind_ == hk);
        brush_->SetColor(hov ? Rgba(0, 122, 255, isDark_ ? 0.24f : 0.12f) : (isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(255, 255, 255, 0.92f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(btn, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(hov ? Rgba(0, 122, 255, 0.85f) : (isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.12f)));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(btn, 8.0f, 8.0f), brush_.Get(), 1.0f);
        brush_->SetColor(hov ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220)) : fg);
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fontCenterBold_.Get(), btn, brush_.Get());
        hits_.push_back({hk, btn, 0});
    };

    // Row 2: Organize folder (customizable!)
    const D2D1_RECT_F r2 = D2D1::RectF(c1.left, r1.bottom, c1.right, c1.bottom);
    const bool hasCustomDir = !settings_.organizeStorageDir.empty();
    const float rightBtnsLeft = hasCustomDir ? (r2.right - 158.0f) : (r2.right - 98.0f);
    brush_->SetColor(fg);
    const wchar_t* orgTitle = L"桌面收纳目录";
    rt->DrawTextW(orgTitle, static_cast<UINT32>(wcslen(orgTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(r2.left + 14.0f, r2.top + 9.0f, rightBtnsLeft - 8.0f, r2.top + 29.0f), brush_.Get());
    brush_->SetColor(muted);
    const std::wstring dirLabel = hasCustomDir
        ? AppLauncher::Utf8ToWide(settings_.organizeStorageDir)
        : L"Documents\\DeskGrid收纳（默认）";
    rt->DrawTextW(dirLabel.c_str(), static_cast<UINT32>(dirLabel.size()), fontRowSub_.Get(),
                  D2D1::RectF(r2.left + 14.0f, r2.top + 30.0f, rightBtnsLeft - 8.0f, r2.top + 49.0f), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (hasCustomDir) {
        drawBtn(D2D1::RectF(r2.right - 150.0f, r2.top + 14.0f, r2.right - 98.0f, r2.top + 44.0f), L"默认", HitKind::BtnResetOrganizeDir);
    }
    drawBtn(D2D1::RectF(r2.right - 92.0f, r2.top + 14.0f, r2.right - 14.0f, r2.top + 44.0f), L"选择目录", HitKind::BtnBrowseOrganizeDir);

    // Config backup & maintenance
    const float s2y = c1.bottom + 14.0f;
    brush_->SetColor(muted);
    const wchar_t* s2Title = L"配置备份与维护";
    rt->DrawTextW(s2Title, static_cast<UINT32>(wcslen(s2Title)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    const D2D1_RECT_F c2 = D2D1::RectF(body.left, s2y + 22.0f, body.right, s2y + 22.0f + 174.0f);
    DrawInsetCard(rt, c2);

    // Row 1: Export / Import
    const D2D1_RECT_F bRow = D2D1::RectF(c2.left, c2.top, c2.right, c2.top + 58.0f);
    brush_->SetColor(fg);
    const wchar_t* bkTitle = L"配置一键备份与恢复";
    rt->DrawTextW(bkTitle, static_cast<UINT32>(wcslen(bkTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(bRow.left + 14.0f, bRow.top + 9.0f, bRow.right - 190.0f, bRow.top + 29.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* bkSub = L"导出或导入 Dock、小组件、快捷键与全部偏好";
    rt->DrawTextW(bkSub, static_cast<UINT32>(wcslen(bkSub)), fontRowSub_.Get(),
                  D2D1::RectF(bRow.left + 14.0f, bRow.top + 30.0f, bRow.right - 190.0f, bRow.top + 49.0f), brush_.Get());
    drawBtn(D2D1::RectF(bRow.right - 178.0f, bRow.top + 14.0f, bRow.right - 100.0f, bRow.top + 44.0f), L"导出配置", HitKind::BtnExportConfig);
    drawBtn(D2D1::RectF(bRow.right - 92.0f, bRow.top + 14.0f, bRow.right - 14.0f, bRow.top + 44.0f), L"导入配置", HitKind::BtnImportConfig);

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
    rt->DrawLine(D2D1::Point2F(c2.left + 14.0f, bRow.bottom + 0.5f), D2D1::Point2F(c2.right - 14.0f, bRow.bottom + 0.5f), brush_.Get(), 1.0f);

    // Row 2: Config dir
    const D2D1_RECT_F m1 = D2D1::RectF(c2.left, bRow.bottom, c2.right, bRow.bottom + 58.0f);
    brush_->SetColor(fg);
    rt->DrawTextW(L"本地配置文件", 6, fontRowTitle_.Get(), D2D1::RectF(m1.left + 14.0f, m1.top + 9.0f, m1.right - 110.0f, m1.top + 29.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* cfgPathSub = L"%APPDATA%\\deskgrid-dock-native\\deskgrid-data.json";
    rt->DrawTextW(cfgPathSub, static_cast<UINT32>(wcslen(cfgPathSub)), fontRowSub_.Get(), D2D1::RectF(m1.left + 14.0f, m1.top + 30.0f, m1.right - 110.0f, m1.top + 49.0f), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    drawBtn(D2D1::RectF(m1.right - 96.0f, m1.top + 14.0f, m1.right - 14.0f, m1.top + 44.0f), L"打开目录", HitKind::BtnOpenConfigDir);

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
    rt->DrawLine(D2D1::Point2F(c2.left + 14.0f, m1.bottom + 0.5f), D2D1::Point2F(c2.right - 14.0f, m1.bottom + 0.5f), brush_.Get(), 1.0f);

    // Row 3: Reload config
    const D2D1_RECT_F m2 = D2D1::RectF(c2.left, m1.bottom, c2.right, c2.bottom);
    brush_->SetColor(fg);
    rt->DrawTextW(L"重新加载配置", 6, fontRowTitle_.Get(), D2D1::RectF(m2.left + 14.0f, m2.top + 9.0f, m2.right - 110.0f, m2.top + 29.0f), brush_.Get());
    brush_->SetColor(muted);
    rt->DrawTextW(L"立即从磁盘同步最新图标与参数设置", 16, fontRowSub_.Get(), D2D1::RectF(m2.left + 14.0f, m2.top + 30.0f, m2.right - 110.0f, m2.top + 49.0f), brush_.Get());
    drawBtn(D2D1::RectF(m2.right - 96.0f, m2.top + 14.0f, m2.right - 14.0f, m2.top + 44.0f), L"重新加载", HitKind::BtnReloadConfig);
}

void SettingsWindow::DrawTabShortcuts(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F blue = isDark_ ? Rgba(96, 165, 250, 1.0f) : Rgba(0, 102, 220, 1.0f);

    // Section 1 Header + Reset button
    const wchar_t* s1Label = L"全局快捷键（点击录制，Esc 取消，Backspace 清空）";
    brush_->SetColor(muted);
    rt->DrawTextW(s1Label, static_cast<UINT32>(wcslen(s1Label)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top + 2.0f, body.right - 78.0f, body.top + 20.0f), brush_.Get());

    const D2D1_RECT_F resetRc = D2D1::RectF(body.right - 72.0f, body.top, body.right, body.top + 22.0f);
    const bool resetHov = (hoverKind_ == HitKind::BtnResetShortcuts);
    brush_->SetColor(resetHov ? Rgba(0, 122, 255, isDark_ ? 0.24f : 0.14f) : (isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.05f)));
    rt->FillRoundedRectangle(D2D1::RoundedRect(resetRc, 6.0f, 6.0f), brush_.Get());
    brush_->SetColor(resetHov ? blue : muted);
    const wchar_t* resetTxt = L"恢复默认";
    rt->DrawTextW(resetTxt, static_cast<UINT32>(wcslen(resetTxt)), fontBadge_.Get(), resetRc, brush_.Get());
    hits_.push_back({HitKind::BtnResetShortcuts, resetRc, 0});

    // Card 1: Global Hotkeys (3 rows * 48 DIP = 144 DIP)
    const D2D1_RECT_F c1 = D2D1::RectF(body.left, body.top + 28.0f, body.right, body.top + 28.0f + 144.0f);
    DrawInsetCard(rt, c1);

    auto drawHotkeyRow = [&](float y0, bool sep, const wchar_t* title, const wchar_t* sub,
                             const std::string& val, HitKind hk) {
        if (sep) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
            rt->DrawLine(D2D1::Point2F(c1.left + 14.0f, y0 + 0.5f), D2D1::Point2F(c1.right - 14.0f, y0 + 0.5f), brush_.Get(), 1.0f);
        }
        brush_->SetColor(fg);
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fontRowTitle_.Get(),
                      D2D1::RectF(c1.left + 14.0f, y0 + 6.0f, c1.right - 180.0f, y0 + 25.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), fontRowSub_.Get(),
                      D2D1::RectF(c1.left + 14.0f, y0 + 25.0f, c1.right - 180.0f, y0 + 42.0f), brush_.Get());

        const bool recording = (recordingHotkey_ == hk);
        const bool hov = (hoverKind_ == hk);
        const D2D1_RECT_F pill = D2D1::RectF(c1.right - 166.0f, y0 + 10.0f, c1.right - 14.0f, y0 + 38.0f);
        if (recording) {
            brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.24f : 0.13f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(Rgba(0, 122, 255, 0.90f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush_.Get(), 1.3f);
        } else {
            brush_->SetColor(hov ? Rgba(0, 122, 255, isDark_ ? 0.16f : 0.09f) : (isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.055f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(hov ? Rgba(0, 122, 255, 0.65f) : (isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.11f)));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush_.Get(), 1.0f);
        }
        const std::wstring txt = recording
            ? L"请按下组合键…"
            : (val.empty() ? L"未设置" : AppLauncher::Utf8ToWide(val));
        brush_->SetColor(recording ? blue : (val.empty() ? muted : fg));
        rt->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()),
                      (recording || !val.empty()) ? fontCenterBold_.Get() : fontCenter_.Get(),
                      pill, brush_.Get());
        hits_.push_back({hk, pill, 0});
    };

    drawHotkeyRow(c1.top, false, L"呼出快速启动搜索框", L"全局呼出 Spotlight 搜索、计算与文件夹预览",
                  settings_.spotlightShortcut, HitKind::HotkeySpotlight);
    drawHotkeyRow(c1.top + 48.0f, true, L"打开设置面板", L"随时呼出 DeskGrid 设置窗口",
                  settings_.settingsShortcut, HitKind::HotkeySettings);
    drawHotkeyRow(c1.top + 96.0f, true, L"呼出 / 切换 Dock 栏", L"在全屏或隐藏时快速显示 Dock",
                  settings_.dockRevealShortcut, HitKind::HotkeyDockReveal);

    // Section 2 Header
    const float s2y = c1.bottom + 18.0f;
    const wchar_t* s2Label = L"Dock 鼠标手势";
    brush_->SetColor(muted);
    rt->DrawTextW(s2Label, static_cast<UINT32>(wcslen(s2Label)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    // Card 2: Mouse Gestures (3 rows * 54 DIP = 162 DIP)
    const D2D1_RECT_F c2 = D2D1::RectF(body.left, s2y + 24.0f, body.right, s2y + 24.0f + 162.0f);
    DrawInsetCard(rt, c2);

    // Row 1: New window trigger cycler
    {
        const float y0 = c2.top;
        const wchar_t* t1 = L"新开应用窗口方式";
        const wchar_t* sub1 = L"点击右侧按钮切换已运行应用的新开窗口手势";
        brush_->SetColor(fg);
        rt->DrawTextW(t1, static_cast<UINT32>(wcslen(t1)), fontRowTitle_.Get(),
                      D2D1::RectF(c2.left + 14.0f, y0 + 8.0f, c2.right - 180.0f, y0 + 27.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(sub1, static_cast<UINT32>(wcslen(sub1)), fontRowSub_.Get(),
                      D2D1::RectF(c2.left + 14.0f, y0 + 27.0f, c2.right - 180.0f, y0 + 45.0f), brush_.Get());

        const bool hov = (hoverKind_ == HitKind::CycleNewWindowTrigger);
        const D2D1_RECT_F pill = D2D1::RectF(c2.right - 166.0f, y0 + 13.0f, c2.right - 14.0f, y0 + 41.0f);
        brush_->SetColor(hov ? Rgba(0, 122, 255, isDark_ ? 0.24f : 0.12f) : (isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(255, 255, 255, 0.92f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(hov ? Rgba(0, 122, 255, 0.80f) : (isDark_ ? Rgba(255, 255, 255, 0.15f) : Rgba(15, 23, 42, 0.12f)));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush_.Get(), 1.0f);
        const wchar_t* lbl = NewWindowTriggerLabel(settings_.newWindowTrigger);
        brush_->SetColor(hov ? blue : fg);
        rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fontCenterBold_.Get(), pill, brush_.Get());
        hits_.push_back({HitKind::CycleNewWindowTrigger, pill, 0});
    }

    auto drawSwitchRow = [&](float y0, const wchar_t* title, const wchar_t* sub, bool onVal, HitKind swKind) {
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
        rt->DrawLine(D2D1::Point2F(c2.left + 14.0f, y0 + 0.5f), D2D1::Point2F(c2.right - 14.0f, y0 + 0.5f), brush_.Get(), 1.0f);
        brush_->SetColor(fg);
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fontRowTitle_.Get(),
                      D2D1::RectF(c2.left + 14.0f, y0 + 8.0f, c2.right - 80.0f, y0 + 27.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), fontRowSub_.Get(),
                      D2D1::RectF(c2.left + 14.0f, y0 + 27.0f, c2.right - 80.0f, y0 + 45.0f), brush_.Get());
        const float cy = y0 + 27.0f;
        const D2D1_RECT_F swRc = D2D1::RectF(c2.right - 52.0f, cy - 11.0f, c2.right - 14.0f, cy + 11.0f);
        DrawSwitch(rt, swRc, onVal);
        hits_.push_back({swKind, D2D1::RectF(swRc.left - 8.0f, swRc.top - 8.0f, swRc.right + 8.0f, swRc.bottom + 8.0f), 0});
    };

    drawSwitchRow(c2.top + 54.0f, L"多窗口悬停预览浮卡", L"悬停已运行图标时展开窗口与双开账号列表",
                  settings_.hoverSwitcherEnabled, HitKind::SwitchHoverSwitcher);
    drawSwitchRow(c2.top + 108.0f, L"Dock 图标拖拽排序", L"按住 Dock 应用图标左右拖动调整顺序",
                  settings_.dragReorderEnabled, HitKind::SwitchDragReorder);
}

void SettingsWindow::DrawTabAbout(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);

    const UpdateCheckResult upd = UpdateChecker::Instance().LatestResult();

    const D2D1_RECT_F hero = D2D1::RectF(body.left, body.top + 4.0f, body.right, body.top + 102.0f);
    FillGradRect(rt, hero, kCardRadius, Rgba(0, 122, 255, isDark_ ? 0.22f : 0.12f), Rgba(88, 86, 214, isDark_ ? 0.20f : 0.10f), true);
    brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.30f : 0.18f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(hero, kCardRadius, kCardRadius), brush_.Get(), 1.0f);

    const D2D1_RECT_F hIc = D2D1::RectF(hero.left + 16.0f, hero.top + 23.0f, hero.left + 68.0f, hero.top + 75.0f);
    FillGradRect(rt, hIc, 12.0f, Rgba(56, 189, 248), Rgba(59, 79, 216), true);
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.28f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hIc.left + 0.5f, hIc.top + 0.5f, hIc.right - 0.5f, hIc.bottom - 0.5f), 11.5f, 11.5f), brush_.Get(), 1.0f);
    // 2x2 frosted bento grid matching dock-grid-prism icon
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hIc.left + 12.0f, hIc.top + 10.0f, hIc.left + 24.0f, hIc.top + 22.0f), 3.0f, 3.0f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.72f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hIc.left + 28.0f, hIc.top + 10.0f, hIc.left + 40.0f, hIc.top + 22.0f), 3.0f, 3.0f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.52f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hIc.left + 12.0f, hIc.top + 25.0f, hIc.left + 24.0f, hIc.top + 32.0f), 2.2f, 2.2f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.88f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hIc.left + 28.0f, hIc.top + 25.0f, hIc.left + 40.0f, hIc.top + 32.0f), 2.2f, 2.2f), brush_.Get());
    // Floating liquid glass dock pill
    const D2D1_RECT_F hDock = D2D1::RectF(hIc.left + 8.0f, hIc.top + 35.5f, hIc.right - 8.0f, hIc.top + 43.5f);
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.36f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(hDock, 4.0f, 4.0f), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.45f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(hDock, 4.0f, 4.0f), brush_.Get(), 0.75f);
    for (int d = 0; d < 4; ++d) {
        const float cx = hDock.left + 7.5f + d * 7.0f;
        brush_->SetColor(D2D1::ColorF(1, 1, 1, d == 1 ? 1.0f : 0.86f));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, (hDock.top + hDock.bottom) * 0.5f), d == 1 || d == 2 ? 2.1f : 1.9f, d == 1 || d == 2 ? 2.1f : 1.9f), brush_.Get());
    }

    const wchar_t* heroTitle = L"DeskGrid";
    brush_->SetColor(fg);
    rt->DrawTextW(heroTitle, static_cast<UINT32>(wcslen(heroTitle)), fontHeroTitle_.Get(),
                  D2D1::RectF(hero.left + 84.0f, hero.top + 15.0f, hero.right - 116.0f, hero.top + 39.0f), brush_.Get());
    const wchar_t* heroSub = L"版本 v1.0.1 · 纯原生 Win32 + Direct2D";
    brush_->SetColor(muted);
    rt->DrawTextW(heroSub, static_cast<UINT32>(wcslen(heroSub)), fontRowSub_.Get(),
                  D2D1::RectF(hero.left + 84.0f, hero.top + 39.0f, hero.right - 116.0f, hero.top + 57.0f), brush_.Get());

    const wchar_t* pills[3] = {L"C++20 零 Electron", L"~20 MB 内存", L"200Hz 高刷同步"};
    const float pw[3] = {104.0f, 80.0f, 92.0f};
    float px = hero.left + 84.0f;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F pRc = D2D1::RectF(px, hero.top + 63.0f, px + pw[i], hero.top + 85.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(255, 255, 255, 0.78f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(pRc, 11.0f, 11.0f), brush_.Get());
        brush_->SetColor(isDark_ ? Rgba(226, 232, 240) : Rgba(30, 41, 59));
        rt->DrawTextW(pills[i], static_cast<UINT32>(wcslen(pills[i])), fontBadge_.Get(), pRc, brush_.Get());
        px += pw[i] + 5.0f;
    }

    // Update action button on right side of hero card
    const D2D1_RECT_F updBtn = D2D1::RectF(hero.right - 104.0f, hero.top + 33.0f, hero.right - 14.0f, hero.top + 65.0f);
    if (upd.state == UpdateState::UpdateAvailable) {
        const bool hov = (hoverKind_ == HitKind::BtnDownloadUpdate);
        brush_->SetColor(hov ? Rgba(0, 102, 224) : Rgba(0, 122, 255));
        rt->FillRoundedRectangle(D2D1::RoundedRect(updBtn, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        const wchar_t* txt = L"立即下载";
        rt->DrawTextW(txt, static_cast<UINT32>(wcslen(txt)), fontCenterBold_.Get(), updBtn, brush_.Get());
        hits_.push_back({HitKind::BtnDownloadUpdate, updBtn, 0});
    } else if (upd.state == UpdateState::Checking) {
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(255, 255, 255, 0.65f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(updBtn, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(updBtn, 8.0f, 8.0f), brush_.Get(), 1.0f);
        brush_->SetColor(muted);
        const wchar_t* txt = L"检查中…";
        rt->DrawTextW(txt, static_cast<UINT32>(wcslen(txt)), fontCenterBold_.Get(), updBtn, brush_.Get());
    } else {
        const bool hov = (hoverKind_ == HitKind::BtnCheckUpdate);
        brush_->SetColor(hov
            ? Rgba(0, 122, 255, isDark_ ? 0.24f : 0.12f)
            : (isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(255, 255, 255, 0.92f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(updBtn, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(hov
            ? Rgba(0, 122, 255, 0.85f)
            : (isDark_ ? Rgba(255, 255, 255, 0.18f) : Rgba(15, 23, 42, 0.12f)));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(updBtn, 8.0f, 8.0f), brush_.Get(), 1.0f);
        brush_->SetColor(hov ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220)) : fg);
        const wchar_t* txt = L"检查更新";
        rt->DrawTextW(txt, static_cast<UINT32>(wcslen(txt)), fontCenterBold_.Get(), updBtn, brush_.Get());
        hits_.push_back({HitKind::BtnCheckUpdate, updBtn, 0});
    }

    // Section 1: 应用简介
    const float s1y = hero.bottom + 14.0f;
    const wchar_t* s1Label = L"应用简介";
    brush_->SetColor(muted);
    rt->DrawTextW(s1Label, static_cast<UINT32>(wcslen(s1Label)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s1y, body.right, s1y + 18.0f), brush_.Get());
    const D2D1_RECT_F introCard = D2D1::RectF(body.left, s1y + 22.0f, body.right, s1y + 22.0f + 68.0f);
    DrawInsetCard(rt, introCard);
    const wchar_t* introText =
        L"DeskGrid 是一款为 Windows 打造的轻量级 macOS 风格桌面 Dock 与顶部状态栏工具，"
        L"采用纯原生 C++20 + Win32 + Direct2D 渲染引擎，兼顾高帧率动效与极低内存占用。";
    brush_->SetColor(isDark_ ? Rgba(226, 232, 240, 0.94f) : Rgba(51, 65, 85, 0.94f));
    rt->DrawTextW(introText, static_cast<UINT32>(wcslen(introText)),
                  fontWrapSub_ ? fontWrapSub_.Get() : fontRowSub_.Get(),
                  D2D1::RectF(introCard.left + 16.0f, introCard.top + 10.0f, introCard.right - 16.0f, introCard.bottom - 10.0f),
                  brush_.Get());

    // Section 2: 版本与运行环境
    const float s2y = introCard.bottom + 14.0f;
    const wchar_t* s2Label = L"版本与运行环境";
    brush_->SetColor(muted);
    rt->DrawTextW(s2Label, static_cast<UINT32>(wcslen(s2Label)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());
    const D2D1_RECT_F envCard = D2D1::RectF(body.left, s2y + 22.0f, body.right, s2y + 22.0f + 168.0f);
    DrawInsetCard(rt, envCard);

    const double hz = callbacks_.getDisplayHz ? callbacks_.getDisplayHz() : 200.0;
    const double mb = callbacks_.getPrivateMemMB ? callbacks_.getPrivateMemMB() : QueryOwnPrivateMB();
    wchar_t runtimeBuf[64]{};
    swprintf_s(runtimeBuf, L"%.0fHz · %.1f MB", hz > 0.0 ? hz : 200.0, mb);

    std::wstring verVal = L"v1.0.1";
    D2D1_COLOR_F verColor = muted;
    if (upd.state == UpdateState::UpdateAvailable && !upd.latestVersion.empty()) {
        verVal = L"v1.0.1 → 发现新版本 v" + AppLauncher::Utf8ToWide(upd.latestVersion);
        verColor = isDark_ ? Rgba(96, 165, 250) : Rgba(0, 102, 220);
    } else if (upd.state == UpdateState::Checking) {
        verVal = L"v1.0.1 · 正在检查更新…";
        verColor = isDark_ ? Rgba(251, 191, 36) : Rgba(180, 83, 9);
    } else if (upd.state == UpdateState::UpToDate) {
        verVal = L"v1.0.1 · 已是最新版本";
        verColor = isDark_ ? Rgba(110, 231, 183) : Rgba(4, 120, 87);
    } else if (upd.state == UpdateState::Error) {
        verVal = L"v1.0.1 · 检查失败，可重试";
    }

    const wchar_t* envTitles[4] = {L"当前版本", L"官方网站", L"核心架构", L"实时运行状态"};
    const std::wstring envVals[4] = {
        verVal,
        L"www.rainyfun.com",
        L"C++20 · Win32 · Direct2D（零 Electron）",
        runtimeBuf,
    };
    const D2D1_COLOR_F envColors[4] = {
        verColor,
        (hoverKind_ == HitKind::BtnOpenWebsite)
            ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 85, 200))
            : (isDark_ ? Rgba(96, 165, 250) : Rgba(0, 122, 255)),
        muted,
        isDark_ ? Rgba(110, 231, 183) : Rgba(4, 120, 87),
    };
    for (int i = 0; i < 4; ++i) {
        const float y0 = envCard.top + i * 42.0f;
        if (i > 0) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
            rt->DrawLine(D2D1::Point2F(envCard.left + 14.0f, y0 + 0.5f), D2D1::Point2F(envCard.right - 14.0f, y0 + 0.5f), brush_.Get(), 1.0f);
        }
        brush_->SetColor(fg);
        rt->DrawTextW(envTitles[i], static_cast<UINT32>(wcslen(envTitles[i])), fontRowTitle_.Get(),
                      D2D1::RectF(envCard.left + 14.0f, y0, envCard.left + 150.0f, y0 + 42.0f), brush_.Get());
        brush_->SetColor(envColors[i]);
        const D2D1_RECT_F valRc = D2D1::RectF(envCard.left + 155.0f, y0, envCard.right - 14.0f, y0 + 42.0f);
        rt->DrawTextW(envVals[i].c_str(), static_cast<UINT32>(envVals[i].size()), fontValueRight_.Get(),
                      valRc, brush_.Get());
        if (i == 1) {
            hits_.push_back({HitKind::BtnOpenWebsite, D2D1::RectF(envCard.right - 160.0f, y0, envCard.right - 10.0f, y0 + 42.0f), 0});
        }
    }
}

void SettingsWindow::DrawTabSearchIndex(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);

    auto drawBtn = [&](const D2D1_RECT_F& btn, const wchar_t* label, HitKind hk, int idx = 0) {
        const bool hov = (hoverKind_ == hk && hoverIndex_ == idx);
        brush_->SetColor(hov
            ? Rgba(0, 122, 255, isDark_ ? 0.24f : 0.12f)
            : (isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(255, 255, 255, 0.92f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(btn, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(hov
            ? Rgba(0, 122, 255, 0.85f)
            : (isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.12f)));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(btn, 8.0f, 8.0f), brush_.Get(), 1.0f);
        brush_->SetColor(hov ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220)) : fg);
        rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fontCenterBold_.Get(), btn, brush_.Get());
        hits_.push_back({hk, btn, idx});
    };

    // Section 1: Engine status & rebuild
    brush_->SetColor(muted);
    const wchar_t* s1 = L"索引引擎与实时监听";
    rt->DrawTextW(s1, static_cast<UINT32>(wcslen(s1)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, body.top, body.right, body.top + 18.0f), brush_.Get());

    const D2D1_RECT_F c1 = D2D1::RectF(body.left, body.top + 22.0f, body.right, body.top + 84.0f);
    DrawInsetCard(rt, c1);

    const size_t cnt = callbacks_.getIndexedCount ? callbacks_.getIndexedCount() : 48320;
    const bool scanning = callbacks_.isIndexScanning ? callbacks_.isIndexScanning() : false;
    const bool watching = callbacks_.isIndexWatching ? callbacks_.isIndexWatching() : true;

    brush_->SetColor(fg);
    const wchar_t* title1 = L"本地文件预索引";
    rt->DrawTextW(title1, static_cast<UINT32>(wcslen(title1)), fontRowTitle_.Get(),
                  D2D1::RectF(c1.left + 14.0f, c1.top + 10.0f, c1.right - 124.0f, c1.top + 30.0f), brush_.Get());

    wchar_t statusBuf[128]{};
    if (scanning) {
        swprintf_s(statusBuf, L"正在后台重建索引…（已索引 %zu 项）", cnt);
    } else if (watching) {
        swprintf_s(statusBuf, L"已索引 %zu 项 · 实时监听已开启（新建/重命名/删除秒同步）", cnt);
    } else {
        swprintf_s(statusBuf, L"已索引 %zu 项 · 等待实时监听就绪", cnt);
    }
    brush_->SetColor(scanning ? Rgba(245, 158, 11) : (watching ? (isDark_ ? Rgba(110, 231, 183) : Rgba(4, 120, 87)) : muted));
    rt->DrawTextW(statusBuf, static_cast<UINT32>(wcslen(statusBuf)), fontRowSub_.Get(),
                  D2D1::RectF(c1.left + 14.0f, c1.top + 31.0f, c1.right - 124.0f, c1.top + 51.0f), brush_.Get());

    drawBtn(D2D1::RectF(c1.right - 110.0f, c1.top + 16.0f, c1.right - 14.0f, c1.top + 46.0f),
            L"立即重建索引", HitKind::BtnRebuildIndex, 0);

    // Section 2: Fixed drives chips
    const float s2y = c1.bottom + 14.0f;
    brush_->SetColor(muted);
    const wchar_t* s2 = L"扫描磁盘范围";
    rt->DrawTextW(s2, static_cast<UINT32>(wcslen(s2)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s2y, body.right, s2y + 18.0f), brush_.Get());

    const D2D1_RECT_F c2 = D2D1::RectF(body.left, s2y + 22.0f, body.right, s2y + 94.0f);
    DrawInsetCard(rt, c2);

    brush_->SetColor(fg);
    const wchar_t* dTitle = L"选择参与索引的本地盘符";
    rt->DrawTextW(dTitle, static_cast<UINT32>(wcslen(dTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(c2.left + 14.0f, c2.top + 9.0f, c2.left + 210.0f, c2.top + 28.0f), brush_.Get());
    brush_->SetColor(muted);
    const wchar_t* dHint = L"取消或勾选后自动重建索引";
    rt->DrawTextW(dHint, static_cast<UINT32>(wcslen(dHint)), fontRowSub_.Get(),
                  D2D1::RectF(c2.right - 180.0f, c2.top + 9.0f, c2.right - 14.0f, c2.top + 28.0f), brush_.Get());

    if (fixedDrives_.empty()) {
        fixedDrives_ = FileIndex::EnumerateFixedDrives();
    }
    const bool allDefault = settings_.indexDrives.empty();
    float dx = c2.left + 14.0f;
    const float dy = c2.top + 35.0f;
    for (size_t i = 0; i < fixedDrives_.size(); ++i) {
        if (fixedDrives_[i].empty()) continue;
        const std::string drvKey(1, static_cast<char>(fixedDrives_[i][0]));
        const bool on = allDefault ||
            (std::find(settings_.indexDrives.begin(), settings_.indexDrives.end(), drvKey) != settings_.indexDrives.end());
        const bool hov = (hoverKind_ == HitKind::DriveChip && hoverIndex_ == static_cast<int>(i));
        const D2D1_RECT_F chip = D2D1::RectF(dx, dy, dx + 56.0f, dy + 26.0f);
        if (chip.right > c2.right - 12.0f) break;
        brush_->SetColor(on
            ? (hov ? Rgba(0, 108, 232) : Rgba(0, 122, 255, 0.96f))
            : (isDark_ ? Rgba(255, 255, 255, hov ? 0.14f : 0.08f) : Rgba(15, 23, 42, hov ? 0.10f : 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(chip, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(on ? D2D1::ColorF(1, 1, 1, 1) : fg);
        const std::wstring lbl = fixedDrives_[i] + L": 盘";
        rt->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), fontBadge_.Get(), chip, brush_.Get());
        hits_.push_back({HitKind::DriveChip, chip, static_cast<int>(i)});
        dx += 64.0f;
    }

    // Section 3: Excluded directories
    const float s3y = c2.bottom + 14.0f;
    brush_->SetColor(muted);
    const wchar_t* s3 = L"自定义排除目录";
    rt->DrawTextW(s3, static_cast<UINT32>(wcslen(s3)), fontSection_.Get(),
                  D2D1::RectF(body.left + 4.0f, s3y, body.right, s3y + 18.0f), brush_.Get());

    const D2D1_RECT_F c3 = D2D1::RectF(body.left, s3y + 22.0f, body.right, s3y + 190.0f);
    DrawInsetCard(rt, c3);

    const D2D1_RECT_F hdr = D2D1::RectF(c3.left, c3.top, c3.right, c3.top + 46.0f);
    brush_->SetColor(fg);
    const wchar_t* exTitle = L"跳过以下目录及其所有子文件";
    rt->DrawTextW(exTitle, static_cast<UINT32>(wcslen(exTitle)), fontRowTitle_.Get(),
                  D2D1::RectF(hdr.left + 14.0f, hdr.top, hdr.right - 110.0f, hdr.bottom), brush_.Get());
    drawBtn(D2D1::RectF(hdr.right - 98.0f, hdr.top + 9.0f, hdr.right - 14.0f, hdr.top + 37.0f),
            L"+ 添加目录", HitKind::BtnAddExcludeDir, 0);

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
    rt->DrawLine(D2D1::Point2F(c3.left + 14.0f, hdr.bottom + 0.5f), D2D1::Point2F(c3.right - 14.0f, hdr.bottom + 0.5f), brush_.Get(), 1.0f);

    if (settings_.indexExcludedDirs.empty()) {
        brush_->SetColor(muted);
        const wchar_t* emptyTxt = L"暂未添加排除目录（Windows、node_modules、.git 等已默认跳过）";
        rt->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), fontCenter_.Get(),
                      D2D1::RectF(c3.left + 16.0f, hdr.bottom + 8.0f, c3.right - 16.0f, c3.bottom - 8.0f), brush_.Get());
    } else {
        const size_t showN = (std::min)(settings_.indexExcludedDirs.size(), size_t{3});
        for (size_t i = 0; i < showN; ++i) {
            const float ry = hdr.bottom + 4.0f + static_cast<float>(i) * 34.0f;
            if (i > 0) {
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.05f) : Rgba(15, 23, 42, 0.05f));
                rt->DrawLine(D2D1::Point2F(c3.left + 14.0f, ry + 0.5f), D2D1::Point2F(c3.right - 14.0f, ry + 0.5f), brush_.Get(), 1.0f);
            }
            const std::wstring wp = AppLauncher::Utf8ToWide(settings_.indexExcludedDirs[i]);
            brush_->SetColor(fg);
            rt->DrawTextW(wp.c_str(), static_cast<UINT32>(wp.size()), fontRowSub_.Get(),
                          D2D1::RectF(c3.left + 14.0f, ry, c3.right - 72.0f, ry + 34.0f), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            drawBtn(D2D1::RectF(c3.right - 62.0f, ry + 5.0f, c3.right - 14.0f, ry + 29.0f),
                    L"移除", HitKind::BtnRemoveExcludeDir, static_cast<int>(i));
        }
        if (settings_.indexExcludedDirs.size() > 3) {
            wchar_t moreBuf[48]{};
            swprintf_s(moreBuf, L"+ 另有 %zu 个排除目录", settings_.indexExcludedDirs.size() - 3);
            brush_->SetColor(muted);
            rt->DrawTextW(moreBuf, static_cast<UINT32>(wcslen(moreBuf)), fontBadge_.Get(),
                          D2D1::RectF(c3.left + 14.0f, c3.bottom - 18.0f, c3.right - 14.0f, c3.bottom - 2.0f), brush_.Get());
        }
    }
}

void SettingsWindow::Render(bool updateWindow) {
    if (!surface_.RenderTarget()) return;
    EnsureResources();
    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return;

    hits_.clear();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const D2D1_RECT_F win = D2D1::RectF(kPad, kPad - 2.0f, kPad + kWinW, kPad - 2.0f + kWinH);

    // 1. Silky 8-pass soft ambient shadow (pure black, zero dark-mode grey halo banding)
    struct Sh { float ex; float ey; float oy; float a; };
    const Sh shs[] = {
        {8.5f, 7.5f, 5.5f, isDark_ ? 0.012f : 0.008f},
        {7.0f, 6.2f, 4.6f, isDark_ ? 0.015f : 0.010f},
        {5.6f, 5.0f, 3.8f, isDark_ ? 0.018f : 0.012f},
        {4.4f, 3.9f, 3.0f, isDark_ ? 0.022f : 0.015f},
        {3.3f, 2.9f, 2.3f, isDark_ ? 0.026f : 0.018f},
        {2.4f, 2.1f, 1.7f, isDark_ ? 0.030f : 0.020f},
        {1.6f, 1.4f, 1.1f, isDark_ ? 0.032f : 0.022f},
        {0.9f, 0.8f, 0.6f, isDark_ ? 0.034f : 0.024f},
    };
    for (const auto& s : shs) {
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, s.a));
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(win.left - s.ex, win.top + s.oy - s.ey * 0.35f,
                                          win.right + s.ex, win.bottom + s.oy + s.ey * 0.65f),
                              kWinRadius + s.ex * 0.4f, kWinRadius + s.ey * 0.4f),
            brush_.Get());
    }

    // 2. Clip to rounded Sequoia Liquid Glass window
    ComPtr<ID2D1RoundedRectangleGeometry> winGeo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(win, kWinRadius, kWinRadius), &winGeo))) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), winGeo.Get()), nullptr);

        // Right pane backdrop
        brush_->SetColor(isDark_ ? Rgba(22, 27, 38, kGlassOpacity) : Rgba(246, 248, 252, kGlassOpacity));
        rt->FillRectangle(win, brush_.Get());

        // Left frosted sidebar
        const D2D1_RECT_F sb = D2D1::RectF(win.left, win.top, win.left + kSidebarW, win.bottom);
        brush_->SetColor(isDark_ ? Rgba(12, 16, 24, 0.60f) : Rgba(234, 240, 248, 0.72f));
        rt->FillRectangle(sb, brush_.Get());
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.07f));
        rt->DrawLine(D2D1::Point2F(sb.right - 0.5f, win.top), D2D1::Point2F(sb.right - 0.5f, win.bottom), brush_.Get(), 1.0f);

        // Sidebar brand header (draggable!)
        const D2D1_RECT_F brandDrag = D2D1::RectF(sb.left, sb.top, sb.right, sb.top + 60.0f);
        hits_.push_back({HitKind::DragArea, brandDrag, 0});
        const D2D1_RECT_F bIc = D2D1::RectF(sb.left + 16.0f, sb.top + 18.0f, sb.left + 44.0f, sb.top + 46.0f);
        FillGradRect(rt, bIc, 7.0f, Rgba(56, 189, 248), Rgba(59, 79, 216), true);
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bIc.left + 6.5f, bIc.top + 5.5f, bIc.left + 12.5f, bIc.top + 11.5f), 1.6f, 1.6f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.72f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bIc.left + 15.5f, bIc.top + 5.5f, bIc.left + 21.5f, bIc.top + 11.5f), 1.6f, 1.6f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.54f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bIc.left + 6.5f, bIc.top + 13.5f, bIc.left + 12.5f, bIc.top + 17.5f), 1.2f, 1.2f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.88f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bIc.left + 15.5f, bIc.top + 13.5f, bIc.left + 21.5f, bIc.top + 17.5f), 1.2f, 1.2f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.38f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bIc.left + 4.5f, bIc.top + 19.8f, bIc.right - 4.5f, bIc.top + 23.6f), 1.9f, 1.9f), brush_.Get());

        const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
        const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.90f) : Rgba(100, 116, 139, 0.90f);
        brush_->SetColor(fg);
        rt->DrawTextW(L"DeskGrid 设置", 11, fontBrand_.Get(), D2D1::RectF(sb.left + 53.0f, sb.top + 17.0f, sb.right - 8.0f, sb.top + 34.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(L"v1.0.1", 6, fontBrandSub_.Get(), D2D1::RectF(sb.left + 53.0f, sb.top + 34.0f, sb.right - 8.0f, sb.top + 48.0f), brush_.Get());

        // Sidebar 8 category tabs
        const SettingsTab tabs[8] = {
            SettingsTab::Appearance,
            SettingsTab::Dock,
            SettingsTab::Bars,
            SettingsTab::Widgets,
            SettingsTab::System,
            SettingsTab::Shortcuts,
            SettingsTab::SearchIndex,
            SettingsTab::About,
        };
        for (int i = 0; i < 8; ++i) {
            const float ty = sb.top + 66.0f + i * 40.0f;
            const D2D1_RECT_F itemRc = D2D1::RectF(sb.left + 10.0f, ty, sb.right - 10.0f, ty + 35.0f);
            const bool active = (tabs[i] == activeTab_);
            const bool hov = (hoverKind_ == HitKind::Tab && hoverIndex_ == i);
            if (active) {
                brush_->SetColor(isDark_ ? Rgba(59, 130, 246, 0.22f) : Rgba(0, 122, 255, 0.13f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(itemRc, 9.0f, 9.0f), brush_.Get());
            } else if (hov) {
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(itemRc, 9.0f, 9.0f), brush_.Get());
            }
            const D2D1_RECT_F icRc = D2D1::RectF(itemRc.left + 8.0f, itemRc.top + 6.5f, itemRc.left + 30.0f, itemRc.top + 28.5f);
            DrawTabIcon(rt, tabs[i], icRc);
            brush_->SetColor(active ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220)) : fg);
            const wchar_t* lbl = TabLabel(tabs[i]);
            rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), active ? fontNavBold_.Get() : fontNav_.Get(),
                          D2D1::RectF(icRc.right + 9.0f, itemRc.top, itemRc.right - 6.0f, itemRc.bottom), brush_.Get());
            hits_.push_back({HitKind::Tab, itemRc, i});
        }

        // Sidebar bottom RAM readout
        const float footY = win.bottom - 40.0f;
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.07f));
        rt->DrawLine(D2D1::Point2F(sb.left + 12.0f, footY + 0.5f), D2D1::Point2F(sb.right - 12.0f, footY + 0.5f), brush_.Get(), 1.0f);
        brush_->SetColor(muted);
        rt->DrawTextW(L"原生引擎", 4, fontBrandSub_.Get(), D2D1::RectF(sb.left + 16.0f, footY + 8.0f, sb.left + 90.0f, win.bottom - 8.0f), brush_.Get());

        const double mb = callbacks_.getPrivateMemMB ? callbacks_.getPrivateMemMB() : QueryOwnPrivateMB();
        wchar_t ramBuf[32]{};
        swprintf_s(ramBuf, L"%.1f MB", mb);
        const D2D1_RECT_F ramRc = D2D1::RectF(sb.right - 74.0f, footY + 11.0f, sb.right - 14.0f, win.bottom - 11.0f);
        brush_->SetColor(Rgba(16, 185, 129, isDark_ ? 0.22f : 0.14f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(ramRc, 9.0f, 9.0f), brush_.Get());
        brush_->SetColor(isDark_ ? Rgba(110, 231, 183) : Rgba(4, 120, 87));
        rt->DrawTextW(ramBuf, static_cast<UINT32>(wcslen(ramBuf)), fontBadge_.Get(), ramRc, brush_.Get());

        // Right Pane header (draggable!)
        const D2D1_RECT_F head = D2D1::RectF(sb.right, win.top, win.right, win.top + 52.0f);
        hits_.push_back({HitKind::DragArea, D2D1::RectF(head.left, head.top, head.right - 50.0f, head.bottom), 0});
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
        rt->DrawLine(D2D1::Point2F(head.left, head.bottom - 0.5f), D2D1::Point2F(head.right, head.bottom - 0.5f), brush_.Get(), 1.0f);

        const wchar_t* heading = TabLabel(activeTab_);
        brush_->SetColor(fg);
        rt->DrawTextW(heading, static_cast<UINT32>(wcslen(heading)), fontHeading_.Get(),
                      D2D1::RectF(head.left + 22.0f, head.top, head.right - 60.0f, head.bottom), brush_.Get());

        const D2D1_RECT_F closeRc = D2D1::RectF(head.right - 40.0f, head.top + 13.0f, head.right - 14.0f, head.top + 39.0f);
        if (hoverKind_ == HitKind::Close) {
            brush_->SetColor(Rgba(255, 59, 48, isDark_ ? 0.24f : 0.14f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(closeRc, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(Rgba(220, 38, 38));
        } else {
            brush_->SetColor(muted);
        }
        rt->DrawTextW(L"×", 1, fontClose_.Get(), closeRc, brush_.Get());
        hits_.push_back({HitKind::Close, closeRc, 0});

        // Right Pane content body (zero scroll!)
        const D2D1_RECT_F body = D2D1::RectF(sb.right + 22.0f, head.bottom + 14.0f, win.right - 22.0f, win.bottom - 18.0f);
        switch (activeTab_) {
            case SettingsTab::Appearance: DrawTabAppearance(rt, body); break;
            case SettingsTab::Dock:       DrawTabDock(rt, body);       break;
            case SettingsTab::Bars:       DrawTabBars(rt, body);       break;
            case SettingsTab::Widgets:    DrawTabWidgets(rt, body);    break;
            case SettingsTab::System:     DrawTabSystem(rt, body);     break;
            case SettingsTab::Shortcuts:  DrawTabShortcuts(rt, body);  break;
            case SettingsTab::SearchIndex:DrawTabSearchIndex(rt, body);break;
            case SettingsTab::About:      DrawTabAbout(rt, body);      break;
        }

        if (toastVisible_) {
            const float tw = 356.0f;
            const float th = 54.0f;
            const float tx = sb.right + ((win.right - sb.right) - tw) * 0.5f;
            const float ty = win.bottom - th - 16.0f;
            const D2D1_RECT_F tr = D2D1::RectF(tx, ty, tx + tw, ty + th);

            // Soft layered shadow under floating toast
            brush_->SetColor(D2D1::ColorF(0, 0, 0, isDark_ ? 0.24f : 0.08f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tr.left - 3.0f, tr.top + 3.0f, tr.right + 3.0f, tr.bottom + 8.0f), 17.0f, 17.0f), brush_.Get());
            brush_->SetColor(D2D1::ColorF(0, 0, 0, isDark_ ? 0.18f : 0.06f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tr.left - 1.0f, tr.top + 1.5f, tr.right + 1.0f, tr.bottom + 4.0f), 15.0f, 15.0f), brush_.Get());

            // Liquid glass body
            brush_->SetColor(isDark_ ? Rgba(30, 36, 50, 0.96f) : Rgba(255, 255, 255, 0.96f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 14.0f, 14.0f), brush_.Get());

            const D2D1_COLOR_F accent0 = toastSuccess_ ? Rgba(16, 185, 129) : Rgba(248, 113, 113);
            const D2D1_COLOR_F accent1 = toastSuccess_ ? Rgba(5, 150, 105)  : Rgba(220, 38, 38);
            brush_->SetColor(toastSuccess_
                ? Rgba(16, 185, 129, isDark_ ? 0.42f : 0.34f)
                : Rgba(239, 68, 68,  isDark_ ? 0.48f : 0.36f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(tr, 14.0f, 14.0f), brush_.Get(), 1.1f);

            // Status circular vector badge
            const D2D1_RECT_F badgeRc = D2D1::RectF(tr.left + 13.0f, ty + (th - 26.0f) * 0.5f, tr.left + 39.0f, ty + (th + 26.0f) * 0.5f);
            FillGradRect(rt, badgeRc, 13.0f, accent0, accent1, true);
            const float bx = (badgeRc.left + badgeRc.right) * 0.5f;
            const float by = (badgeRc.top + badgeRc.bottom) * 0.5f;
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
            if (toastSuccess_) {
                rt->DrawLine(D2D1::Point2F(bx - 5.2f, by + 0.3f), D2D1::Point2F(bx - 1.4f, by + 4.1f), brush_.Get(), 2.0f);
                rt->DrawLine(D2D1::Point2F(bx - 1.4f, by + 4.1f), D2D1::Point2F(bx + 5.6f, by - 3.9f), brush_.Get(), 2.0f);
            } else {
                rt->DrawLine(D2D1::Point2F(bx, by - 5.5f), D2D1::Point2F(bx, by + 1.2f), brush_.Get(), 2.1f);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by + 4.6f), 1.3f, 1.3f), brush_.Get());
            }

            // Two-line crisp text
            const float textL = badgeRc.right + 11.0f;
            const float textR = tr.right - 14.0f;
            if (!toastDetail_.empty()) {
                brush_->SetColor(fg);
                rt->DrawTextW(toastTitle_.c_str(), static_cast<UINT32>(toastTitle_.size()), fontRowTitle_.Get(),
                              D2D1::RectF(textL, ty + 8.0f, textR, ty + 27.0f), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                brush_->SetColor(muted);
                rt->DrawTextW(toastDetail_.c_str(), static_cast<UINT32>(toastDetail_.size()), fontRowSub_.Get(),
                              D2D1::RectF(textL, ty + 27.0f, textR, ty + 46.0f), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                brush_->SetColor(fg);
                rt->DrawTextW(toastTitle_.c_str(), static_cast<UINT32>(toastTitle_.size()), fontRowTitle_.Get(),
                              D2D1::RectF(textL, ty, textR, tr.bottom), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            hits_.push_back({HitKind::ToastCard, tr, 0});
        }

        rt->PopLayer();
    }

    // 3. Outer specular & hairline border
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(255, 255, 255, 0.88f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(win.left + 0.8f, win.top + 0.8f, win.right - 0.8f, win.bottom - 0.8f), kWinRadius - 0.8f, kWinRadius - 0.8f), brush_.Get(), 1.0f);
    brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(win, kWinRadius, kWinRadius), brush_.Get(), 0.9f);

    surface_.EndDrawAndPresent(updateWindow);
}

} // namespace dg
