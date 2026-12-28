#include "ui/drag_ghost.h"

#include <cmath>

using Microsoft::WRL::ComPtr;

namespace dg {

DragGhostWindow::DragGhostWindow(D2DContext& ctx)
    : ctx_(ctx) {}

DragGhostWindow::~DragGhostWindow() {
    Destroy();
}

void DragGhostWindow::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!rt || !dw) return;
    if (!brush_) {
        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);
    }
    if (!fontBadge_) {
        dw->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"zh-CN", &fontBadge_);
        if (fontBadge_) {
            fontBadge_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fontBadge_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fontBadge_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }
}

void DragGhostWindow::ReleaseResources() {
    iconBmp_.Reset();
    brush_.Reset();
    fontBadge_.Reset();
}

POINT DragGhostWindow::WindowPosForCursor(POINT screenPt) const {
    const int pxW = surface_.Width();
    const int iconCenterY = static_cast<int>(std::round(40.0f * scale_));
    return POINT{screenPt.x - pxW / 2, screenPt.y - iconCenterY};
}

void DragGhostWindow::Show(
    HINSTANCE hInstance,
    const IconPixels& iconPx,
    const std::wstring& badgeText,
    POINT screenPt,
    bool isDark) {
    isDark_ = isDark;
    badgeText_ = badgeText;

    const UINT dpi = LayeredSurface::QueryMonitorDpi(MonitorFromPoint(screenPt, MONITOR_DEFAULTTOPRIMARY));
    scale_ = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const int pxW = static_cast<int>(std::ceil(kWinW * scale_));
    const int pxH = static_cast<int>(std::ceil(kWinH * scale_));
    const POINT pos = WindowPosForCursor(screenPt);

    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance,
                L"DeskGridNativeV2_DragGhost",
                L"DragGhost",
                pos.x, pos.y, pxW, pxH,
                WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                nullptr, nullptr))) {
            return;
        }
        created_ = true;
    } else {
        surface_.SetBounds(pos.x, pos.y, pxW, pxH);
    }

    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    iconBmp_.Reset();
    if (iconPx.IsValid() && surface_.RenderTarget()) {
        D2D1_BITMAP_PROPERTIES props{};
        props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        props.dpiX = 96.0f;
        props.dpiY = 96.0f;
        surface_.RenderTarget()->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(iconPx.width), static_cast<UINT32>(iconPx.height)),
            iconPx.bgra.data(), static_cast<UINT32>(iconPx.width * 4), props, &iconBmp_);
    }

    Render();
    surface_.Show(SW_SHOWNOACTIVATE);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, pos.x, pos.y, pxW, pxH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
}

void DragGhostWindow::MoveTo(POINT screenPt, const std::wstring& badgeText) {
    if (!created_ || !visible_) return;
    const POINT pos = WindowPosForCursor(screenPt);
    if (!badgeText.empty() && badgeText != badgeText_) {
        badgeText_ = badgeText;
        surface_.SetPosition(pos.x, pos.y);
        Render();
    } else {
        surface_.SetPosition(pos.x, pos.y);
    }
}

void DragGhostWindow::Hide() {
    if (!created_ || !visible_) return;
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
    ReleaseResources();
    surface_.ReleaseTransientBuffers();
}

void DragGhostWindow::Destroy() {
    visible_ = false;
    ReleaseResources();
    if (created_) {
        surface_.Destroy();
        created_ = false;
    }
}

void DragGhostWindow::Render() {
    if (!surface_.RenderTarget()) return;
    EnsureResources();
    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return;

    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float cx = kWinW * 0.5f;
    const float icSz = 58.0f;
    const D2D1_RECT_F icRc = D2D1::RectF(cx - icSz * 0.5f, 11.0f, cx + icSz * 0.5f, 11.0f + icSz);

    // Subtle soft shadow under lifted ghost icon
    brush_->SetColor(D2D1::ColorF(0, 0, 0, isDark_ ? 0.24f : 0.14f));
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(icRc.left + 2.0f, icRc.top + 6.0f, icRc.right - 2.0f, icRc.bottom + 5.0f), 14.0f, 14.0f),
        brush_.Get());

    if (iconBmp_) {
        rt->DrawBitmap(iconBmp_.Get(), icRc, 0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        brush_->SetColor(D2D1::ColorF(0.15f, 0.45f, 0.95f, 0.92f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(icRc, 14.0f, 14.0f), brush_.Get());
    }

    if (!badgeText_.empty() && fontBadge_) {
        float bw = 124.0f;
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(ctx_.DWriteFactory()->CreateTextLayout(
                badgeText_.c_str(), static_cast<UINT32>(badgeText_.size()),
                fontBadge_.Get(), 160.0f, 24.0f, &layout)) && layout) {
            DWRITE_TEXT_METRICS tm{};
            layout->GetMetrics(&tm);
            bw = (std::max)(88.0f, tm.widthIncludingTrailingWhitespace + 22.0f);
        }
        const D2D1_RECT_F pill = D2D1::RectF(cx - bw * 0.5f, icRc.bottom + 9.0f, cx + bw * 0.5f, icRc.bottom + 33.0f);
        brush_->SetColor(isDark_ ? D2D1::ColorF(0.08f, 0.11f, 0.17f, 0.92f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 12.0f, 12.0f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(0.0f, 0.48f, 1.0f, 0.85f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(pill, 12.0f, 12.0f), brush_.Get(), 1.1f);
        brush_->SetColor(isDark_ ? D2D1::ColorF(0.58f, 0.77f, 0.99f, 1.0f) : D2D1::ColorF(0.0f, 0.40f, 0.86f, 1.0f));
        rt->DrawTextW(badgeText_.c_str(), static_cast<UINT32>(badgeText_.size()), fontBadge_.Get(), pill, brush_.Get());
    }

    surface_.EndDrawAndPresent(true);
}

} // namespace dg
