#include "ui/glass_confirm_dialog.h"

#include <d2d1helper.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

#include "gfx/layered_surface.h"

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

inline D2D1_COLOR_F Rgba(int r, int g, int b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline bool PtInRectF(const D2D1_RECT_F& rc, float x, float y) {
    return x >= rc.left && x <= rc.right && y >= rc.top && y <= rc.bottom;
}

struct GlassConfirmState {
    static constexpr float kPad = 20.0f;
    static constexpr float kCardW = 388.0f;
    static constexpr float kMinCardH = 192.0f;
    static constexpr float kCardRadius = 18.0f;
    static constexpr float kBadgeSize = 44.0f;
    static constexpr float kPadH = 22.0f;
    static constexpr float kTopPad = 22.0f;
    static constexpr float kGapAfterIcon = 16.0f;
    static constexpr float kFooterH = 62.0f;
    static constexpr float kBtnH = 34.0f;
    static constexpr float kBtnRadius = 9.0f;
    static constexpr float kBtnGap = 10.0f;

    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    GlassConfirmOptions opts;

    float cardH = kMinCardH;
    float titleH = 26.0f;
    float msgH = 44.0f;
    float cancelBtnW = 84.0f;
    float confirmBtnW = 92.0f;

    int hoveredBtn = 0; // 0=none, 1=confirm, 2=cancel
    bool pressed = false;
    int pressedBtn = 0;
    bool accepted = false;
    bool done = false;

    D2D1_RECT_F confirmRect{};
    D2D1_RECT_F cancelRect{};

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontBody;
    ComPtr<IDWriteTextFormat> fontBtn;

    void EnsureFormats() {
        if (!ctx || !ctx->DWriteFactory()) return;
        IDWriteFactory* dw = ctx->DWriteFactory();
        if (!fontTitle) {
            dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 15.5f, L"zh-CN", &fontTitle);
            if (fontTitle) {
                fontTitle->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                fontTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                fontTitle->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            }
        }
        if (!fontBody) {
            dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 13.0f, L"zh-CN", &fontBody);
            if (fontBody) {
                fontBody->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                fontBody->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                fontBody->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                fontBody->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 19.5f, 15.0f);
            }
        }
        if (!fontBtn) {
            dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 13.0f, L"zh-CN", &fontBtn);
            if (fontBtn) {
                fontBtn->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fontBtn->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fontBtn->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        }
    }

    void MeasureLayout() {
        EnsureFormats();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        const float textW = kCardW - kPadH * 2.0f - kBadgeSize - kGapAfterIcon;

        titleH = 26.0f;
        if (dw && fontTitle && !opts.title.empty()) {
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(dw->CreateTextLayout(
                    opts.title.c_str(), static_cast<UINT32>(opts.title.size()),
                    fontTitle.Get(), textW, 200.0f, &tl)) && tl) {
                DWRITE_TEXT_METRICS tm{};
                tl->GetMetrics(&tm);
                titleH = (std::max)(24.0f, std::ceil(tm.height));
            }
        }

        msgH = 38.0f;
        if (dw && fontBody && !opts.message.empty()) {
            ComPtr<IDWriteTextLayout> ml;
            if (SUCCEEDED(dw->CreateTextLayout(
                    opts.message.c_str(), static_cast<UINT32>(opts.message.size()),
                    fontBody.Get(), textW, 420.0f, &ml)) && ml) {
                DWRITE_TEXT_METRICS tm{};
                ml->GetMetrics(&tm);
                msgH = (std::max)(24.0f, std::ceil(tm.height));
            }
        }

        auto measureBtn = [&](const std::wstring& lbl, float minW) -> float {
            if (!dw || !fontBtn || lbl.empty()) return minW;
            ComPtr<IDWriteTextLayout> bl;
            if (SUCCEEDED(dw->CreateTextLayout(
                    lbl.c_str(), static_cast<UINT32>(lbl.size()),
                    fontBtn.Get(), 220.0f, kBtnH, &bl)) && bl) {
                DWRITE_TEXT_METRICS tm{};
                bl->GetMetrics(&tm);
                return (std::max)(minW, std::ceil(tm.widthIncludingTrailingWhitespace) + 34.0f);
            }
            return minW;
        };
        cancelBtnW = measureBtn(opts.cancelLabel, 82.0f);
        confirmBtnW = measureBtn(opts.confirmLabel, 90.0f);

        const float textBlockH = titleH + 8.0f + msgH;
        const float bodySectionH = (std::max)(kBadgeSize, textBlockH);
        cardH = (std::max)(kMinCardH, kTopPad + bodySectionH + 22.0f + kFooterH);
    }

    void DrawIconGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F col) {
        ID2D1Factory* factory = ctx ? ctx->D2DFactory() : nullptr;
        brush->SetColor(col);

        if (opts.icon == GlassConfirmIcon::PowerOff) {
            const float r = 8.6f;
            const float gapDeg = 38.0f;
            const float startRad = (-90.0f + gapDeg) * 3.14159265f / 180.0f;
            const float endRad = (-90.0f - gapDeg) * 3.14159265f / 180.0f;
            const D2D1_POINT_2F pStart = D2D1::Point2F(cx + std::cos(startRad) * r, cy + std::sin(startRad) * r);
            const D2D1_POINT_2F pEnd = D2D1::Point2F(cx + std::cos(endRad) * r, cy + std::sin(endRad) * r);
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
                    rt->DrawGeometry(geo.Get(), brush.Get(), 2.0f);
                }
            }
            rt->DrawLine(D2D1::Point2F(cx, cy - r - 1.4f), D2D1::Point2F(cx, cy - 0.8f), brush.Get(), 2.0f);
            return;
        }

        if (opts.icon == GlassConfirmIcon::Restart) {
            const float r = 8.4f;
            const float startRad = -45.0f * 3.14159265f / 180.0f;
            const float endRad = -110.0f * 3.14159265f / 180.0f;
            const D2D1_POINT_2F pStart = D2D1::Point2F(cx + std::cos(startRad) * r, cy + std::sin(startRad) * r);
            const D2D1_POINT_2F pEnd = D2D1::Point2F(cx + std::cos(endRad) * r, cy + std::sin(endRad) * r);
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
                    rt->DrawGeometry(geo.Get(), brush.Get(), 2.0f);
                }
            }
            rt->DrawLine(pEnd, D2D1::Point2F(pEnd.x - 4.8f, pEnd.y - 1.0f), brush.Get(), 2.0f);
            rt->DrawLine(pEnd, D2D1::Point2F(pEnd.x - 0.6f, pEnd.y + 4.4f), brush.Get(), 2.0f);
            return;
        }

        if (opts.icon == GlassConfirmIcon::LogOff) {
            const float hs = 8.2f;
            rt->DrawLine(D2D1::Point2F(cx - hs, cy - hs), D2D1::Point2F(cx - 0.6f, cy - hs), brush.Get(), 1.9f);
            rt->DrawLine(D2D1::Point2F(cx - hs, cy - hs), D2D1::Point2F(cx - hs, cy + hs), brush.Get(), 1.9f);
            rt->DrawLine(D2D1::Point2F(cx - hs, cy + hs), D2D1::Point2F(cx - 0.6f, cy + hs), brush.Get(), 1.9f);
            const float ax0 = cx - 2.6f;
            const float ax1 = cx + hs + 1.0f;
            rt->DrawLine(D2D1::Point2F(ax0, cy), D2D1::Point2F(ax1, cy), brush.Get(), 1.9f);
            rt->DrawLine(D2D1::Point2F(ax1, cy), D2D1::Point2F(ax1 - 4.0f, cy - 3.6f), brush.Get(), 1.9f);
            rt->DrawLine(D2D1::Point2F(ax1, cy), D2D1::Point2F(ax1 - 4.0f, cy + 3.6f), brush.Get(), 1.9f);
            return;
        }

        // Warning triangle with exclamation mark
        ComPtr<ID2D1PathGeometry> geo;
        if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx, cy - 9.0f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(cx + 9.5f, cy + 7.5f));
                sink->AddLine(D2D1::Point2F(cx - 9.5f, cy + 7.5f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->DrawGeometry(geo.Get(), brush.Get(), 1.9f);
            }
        }
        rt->DrawLine(D2D1::Point2F(cx, cy - 3.2f), D2D1::Point2F(cx, cy + 2.2f), brush.Get(), 2.0f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 5.1f), 1.25f, 1.25f), brush.Get());
    }

    void Render(bool updateWindow = true) {
        if (!surface.RenderTarget() || !ctx) return;
        EnsureFormats();
        ID2D1DCRenderTarget* rt = surface.BeginDraw();
        if (!rt) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 2.0f, kPad + kCardW, kPad - 2.0f + cardH);

        // 5-layer soft ambient drop shadow
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh shs[] = {
            {11.0f, 10.0f, 8.5f, isDark ? 0.045f : 0.018f},
            {8.0f,  7.5f,  6.2f, isDark ? 0.060f : 0.025f},
            {5.5f,  5.0f,  4.2f, isDark ? 0.075f : 0.032f},
            {3.2f,  2.8f,  2.4f, isDark ? 0.095f : 0.040f},
            {1.5f,  1.2f,  1.0f, isDark ? 0.115f : 0.048f},
        };
        for (const auto& s : shs) {
            brush->SetColor(D2D1::ColorF(0, 0, 0, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                                card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                    kCardRadius + s.ex * 0.45f, kCardRadius + s.ey * 0.45f),
                brush.Get());
        }

        // Liquid glass surface
        brush->SetColor(isDark ? Rgba(26, 31, 44, 0.96f) : Rgba(249, 251, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, kCardRadius, kCardRadius), brush.Get());

        // Top subtle specular highlight
        if (isDark) {
            brush->SetColor(Rgba(255, 255, 255, 0.16f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(card, kCardRadius, kCardRadius), brush.Get(), 1.0f);
        } else {
            brush->SetColor(Rgba(15, 23, 42, 0.10f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(card, kCardRadius, kCardRadius), brush.Get(), 1.0f);
            const D2D1_RECT_F inner = D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f);
            brush->SetColor(Rgba(255, 255, 255, 0.90f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(inner, kCardRadius - 1.0f, kCardRadius - 1.0f), brush.Get(), 1.0f);
        }

        // Left circular icon badge
        const float bx = card.left + kPadH + kBadgeSize * 0.5f;
        const float by = card.top + kTopPad + kBadgeSize * 0.5f;
        const D2D1_COLOR_F badgeBg = opts.dangerConfirm
            ? Rgba(239, 68, 68, isDark ? 0.22f : 0.12f)
            : Rgba(0, 122, 255, isDark ? 0.22f : 0.11f);
        const D2D1_COLOR_F badgeRing = opts.dangerConfirm
            ? Rgba(239, 68, 68, isDark ? 0.35f : 0.22f)
            : Rgba(0, 122, 255, isDark ? 0.35f : 0.20f);
        const D2D1_COLOR_F iconCol = opts.dangerConfirm
            ? (isDark ? Rgba(248, 113, 113, 1.0f) : Rgba(220, 38, 38, 1.0f))
            : (isDark ? Rgba(96, 165, 250, 1.0f) : Rgba(0, 112, 243, 1.0f));

        brush->SetColor(badgeBg);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), kBadgeSize * 0.5f, kBadgeSize * 0.5f), brush.Get());
        brush->SetColor(badgeRing);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), kBadgeSize * 0.5f, kBadgeSize * 0.5f), brush.Get(), 1.0f);
        DrawIconGlyph(rt, bx, by, iconCol);

        // Title & wrapped message
        const float tx = card.left + kPadH + kBadgeSize + kGapAfterIcon;
        const float tr = card.right - kPadH;
        const float ty = card.top + kTopPad;

        brush->SetColor(isDark ? Rgba(248, 250, 252, 0.98f) : Rgba(15, 23, 42, 0.96f));
        if (fontTitle && !opts.title.empty()) {
            rt->DrawTextW(opts.title.c_str(), static_cast<UINT32>(opts.title.size()), fontTitle.Get(),
                          D2D1::RectF(tx, ty, tr, ty + titleH + 4.0f), brush.Get());
        }

        brush->SetColor(isDark ? Rgba(226, 232, 240, 0.78f) : Rgba(51, 65, 85, 0.84f));
        if (fontBody && !opts.message.empty()) {
            rt->DrawTextW(opts.message.c_str(), static_cast<UINT32>(opts.message.size()), fontBody.Get(),
                          D2D1::RectF(tx, ty + titleH + 8.0f, tr, card.bottom - kFooterH - 8.0f), brush.Get());
        }

        // Subtle footer divider
        const float divY = card.bottom - kFooterH;
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.07f));
        rt->DrawLine(D2D1::Point2F(card.left + 16.0f, divY), D2D1::Point2F(card.right - 16.0f, divY), brush.Get(), 1.0f);

        // Right-aligned dual pill buttons
        const float btnTop = divY + (kFooterH - kBtnH) * 0.5f;
        confirmRect = D2D1::RectF(card.right - kPadH - confirmBtnW, btnTop, card.right - kPadH, btnTop + kBtnH);
        cancelRect = D2D1::RectF(confirmRect.left - kBtnGap - cancelBtnW, btnTop, confirmRect.left - kBtnGap, btnTop + kBtnH);

        // Cancel button (safe default, subtle outline)
        const bool hovCancel = (hoveredBtn == 2);
        brush->SetColor(hovCancel
            ? (isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.09f))
            : (isDark ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.045f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cancelRect, kBtnRadius, kBtnRadius), brush.Get());
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(cancelRect, kBtnRadius, kBtnRadius), brush.Get(), 1.0f);
        brush->SetColor(isDark ? Rgba(241, 245, 249, 0.94f) : Rgba(30, 41, 59, 0.92f));
        if (fontBtn) {
            rt->DrawTextW(opts.cancelLabel.c_str(), static_cast<UINT32>(opts.cancelLabel.size()),
                          fontBtn.Get(), cancelRect, brush.Get());
        }

        // Confirm button (danger red or Apple blue)
        const bool hovConfirm = (hoveredBtn == 1);
        D2D1_COLOR_F confirmBg = opts.dangerConfirm
            ? (hovConfirm ? Rgba(220, 38, 38, 1.0f) : Rgba(239, 68, 68, 1.0f))
            : (hovConfirm ? Rgba(0, 108, 230, 1.0f) : Rgba(0, 122, 255, 1.0f));
        if (pressed && pressedBtn == 1) {
            confirmBg = opts.dangerConfirm ? Rgba(185, 28, 28, 1.0f) : Rgba(0, 92, 204, 1.0f);
        }
        brush->SetColor(confirmBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(confirmRect, kBtnRadius, kBtnRadius), brush.Get());
        brush->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        if (fontBtn) {
            rt->DrawTextW(opts.confirmLabel.c_str(), static_cast<UINT32>(opts.confirmLabel.size()),
                          fontBtn.Get(), confirmRect, brush.Get());
        }

        surface.EndDrawAndPresent(updateWindow);
    }

    void ReleaseResources() {
        brush.Reset();
        fontTitle.Reset();
        fontBody.Reset();
        fontBtn.Reset();
    }
};

LRESULT CALLBACK GlassConfirmWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    GlassConfirmState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<GlassConfirmState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<GlassConfirmState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;

    switch (msg) {
        case WM_SETCURSOR: {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            const float dx = static_cast<float>(pt.x) / scale;
            const float dy = static_cast<float>(pt.y) / scale;
            if (PtInRectF(st->confirmRect, dx, dy) || PtInRectF(st->cancelRect, dx, dy)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                st->accepted = false;
                st->done = true;
                return 0;
            }
            if (wParam == VK_RETURN && st->opts.allowEnterToConfirm) {
                st->accepted = true;
                st->done = true;
                return 0;
            }
            break;
        case WM_CLOSE:
            st->accepted = false;
            st->done = true;
            return 0;
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int hb = 0;
            if (PtInRectF(st->confirmRect, dx, dy)) hb = 1;
            else if (PtInRectF(st->cancelRect, dx, dy)) hb = 2;
            if (hb != st->hoveredBtn) {
                st->hoveredBtn = hb;
                st->Render(true);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            st->pressed = true;
            if (PtInRectF(st->confirmRect, dx, dy)) st->pressedBtn = 1;
            else if (PtInRectF(st->cancelRect, dx, dy)) st->pressedBtn = 2;
            else st->pressedBtn = 0;
            if (st->pressedBtn != 0) {
                SetCapture(hwnd);
                st->Render(true);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            const int prevBtn = st->pressedBtn;
            st->pressed = false;
            st->pressedBtn = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (prevBtn == 1 && PtInRectF(st->confirmRect, dx, dy)) {
                st->accepted = true;
                st->done = true;
            } else if (prevBtn == 2 && PtInRectF(st->cancelRect, dx, dy)) {
                st->accepted = false;
                st->done = true;
            } else {
                st->Render(true);
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool ShowGlassConfirmDialog(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    const GlassConfirmOptions& opts) {
    GlassConfirmState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.opts = opts;
    st.MeasureLayout();

    const float effDpi = dpi > 0.0f ? dpi : 96.0f;
    const float scale = effDpi / 96.0f;
    const int pxW = static_cast<int>(std::ceil((GlassConfirmState::kCardW + GlassConfirmState::kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((st.cardH + GlassConfirmState::kPad * 2.0f) * scale));

    POINT cur{};
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - pxW) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - pxH) / 2;

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_GlassConfirm",
            L"DeskGrid Confirm",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &GlassConfirmWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(effDpi);
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());

    MSG msg{};
    while (!st.done) {
        const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm <= 0) {
            if (gm == 0) {
                PostQuitMessage(static_cast<int>(msg.wParam));
            }
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    const bool accepted = st.accepted;
    st.ReleaseResources();
    st.surface.Destroy();
    return accepted;
}

bool RenderGlassConfirmDialogPreview(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    const GlassConfirmOptions& opts,
    const std::wstring& pngPath) {
    GlassConfirmState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.opts = opts;
    st.MeasureLayout();

    const int pxW = static_cast<int>(std::ceil(GlassConfirmState::kCardW + GlassConfirmState::kPad * 2.0f));
    const int pxH = static_cast<int>(std::ceil(st.cardH + GlassConfirmState::kPad * 2.0f));

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_GlassConfirmPreview",
            L"DeskGrid Confirm Preview",
            -32000, -32000, pxW, pxH,
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            &GlassConfirmWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(96.0f);
    st.Render(false);
    const bool ok = SUCCEEDED(st.surface.SavePng(pngPath));
    st.ReleaseResources();
    st.surface.Destroy();
    return ok;
}

} // namespace dg
