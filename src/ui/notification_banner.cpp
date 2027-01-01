#include "ui/notification_banner.h"

#include <d2d1helper.h>

#include <algorithm>
#include <cmath>
#include <cwctype>

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

inline D2D1_COLOR_F Rgba(int r, int g, int b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline bool PtInRectF(const D2D1_RECT_F& rc, float x, float y) {
    return x >= rc.left && x <= rc.right && y >= rc.top && y <= rc.bottom;
}

inline float EaseOutQuart(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float u = 1.0f - t;
    return 1.0f - u * u * u * u;
}

inline float EaseInCubic(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * t;
}

std::wstring FormatTimeShort(std::chrono::system_clock::time_point tp) {
    const auto now = std::chrono::system_clock::now();
    const auto diffSec = std::chrono::duration_cast<std::chrono::seconds>(now - tp).count();
    if (diffSec < 15) return L"刚刚";
    if (diffSec < 60) return std::to_wstring(diffSec) + L" 秒前";
    const auto diffMin = diffSec / 60;
    if (diffMin < 60) return std::to_wstring(diffMin) + L" 分钟前";
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
    return buf;
}

} // namespace

NotificationBannerWindow::~NotificationBannerWindow() {
    Destroy();
}

HRESULT NotificationBannerWindow::Create(D2DContext& ctx, HINSTANCE hInstance, bool isDark) {
    ctx_ = &ctx;
    isDark_ = isDark;

    const UINT dpi = LayeredSurface::QueryPrimaryMonitorDpi();
    surface_.SetDpi(static_cast<float>(dpi));
    const float scale = surface_.Scale();
    const int winW = static_cast<int>(std::lround((kCardWidth + kOuterPad * 2.0f) * scale));
    const int winH = static_cast<int>(std::lround((kCardHeight + kOuterPad * 2.0f) * scale));

    int x = 0;
    int y = 0;
    ComputeTopRightBounds(winW, winH, x, y);
    const HRESULT hr = surface_.Create(
        ctx, hInstance,
        L"DeskGridNotificationBannerClass", L"DeskGrid Notifications",
        x, y, winW, winH,
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        WndProc, this);
    if (SUCCEEDED(hr)) {
        lastWinX_ = x;
        lastWinY_ = y;
    }
    return hr;
}

void NotificationBannerWindow::Destroy() {
    StopIdleTimer();
    items_.clear();
    gradLight_.Reset();
    gradDark_.Reset();
    gradBrushRt_ = nullptr;
    brush_.Reset();
    lastWinX_ = INT_MIN;
    lastWinY_ = INT_MIN;
    surface_.Destroy();
}

void NotificationBannerWindow::SetDarkTheme(bool isDark) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (!items_.empty()) Render(true);
}

void NotificationBannerWindow::EnsureFormats() {
    if (!ctx_ || !ctx_->DWriteFactory()) return;
    IDWriteFactory* dw = ctx_->DWriteFactory();
    if (!fontApp_) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             11.0f, L"zh-CN", &fontApp_);
        if (fontApp_) {
            fontApp_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dw->CreateEllipsisTrimmingSign(fontApp_.Get(), &ell);
            fontApp_->SetTrimming(&tr, ell.Get());
        }
    }
    if (!fontTime_) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             10.5f, L"zh-CN", &fontTime_);
        if (fontTime_) fontTime_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    if (!fontTitle_) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             12.5f, L"zh-CN", &fontTitle_);
        if (fontTitle_) {
            fontTitle_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dw->CreateEllipsisTrimmingSign(fontTitle_.Get(), &ell);
            fontTitle_->SetTrimming(&tr, ell.Get());
        }
    }
    if (!fontBody_) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             11.5f, L"zh-CN", &fontBody_);
        if (fontBody_) {
            fontBody_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            fontBody_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 15.5f, 12.0f);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dw->CreateEllipsisTrimmingSign(fontBody_.Get(), &ell);
            fontBody_->SetTrimming(&tr, ell.Get());
        }
    }
    if (!fontClose_) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             10.5f, L"zh-CN", &fontClose_);
        if (fontClose_) {
            fontClose_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fontClose_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
}

void NotificationBannerWindow::EnsureCachedBrushes(ID2D1RenderTarget* rt) {
    if (!rt) return;
    if (gradBrushRt_ == rt && brush_ && gradLight_ && gradDark_) return;
    gradBrushRt_ = rt;
    brush_.Reset();
    gradLight_.Reset();
    gradDark_.Reset();

    rt->CreateSolidColorBrush(Rgba(255, 255, 255), &brush_);

    const D2D1_GRADIENT_STOP lightStops[2] = {
        {0.0f, Rgba(252, 253, 255, 0.95f)},
        {1.0f, Rgba(238, 243, 250, 0.92f)},
    };
    ComPtr<ID2D1GradientStopCollection> scLight;
    if (SUCCEEDED(rt->CreateGradientStopCollection(lightStops, 2, &scLight)) && scLight) {
        rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, kCardHeight)),
            scLight.Get(), &gradLight_);
    }

    const D2D1_GRADIENT_STOP darkStops[2] = {
        {0.0f, Rgba(38, 44, 58, 0.94f)},
        {1.0f, Rgba(26, 30, 42, 0.92f)},
    };
    ComPtr<ID2D1GradientStopCollection> scDark;
    if (SUCCEEDED(rt->CreateGradientStopCollection(darkStops, 2, &scDark)) && scDark) {
        rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, kCardHeight)),
            scDark.Get(), &gradDark_);
    }
}

void NotificationBannerWindow::EnsureBannerIcon(ID2D1RenderTarget* rt, BannerItem& item) {
    if (!rt) return;
    if (item.iconAttempted && item.avatarBmpRt == rt) return;
    item.avatarBmp.Reset();
    item.avatarBmpRt = rt;
    item.iconAttempted = true;
    item.iconIsPhotoAvatar = false;

    // Use background pre-decoded pixels (zero disk/COM stall on UI thread!).
    // Fallback to PreloadIconPixels only if preview/synthetic item bypassed watcher thread.
    if (item.data.iconPbgra.empty()) {
        NotificationCenter::PreloadIconPixels(item.data);
    }
    if (item.data.iconW > 0 && item.data.iconH > 0 &&
        item.data.iconPbgra.size() >= static_cast<size_t>(item.data.iconW) * item.data.iconH * 4) {
        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (SUCCEEDED(rt->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(item.data.iconW), static_cast<UINT32>(item.data.iconH)),
                item.data.iconPbgra.data(),
                static_cast<UINT32>(item.data.iconW * 4),
                props, &item.avatarBmp))) {
            item.iconIsPhotoAvatar = item.data.iconIsPhoto;
        }
    }
}

void NotificationBannerWindow::ComputeTopRightBounds(int winW, int /*winH*/, int& outX, int& outY) const {
    const HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int marginX = static_cast<int>(std::lround(12.0f * scale));
    const int topClear = static_cast<int>(std::lround(14.0f * scale));
    const int minTop = static_cast<int>(mi.rcMonitor.top) + static_cast<int>(std::lround(44.0f * scale));
    outX = static_cast<int>(mi.rcWork.right) - winW - marginX;
    outY = (std::max)(static_cast<int>(mi.rcWork.top) + topClear, minTop);
}

void NotificationBannerWindow::UpdateTargetsAndGeometry(bool snapY) {
    if (items_.empty()) return;
    for (size_t i = 0; i < items_.size(); ++i) {
        items_[i].targetY = kOuterPad + static_cast<float>(i) * (kCardHeight + kCardGap);
        if (!items_[i].yInitialized || snapY) {
            items_[i].currentY = items_[i].targetY;
            items_[i].yInitialized = true;
        }
    }
    if (!surface_.Handle()) return;

    const size_t n = (std::min)(items_.size(), static_cast<size_t>(kMaxVisible));
    const float scale = surface_.Scale();
    const float totalDipW = kCardWidth + kOuterPad * 2.0f;
    const float totalDipH = static_cast<float>(n) * kCardHeight +
                            static_cast<float>(n > 0 ? n - 1 : 0) * kCardGap +
                            kOuterPad * 2.0f;
    const int winW = static_cast<int>(std::lround(totalDipW * scale));
    const int winH = static_cast<int>(std::lround(totalDipH * scale));

    int x = 0;
    int y = 0;
    ComputeTopRightBounds(winW, winH, x, y);

    if (x != lastWinX_ || y != lastWinY_ || surface_.Width() != winW || surface_.Height() != winH) {
        surface_.SetBounds(x, y, winW, winH);
        lastWinX_ = x;
        lastWinY_ = y;
    }
}

bool NotificationBannerWindow::IsAnimating() const {
    for (const auto& it : items_) {
        if (it.enterProgress < 1.0f || it.exiting) return true;
        if (std::fabs(it.currentY - it.targetY) > 0.25f) return true;
    }
    return false;
}

void NotificationBannerWindow::PushNotification(const AppNotification& notif) {
    // If a real Toast arrives while a generic flash card for the same app is visible, replace it in-place!
    if (!notif.isFlashOnly && !notif.exeStem.empty()) {
        const std::wstring wantStem = NotificationCenter::NormalizeKey(notif.exeStem);
        items_.erase(
            std::remove_if(items_.begin(), items_.end(),
                           [&wantStem](const BannerItem& bi) {
                               return bi.data.isFlashOnly &&
                                      NotificationCenter::NormalizeKey(bi.data.exeStem) == wantStem;
                           }),
            items_.end());
    }

    BannerItem item;
    item.data = notif;
    item.enterProgress = 0.0f;
    item.exitProgress = 0.0f;
    item.elapsedMs = 0.0;
    item.currentY = kOuterPad;
    item.targetY = kOuterPad;
    item.yInitialized = true;
    items_.insert(items_.begin(), std::move(item));
    if (items_.size() > static_cast<size_t>(kMaxVisible)) {
        items_.resize(kMaxVisible);
    }

    UpdateTargetsAndGeometry(false);
    surface_.Show(SW_SHOWNOACTIVATE);
    Render(true);
    StartIdleTimer();
}

void NotificationBannerWindow::DismissById(uint64_t id) {
    for (auto& it : items_) {
        if (it.data.id == id && !it.exiting) {
            it.exiting = true;
            return;
        }
    }
}

void NotificationBannerWindow::ClearAll() {
    items_.clear();
    StopIdleTimer();
    surface_.Hide();
    gradBrushRt_ = nullptr;
    brush_.Reset();
    gradLight_.Reset();
    gradDark_.Reset();
    lastWinX_ = INT_MIN;
    lastWinY_ = INT_MIN;
    surface_.ReleaseTransientBuffers();
}

void NotificationBannerWindow::StartIdleTimer() {
    if (idleTimerActive_ || !surface_.Handle()) return;
    lastIdleTickMs_ = GetTickCount64();
    if (SetTimer(surface_.Handle(), kIdleTimerId, 250, nullptr)) {
        idleTimerActive_ = true;
    }
}

void NotificationBannerWindow::StopIdleTimer() {
    if (!idleTimerActive_) return;
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kIdleTimerId);
    }
    idleTimerActive_ = false;
}

void NotificationBannerWindow::OnIdleTick() {
    const ULONGLONG now = GetTickCount64();
    const double dtMs = std::clamp(static_cast<double>(now - lastIdleTickMs_), 1.0, 1000.0);
    lastIdleTickMs_ = now;

    if (items_.empty()) {
        StopIdleTimer();
        return;
    }
    for (auto& it : items_) {
        if (!it.exiting && !it.hovered && it.enterProgress >= 1.0f) {
            it.elapsedMs += dtMs;
            if (it.elapsedMs >= kAutoDismissMs) {
                it.exiting = true;
            }
        }
    }
}

void NotificationBannerWindow::StepAnimation(double dtSeconds) {
    if (items_.empty()) return;
    const double clampedDt = std::clamp(dtSeconds, 0.001, 0.05);
    const double dtMs = clampedDt * 1000.0;
    const float yBlend = 1.0f - std::exp(-18.0f * static_cast<float>(clampedDt));

    bool anyRemoved = false;
    bool needRender = false;
    for (auto it = items_.begin(); it != items_.end();) {
        if (it->enterProgress < 1.0f) {
            it->enterProgress = (std::min)(1.0f, it->enterProgress + static_cast<float>(dtMs / 320.0));
            needRender = true;
        }
        if (std::fabs(it->currentY - it->targetY) > 0.2f) {
            it->currentY += (it->targetY - it->currentY) * yBlend;
            if (std::fabs(it->currentY - it->targetY) <= 0.25f) {
                it->currentY = it->targetY;
            }
            needRender = true;
        }
        if (!it->exiting && !it->hovered) {
            it->elapsedMs += dtMs;
            if (it->elapsedMs >= kAutoDismissMs) {
                it->exiting = true;
            }
        }
        if (it->exiting) {
            it->exitProgress = (std::min)(1.0f, it->exitProgress + static_cast<float>(dtMs / 200.0));
            needRender = true;
            if (it->exitProgress >= 1.0f) {
                it = items_.erase(it);
                anyRemoved = true;
                continue;
            }
        }
        ++it;
    }

    if (items_.empty()) {
        ClearAll();
        return;
    }

    if (anyRemoved) {
        UpdateTargetsAndGeometry(false);
        needRender = true;
    }
    if (needRender) {
        Render(true);
    }
}

void NotificationBannerWindow::Render(bool updateWindow) {
    if (items_.empty()) return;
    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return;
    EnsureFormats();
    EnsureCachedBrushes(rt);
    if (!brush_) {
        surface_.EndDrawAndPresent(false);
        return;
    }
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    for (size_t i = 0; i < items_.size(); ++i) {
        auto& item = items_[i];
        const float enterEase = EaseOutQuart(item.enterProgress);
        const float exitEase = EaseInCubic(item.exitProgress);
        const float slideX = (1.0f - enterEase) * 28.0f + exitEase * 18.0f;
        const float alpha = std::clamp(enterEase * (1.0f - exitEase), 0.0f, 1.0f);
        if (alpha <= 0.02f) continue;

        const float y = item.yInitialized ? item.currentY : (kOuterPad + static_cast<float>(i) * (kCardHeight + kCardGap));
        const D2D1_RECT_F rc = D2D1::RectF(kOuterPad + slideX, y, kOuterPad + kCardWidth + slideX, y + kCardHeight);
        item.cardRect = rc;
        item.closeRect = D2D1::RectF(rc.right - 28.0f, rc.top + 8.0f, rc.right - 8.0f, rc.top + 28.0f);

        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, kCardRadius, kCardRadius);

        // Soft diffused shadow
        for (int s = 3; s >= 1; --s) {
            const float ex = static_cast<float>(s) * 2.6f;
            const float oy = static_cast<float>(s) * 1.9f;
            brush_->SetColor(Rgba(10, 20, 38, (isDark_ ? 0.14f : 0.045f) * alpha));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(rc.left - ex * 0.5f, rc.top - ex * 0.25f + oy,
                                              rc.right + ex * 0.5f, rc.bottom + ex * 0.5f + oy),
                                  kCardRadius + ex * 0.4f, kCardRadius + ex * 0.4f),
                brush_.Get());
        }

        // Cached frosted liquid-glass linear gradient (zero allocation per frame!)
        ID2D1LinearGradientBrush* gb = isDark_ ? gradDark_.Get() : gradLight_.Get();
        if (gb) {
            gb->SetStartPoint(D2D1::Point2F(rc.left, rc.top));
            gb->SetEndPoint(D2D1::Point2F(rc.left, rc.bottom));
            gb->SetOpacity(alpha);
            rt->FillRoundedRectangle(rr, gb);
        } else {
            brush_->SetColor(isDark_ ? Rgba(30, 36, 48, 0.93f * alpha) : Rgba(248, 250, 254, 0.94f * alpha));
            rt->FillRoundedRectangle(rr, brush_.Get());
        }

        if (item.hovered) {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.06f * alpha)
                                     : Rgba(255, 255, 255, 0.25f * alpha));
            rt->FillRoundedRectangle(rr, brush_.Get());
        }

        // Crisp specular border
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f * alpha)
                                 : Rgba(255, 255, 255, 0.90f * alpha));
        rt->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);
        brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.25f * alpha)
                                 : Rgba(15, 23, 42, 0.08f * alpha));
        rt->DrawRoundedRectangle(rr, brush_.Get(), 0.7f);

        // Priority 1: Pre-rounded sender avatar -> Priority 2: Real app icon -> Priority 3: Clean neutral bell icon
        const D2D1_RECT_F av = D2D1::RectF(rc.left + 14.0f, rc.top + 20.0f, rc.left + 56.0f, rc.top + 62.0f);
        EnsureBannerIcon(rt, item);
        if (item.avatarBmp) {
            rt->DrawBitmap(item.avatarBmp.Get(), av, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            if (item.iconIsPhotoAvatar) {
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f * alpha) : Rgba(15, 23, 42, 0.10f * alpha));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(av, 12.0f, 12.0f), brush_.Get(), 0.9f);
            }
        } else {
            // Last-resort neutral frosted bell icon (never a random colored letter tile)
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f * alpha) : Rgba(15, 23, 42, 0.08f * alpha));
            rt->FillRoundedRectangle(D2D1::RoundedRect(av, 12.0f, 12.0f), brush_.Get());
            const float cx = (av.left + av.right) * 0.5f;
            const float cy = (av.top + av.bottom) * 0.5f;
            brush_->SetColor(isDark_ ? Rgba(226, 232, 240, 0.86f * alpha) : Rgba(71, 85, 105, 0.86f * alpha));
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 1.5f), 5.8f, 6.6f), brush_.Get(), 1.6f);
            rt->DrawLine(D2D1::Point2F(cx - 8.0f, cy + 4.8f), D2D1::Point2F(cx + 8.0f, cy + 4.8f), brush_.Get(), 1.6f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 7.6f), 1.6f, 1.6f), brush_.Get());
        }

        // Unread count pill on avatar corner
        if (item.data.count > 1) {
            wchar_t nBuf[12]{};
            swprintf_s(nBuf, item.data.count > 99 ? L"99+" : L"%d", item.data.count);
            const float bw = item.data.count > 9 ? 20.0f : 16.0f;
            const D2D1_RECT_F badgeRc = D2D1::RectF(av.right - bw + 6.0f, av.top - 6.0f, av.right + 6.0f, av.top + 10.0f);
            brush_->SetColor(Rgba(255, 59, 48, alpha));
            rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(Rgba(255, 255, 255, alpha));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(badgeRc, 8.0f, 8.0f), brush_.Get(), 1.2f);
            if (fontClose_) {
                rt->DrawText(nBuf, static_cast<UINT32>(wcslen(nBuf)), fontClose_.Get(), badgeRc, brush_.Get());
            }
        }

        // App name + timestamp
        const float textX = av.right + 12.0f;
        const float textRight = rc.right - (item.hovered ? 32.0f : 14.0f);
        const std::wstring appLbl = item.data.appName.empty() ? L"通知" : item.data.appName;
        brush_->SetColor(isDark_ ? Rgba(185, 198, 218, 0.80f * alpha)
                                 : Rgba(71, 85, 105, 0.80f * alpha));
        if (fontApp_) {
            rt->DrawText(appLbl.c_str(), static_cast<UINT32>(appLbl.size()), fontApp_.Get(),
                         D2D1::RectF(textX, rc.top + 11.0f, textRight - 56.0f, rc.top + 27.0f),
                         brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (!item.hovered && fontTime_) {
            const std::wstring tm = FormatTimeShort(item.data.timestamp);
            rt->DrawText(tm.c_str(), static_cast<UINT32>(tm.size()), fontTime_.Get(),
                         D2D1::RectF(textRight - 64.0f, rc.top + 11.0f, textRight, rc.top + 27.0f),
                         brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Title
        const std::wstring title = item.data.title.empty() ? appLbl : item.data.title;
        brush_->SetColor(isDark_ ? Rgba(244, 248, 255, 0.96f * alpha)
                                 : Rgba(15, 23, 42, 0.95f * alpha));
        if (fontTitle_) {
            rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), fontTitle_.Get(),
                         D2D1::RectF(textX, rc.top + 28.0f, rc.right - 14.0f, rc.top + 46.0f),
                         brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Body
        if (!item.data.body.empty() && fontBody_) {
            brush_->SetColor(isDark_ ? Rgba(210, 220, 238, 0.86f * alpha)
                                     : Rgba(51, 65, 85, 0.86f * alpha));
            rt->DrawText(item.data.body.c_str(), static_cast<UINT32>(item.data.body.size()), fontBody_.Get(),
                         D2D1::RectF(textX, rc.top + 46.0f, rc.right - 14.0f, rc.bottom - 8.0f),
                         brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Hover close button
        if (item.hovered) {
            brush_->SetColor(isDark_
                                 ? Rgba(255, 255, 255, (item.closeHovered ? 0.24f : 0.12f) * alpha)
                                 : Rgba(15, 23, 42, (item.closeHovered ? 0.14f : 0.07f) * alpha));
            rt->FillEllipse(D2D1::Ellipse(
                D2D1::Point2F((item.closeRect.left + item.closeRect.right) * 0.5f,
                              (item.closeRect.top + item.closeRect.bottom) * 0.5f),
                9.5f, 9.5f), brush_.Get());
            brush_->SetColor(isDark_ ? Rgba(240, 244, 255, 0.92f * alpha)
                                     : Rgba(30, 41, 59, 0.85f * alpha));
            if (fontClose_) {
                rt->DrawText(L"×", 1, fontClose_.Get(), item.closeRect, brush_.Get());
            }
        }
    }

    surface_.EndDrawAndPresent(updateWindow);
}

bool NotificationBannerWindow::RenderPreview(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    const std::vector<AppNotification>& sampleItems,
    const std::wstring& pngPath) {
    ctx_ = &ctx;
    isDark_ = isDark;
    items_.clear();
    for (const auto& s : sampleItems) {
        BannerItem bi;
        bi.data = s;
        bi.enterProgress = 1.0f;
        bi.exitProgress = 0.0f;
        bi.hovered = items_.empty();
        items_.push_back(std::move(bi));
        if (items_.size() >= static_cast<size_t>(kMaxVisible)) break;
    }

    const size_t n = (std::max)(size_t{1}, items_.size());
    const int winW = static_cast<int>(std::lround(kCardWidth + kOuterPad * 2.0f));
    const int winH = static_cast<int>(std::lround(
        static_cast<float>(n) * kCardHeight + static_cast<float>(n - 1) * kCardGap + kOuterPad * 2.0f));

    if (FAILED(surface_.Create(ctx, hInstance,
                               L"DeskGridNotifBannerPreviewClass", L"NotifPreview",
                               -3000, -3000, winW, winH,
                               WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                               WndProc, this))) {
        return false;
    }
    surface_.SetDpi(96.0f);
    Render(false);
    const HRESULT hr = surface_.SavePng(pngPath);
    Destroy();
    return SUCCEEDED(hr);
}

LRESULT CALLBACK NotificationBannerWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<NotificationBannerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<NotificationBannerWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
        case WM_TIMER:
            if (wParam == kIdleTimerId) {
                self->OnIdleTick();
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            const float scale = self->surface_.Scale();
            const float mx = static_cast<short>(LOWORD(lParam)) / scale;
            const float my = static_cast<short>(HIWORD(lParam)) / scale;
            bool changed = false;
            bool anyHover = false;
            for (auto& it : self->items_) {
                const bool hov = PtInRectF(it.cardRect, mx, my);
                const bool cHov = hov && PtInRectF(it.closeRect, mx, my);
                if (hov != it.hovered || cHov != it.closeHovered) {
                    it.hovered = hov;
                    it.closeHovered = cHov;
                    changed = true;
                }
                if (hov) anyHover = true;
            }
            SetCursor(LoadCursorW(nullptr, anyHover ? IDC_HAND : IDC_ARROW));
            if (changed) self->Render(true);
            return 0;
        }
        case WM_MOUSELEAVE: {
            bool changed = false;
            for (auto& it : self->items_) {
                if (it.hovered || it.closeHovered) {
                    it.hovered = false;
                    it.closeHovered = false;
                    changed = true;
                }
            }
            if (changed) self->Render(true);
            return 0;
        }
        case WM_LBUTTONUP: {
            const float scale = self->surface_.Scale();
            const float mx = static_cast<short>(LOWORD(lParam)) / scale;
            const float my = static_cast<short>(HIWORD(lParam)) / scale;
            for (size_t i = 0; i < self->items_.size(); ++i) {
                if (PtInRectF(self->items_[i].closeRect, mx, my)) {
                    const uint64_t id = self->items_[i].data.id;
                    self->DismissById(id);
                    return 0;
                }
                if (PtInRectF(self->items_[i].cardRect, mx, my)) {
                    // Immediately remove & hide BEFORE activating so the banner never lingers or blocks!
                    const AppNotification copy = self->items_[i].data;
                    auto activateCb = self->onActivate_;
                    self->items_.erase(self->items_.begin() + static_cast<ptrdiff_t>(i));
                    if (self->items_.empty()) {
                        self->ClearAll();
                    } else {
                        self->UpdateTargetsAndGeometry(false);
                        self->Render(true);
                    }
                    if (activateCb) {
                        activateCb(copy);
                    }
                    return 0;
                }
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace dg
