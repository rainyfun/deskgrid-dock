#include "ui/organizer_popup.h"

#include <imm.h>
#include <Shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "sys/app_launcher.h"
#include "sys/icon_loader.h"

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
    D2D1_COLOR_F c1) {
    D2D1_GRADIENT_STOP stops[2] = {{0.0f, c0}, {1.0f, c1}};
    ComPtr<ID2D1GradientStopCollection> sc;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, &sc)) || !sc) return;
    ComPtr<ID2D1LinearGradientBrush> gb;
    if (SUCCEEDED(rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top), D2D1::Point2F(rc.right, rc.bottom)),
            sc.Get(), &gb)) && gb) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), gb.Get());
    }
}

std::string TrimUtf8(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

constexpr UINT kCmdOpen = 1;
constexpr UINT kCmdPin = 2;
constexpr UINT kCmdRestore = 3;
constexpr UINT kCmdNewGroupAndMove = 4;
constexpr UINT kCmdClearGroup = 5;
constexpr UINT kCmdGroupMoveBase = 100;

constexpr UINT kCmdGroupTogglePin = 3;
constexpr UINT kCmdGroupRename = 1;
constexpr UINT kCmdGroupDelete = 2;

constexpr UINT kCmdActionOrganize = 120;
constexpr UINT kCmdActionNewGroup = 121;
constexpr UINT kCmdActionRestoreAll = 122;

struct OrgMenuEntry {
    UINT id = 0;
    std::wstring label;
    bool separator = false;
    bool danger = false;
};

struct OrgGlassMenuState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    std::vector<OrgMenuEntry> items;
    bool isDark = false;
    int hovered = -1;
    UINT chosen = 0;
    bool done = false;
    bool wasOutsideDown = false;
    ULONGLONG openedAt = 0;
    float winW = 206.0f;
    float winH = 120.0f;
    std::vector<D2D1_RECT_F> itemRects;

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> font;

    static constexpr float kPad = 14.0f;
    static constexpr float kItemH = 33.0f;
    static constexpr float kSepH = 9.0f;
    static constexpr float kInnerPad = 6.0f;
    static constexpr UINT_PTR kTimerOutside = 1;

    void ComputeLayout() {
        float h = kInnerPad * 2.0f;
        for (const auto& it : items) h += it.separator ? kSepH : kItemH;
        winW = 196.0f + kPad * 2.0f;
        winH = h + kPad * 2.0f;
    }

    void Render() {
        if (!surface.RenderTarget() || !ctx) return;
        ID2D1DCRenderTarget* rt = surface.BeginDraw();
        if (!rt) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        if (!font) {
            ctx->DWriteFactory()->CreateTextFormat(
                L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"zh-CN", &font);
            if (font) {
                font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                DWRITE_TRIMMING trim{};
                trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                ComPtr<IDWriteInlineObject> ell;
                if (SUCCEEDED(ctx->DWriteFactory()->CreateEllipsisTrimmingSign(font.Get(), &ell)) && ell) {
                    font->SetTrimming(&trim, ell.Get());
                }
            }
        }
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 1.0f, winW - kPad, winH - kPad - 1.0f);
        const float r = 13.0f;

        struct Sh { float ex; float ey; float oy; float a; };
        const Sh shs[] = {
            {6.5f, 6.0f, 4.2f, isDark ? 0.014f : 0.010f},
            {5.0f, 4.5f, 3.2f, isDark ? 0.018f : 0.013f},
            {3.6f, 3.2f, 2.3f, isDark ? 0.022f : 0.016f},
            {2.4f, 2.1f, 1.5f, isDark ? 0.026f : 0.019f},
            {1.4f, 1.2f, 0.9f, isDark ? 0.030f : 0.022f},
            {0.7f, 0.6f, 0.5f, isDark ? 0.034f : 0.025f},
        };
        for (const auto& s : shs) {
            brush->SetColor(D2D1::ColorF(0, 0, 0, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                                              card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                                  r + s.ex * 0.4f, r + s.ey * 0.4f),
                brush.Get());
        }

        D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, isDark ? Rgba(42, 47, 59, 0.96f) : Rgba(252, 253, 255, 0.97f)},
            {1.0f, isDark ? Rgba(26, 30, 40, 0.95f) : Rgba(238, 243, 251, 0.96f)},
        };
        ComPtr<ID2D1GradientStopCollection> sc;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &sc)) && sc) {
            ComPtr<ID2D1LinearGradientBrush> gb;
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(card.left, card.top), D2D1::Point2F(card.left, card.bottom)),
                    sc.Get(), &gb)) && gb) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(card, r, r), gb.Get());
            }
        }
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.94f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.8f, card.top + 0.8f, card.right - 0.8f, card.bottom - 0.8f), r - 0.8f, r - 0.8f), brush.Get(), 1.0f);
        brush->SetColor(isDark ? Rgba(0, 0, 0, 0.40f) : Rgba(15, 23, 42, 0.09f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get(), 0.9f);

        itemRects.assign(items.size(), D2D1::RectF());
        float y = card.top + kInnerPad;
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& it = items[i];
            if (it.separator) {
                brush->SetColor(isDark ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.08f));
                rt->DrawLine(D2D1::Point2F(card.left + 12.0f, y + kSepH * 0.5f),
                             D2D1::Point2F(card.right - 12.0f, y + kSepH * 0.5f), brush.Get(), 1.0f);
                y += kSepH;
                continue;
            }
            const D2D1_RECT_F rc = D2D1::RectF(card.left + 6.0f, y, card.right - 6.0f, y + kItemH);
            itemRects[i] = rc;
            const bool hov = (hovered == static_cast<int>(i));
            if (hov) {
                brush->SetColor(it.danger ? Rgba(255, 59, 48, 0.90f) : Rgba(0, 122, 255, isDark ? 0.88f : 0.92f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 8.0f, 8.0f), brush.Get());
            }
            brush->SetColor(hov ? D2D1::ColorF(1, 1, 1, 1)
                                : (it.danger ? Rgba(239, 68, 68)
                                             : (isDark ? Rgba(241, 245, 249, 0.96f) : Rgba(15, 23, 42, 0.94f))));
            rt->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()), font.Get(),
                          D2D1::RectF(rc.left + 12.0f, rc.top, rc.right - 10.0f, rc.bottom), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            y += kItemH;
        }
        surface.EndDrawAndPresent(true);
    }
};

LRESULT CALLBACK OrgGlassMenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    OrgGlassMenuState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<OrgGlassMenuState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<OrgGlassMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;

    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            break;
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int next = -1;
            for (size_t i = 0; i < st->itemRects.size(); ++i) {
                if (!st->items[i].separator && PtInRectF(st->itemRects[i], dx, dy)) {
                    next = static_cast<int>(i);
                    break;
                }
            }
            if (next != st->hovered) { st->hovered = next; st->Render(); }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (size_t i = 0; i < st->itemRects.size(); ++i) {
                if (!st->items[i].separator && PtInRectF(st->itemRects[i], dx, dy)) {
                    st->chosen = st->items[i].id;
                    break;
                }
            }
            st->done = true;
            return 0;
        }
        case WM_TIMER:
            if (wParam == OrgGlassMenuState::kTimerOutside) {
                const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                                  (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                if (st->wasOutsideDown) {
                    if (!down) st->wasOutsideDown = false;
                } else if (down && GetTickCount64() - st->openedAt > 80) {
                    POINT cur{};
                    GetCursorPos(&cur);
                    RECT rc{};
                    GetWindowRect(hwnd, &rc);
                    if (!PtInRect(&rc, cur)) st->done = true;
                }
            }
            return 0;
        case WM_KILLFOCUS:
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

UINT RunOrgGlassMenu(D2DContext& ctx, HINSTANCE hInstance, bool isDark, float dpi, POINT screenPt, std::vector<OrgMenuEntry> items) {
    OrgGlassMenuState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.items = std::move(items);
    st.ComputeLayout();

    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    const int pxW = static_cast<int>(std::ceil(st.winW * scale));
    const int pxH = static_cast<int>(std::ceil(st.winH * scale));
    const int pad = static_cast<int>(std::round(OrgGlassMenuState::kPad * scale));
    int x = screenPt.x - pad;
    int y = screenPt.y - pad;
    x = std::clamp(x, static_cast<int>(mi.rcMonitor.left) + 4 - pad,
                   (std::max)(static_cast<int>(mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.right) - pxW - 4 + pad));
    y = std::clamp(y, static_cast<int>(mi.rcMonitor.top) + 4 - pad,
                   (std::max)(static_cast<int>(mi.rcMonitor.top), static_cast<int>(mi.rcMonitor.bottom) - pxH - 4 + pad));

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_OrgGlassMenu",
            L"OrganizerMenu",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &OrgGlassMenuWndProc,
            &st))) {
        return 0;
    }
    st.surface.SetDpi(dpi > 0.0f ? dpi : 96.0f);
    st.openedAt = GetTickCount64();
    st.wasOutsideDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    st.Render();
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), OrgGlassMenuState::kTimerOutside, 20, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(st.surface.Handle(), OrgGlassMenuState::kTimerOutside);
    const UINT cmd = st.chosen;
    st.brush.Reset();
    st.font.Reset();
    st.surface.Destroy();
    return cmd;
}

struct OrgInputModalState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    std::wstring title;
    std::wstring text;
    bool isDark = false;
    bool done = false;
    bool accepted = false;
    bool caretVisible = true;
    int hoveredBtn = 0; // 1 = OK, 2 = Cancel
    D2D1_RECT_F okRect{};
    D2D1_RECT_F cancelRect{};
    D2D1_RECT_F inputRect{};

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontBody;
    ComPtr<IDWriteTextFormat> fontBtn;

    static constexpr float kPad = 16.0f;
    static constexpr float kWinW = 340.0f;
    static constexpr float kWinH = 166.0f;
    static constexpr UINT_PTR kTimerCaret = 2;

    float MeasureTextWidth() const {
        if (text.empty() || !fontBody || !ctx) return 0.0f;
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()),
                fontBody.Get(), 600.0f, 36.0f, &layout)) && layout) {
            DWRITE_TEXT_METRICS tm{};
            layout->GetMetrics(&tm);
            return tm.widthIncludingTrailingWhitespace;
        }
        return 0.0f;
    }

    void SyncImePos() {
        HWND hwnd = surface.Handle();
        if (!hwnd) return;
        HIMC himc = ImmGetContext(hwnd);
        if (!himc) return;
        const float scale = surface.Scale() > 0.0f ? surface.Scale() : 1.0f;
        const float textW = MeasureTextWidth();
        const int pxX = static_cast<int>(std::round((inputRect.left + 12.0f + (std::min)(textW, inputRect.right - inputRect.left - 24.0f)) * scale));
        const int pxTop = static_cast<int>(std::round((inputRect.top + 8.0f) * scale));
        const int pxBot = static_cast<int>(std::round((inputRect.bottom + 4.0f) * scale));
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

    void Render() {
        if (!surface.RenderTarget() || !ctx) return;
        ID2D1DCRenderTarget* rt = surface.BeginDraw();
        if (!rt) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        auto mkFont = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha) {
            if (out) return;
            ctx->DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                   DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(ha);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        mkFont(fontTitle, 15.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
        mkFont(fontBody, 13.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
        mkFont(fontBtn, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 1.0f, kPad + kWinW, kPad - 1.0f + kWinH);
        const float r = 16.0f;
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh shs[] = {
            {7.5f, 6.5f, 5.0f, isDark ? 0.015f : 0.010f},
            {5.5f, 4.8f, 3.6f, isDark ? 0.020f : 0.014f},
            {3.5f, 3.0f, 2.2f, isDark ? 0.026f : 0.018f},
            {1.8f, 1.5f, 1.1f, isDark ? 0.032f : 0.022f},
        };
        for (const auto& s : shs) {
            brush->SetColor(D2D1::ColorF(0, 0, 0, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                                              card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                                  r + s.ex * 0.4f, r + s.ey * 0.4f),
                brush.Get());
        }

        brush->SetColor(isDark ? Rgba(28, 33, 45, 0.96f) : Rgba(248, 250, 254, 0.97f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get());
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.92f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get(), 1.0f);

        brush->SetColor(isDark ? Rgba(248, 250, 252) : Rgba(15, 23, 42));
        rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), fontTitle.Get(),
                      D2D1::RectF(card.left + 20.0f, card.top + 16.0f, card.right - 20.0f, card.top + 42.0f), brush.Get());

        inputRect = D2D1::RectF(card.left + 20.0f, card.top + 54.0f, card.right - 20.0f, card.top + 92.0f);
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(255, 255, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(inputRect, 9.0f, 9.0f), brush.Get());
        brush->SetColor(Rgba(0, 122, 255, 0.85f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inputRect, 9.0f, 9.0f), brush.Get(), 1.3f);

        if (!text.empty()) {
            brush->SetColor(isDark ? Rgba(248, 250, 252) : Rgba(15, 23, 42));
            rt->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fontBody.Get(),
                          D2D1::RectF(inputRect.left + 12.0f, inputRect.top, inputRect.right - 12.0f, inputRect.bottom),
                          brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (caretVisible) {
            const float maxTextW = (std::max)(0.0f, inputRect.right - inputRect.left - 24.0f);
            const float caretX = inputRect.left + 12.0f + (std::min)(MeasureTextWidth(), maxTextW);
            brush->SetColor(Rgba(0, 122, 255, 1.0f));
            rt->DrawLine(D2D1::Point2F(caretX, inputRect.top + 8.0f),
                         D2D1::Point2F(caretX, inputRect.bottom - 8.0f),
                         brush.Get(), 1.8f);
        }

        okRect = D2D1::RectF(card.right - 100.0f, card.bottom - 52.0f, card.right - 20.0f, card.bottom - 18.0f);
        cancelRect = D2D1::RectF(okRect.left - 88.0f, card.bottom - 52.0f, okRect.left - 10.0f, card.bottom - 18.0f);

        brush->SetColor(hoveredBtn == 2 ? (isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f))
                                        : (isDark ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cancelRect, 8.0f, 8.0f), brush.Get());
        brush->SetColor(isDark ? Rgba(226, 232, 240) : Rgba(51, 65, 85));
        rt->DrawTextW(L"取消", 2, fontBtn.Get(), cancelRect, brush.Get());

        brush->SetColor(hoveredBtn == 1 ? Rgba(0, 108, 230) : Rgba(0, 122, 255));
        rt->FillRoundedRectangle(D2D1::RoundedRect(okRect, 8.0f, 8.0f), brush.Get());
        brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
        rt->DrawTextW(L"确定", 2, fontBtn.Get(), okRect, brush.Get());

        surface.EndDrawAndPresent(true);
        SyncImePos();
    }
};

LRESULT CALLBACK OrgInputModalWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    OrgInputModalState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<OrgInputModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<OrgInputModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;

    switch (msg) {
        case WM_TIMER:
            if (wParam == OrgInputModalState::kTimerCaret) {
                st->caretVisible = !st->caretVisible;
                st->Render();
            }
            return 0;
        case WM_SETCURSOR: {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            const float dx = static_cast<float>(pt.x) / scale;
            const float dy = static_cast<float>(pt.y) / scale;
            if (PtInRectF(st->inputRect, dx, dy)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            break;
        }
        case WM_IME_STARTCOMPOSITION:
            st->caretVisible = true;
            st->SyncImePos();
            break;
        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == L'\r') { st->accepted = true; st->done = true; return 0; }
            if (ch == 27) { st->done = true; return 0; }
            if (ch == L'\b') {
                if (!st->text.empty()) st->text.pop_back();
                st->caretVisible = true;
                st->Render();
                return 0;
            }
            if (ch >= 32 && st->text.size() < 24) {
                st->text.push_back(ch);
                st->caretVisible = true;
                st->Render();
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            if (wParam == VK_RETURN) { st->accepted = true; st->done = true; return 0; }
            break;
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PtInRectF(st->inputRect, dx, dy)) {
                st->caretVisible = true;
                st->Render();
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int hb = 0;
            if (PtInRectF(st->okRect, dx, dy)) hb = 1;
            else if (PtInRectF(st->cancelRect, dx, dy)) hb = 2;
            if (hb != st->hoveredBtn) { st->hoveredBtn = hb; st->Render(); }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PtInRectF(st->okRect, dx, dy)) { st->accepted = true; st->done = true; }
            else if (PtInRectF(st->cancelRect, dx, dy)) { st->done = true; }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowOrganizerInputModal(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    const std::wstring& title,
    const std::wstring& initial,
    std::wstring& outText) {
    OrgInputModalState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.title = title;
    st.text = initial;
    st.caretVisible = true;

    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    const int pxW = static_cast<int>(std::ceil((OrgInputModalState::kWinW + OrgInputModalState::kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((OrgInputModalState::kWinH + OrgInputModalState::kPad * 2.0f) * scale));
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
            L"DeskGridNativeV2_OrgInputModal",
            L"OrganizerInput",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &OrgInputModalWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(dpi > 0.0f ? dpi : 96.0f);
    st.Render();
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), OrgInputModalState::kTimerCaret, 530, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(st.surface.Handle(), OrgInputModalState::kTimerCaret);
    const bool ok = st.accepted;
    outText = st.text;
    st.brush.Reset();
    st.fontTitle.Reset();
    st.fontBody.Reset();
    st.fontBtn.Reset();
    st.surface.Destroy();
    return ok;
}

} // namespace

OrganizerPopup::OrganizerPopup(D2DContext& ctx)
    : ctx_(ctx) {}

OrganizerPopup::~OrganizerPopup() {
    Destroy();
}

LRESULT CALLBACK OrganizerPopup::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    OrganizerPopup* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<OrganizerPopup*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<OrganizerPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OrganizerPopup::ToggleAt(
    HINSTANCE hInstance,
    HWND dockHwnd,
    POINT anchorCenterScreen,
    bool isDark,
    OrganizerPopupCallbacks callbacks,
    const std::string& initialGroup) {
    if (visible_ && initialGroup.empty()) {
        Hide();
        return;
    }
    // Debounce click-outside close immediately followed by click-on-Dock-icon reopen!
    if (!visible_ && initialGroup.empty() && GetTickCount64() - lastClosedAt_ < 280) {
        return;
    }

    hInstance_ = hInstance;
    dockHwnd_ = dockHwnd;
    isDark_ = isDark;
    callbacks_ = std::move(callbacks);
    previewMode_ = false;
    scrollY_ = 0.0f;
    pressTileIdx_ = -1;
    dragCurIdx_ = -1;
    dropGroupIdx_ = -1;
    draggingTile_ = false;
    pressGroupIdx_ = -1;
    dragGroupTargetIdx_ = -1;
    draggingGroup_ = false;
    if (!initialGroup.empty()) {
        activeCustomGroup_ = initialGroup;
    }

    HMONITOR mon = MonitorFromPoint(anchorCenterScreen, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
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
                L"DeskGridNativeV2_OrganizerPopup",
                L"桌面收纳箱",
                x, y, pxW, pxH,
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                &OrganizerPopup::WndProc,
                this))) {
            return;
        }
        created_ = true;
    } else {
        surface_.SetBounds(x, y, pxW, pxH);
    }

    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    RefreshEntries(false);
    Render(true);
    surface_.Show(SW_SHOW);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(surface_.Handle());
    SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
    visible_ = true;
}

void OrganizerPopup::RefreshEntries(bool repaint) {
    if (!previewMode_) {
        allEntries_.clear();
        for (const auto& e : DesktopOrganizer::Instance().Entries()) {
            if (e.category == OrganizeCategory::App) {
                allEntries_.push_back(e);
            }
        }
        customGroups_ = DesktopOrganizer::Instance().CustomGroups();
        if (!activeCustomGroup_.empty() &&
            std::find(customGroups_.begin(), customGroups_.end(), activeCustomGroup_) == customGroups_.end()) {
            activeCustomGroup_.clear();
        }
    }
    RebuildFilteredList();
    if (repaint && visible_ && created_) {
        Render(true);
    }
}

void OrganizerPopup::UpdateTheme(bool isDark) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (visible_ && created_) Render(true);
}

void OrganizerPopup::Hide() {
    if (!created_ || !visible_) return;
    KillTimer(surface_.Handle(), kTimerOutside);
    if (dragGhost_) dragGhost_->Hide();
    draggingTile_ = false;
    pressTileIdx_ = -1;
    dragCurIdx_ = -1;
    dropGroupIdx_ = -1;
    pressGroupIdx_ = -1;
    dragGroupTargetIdx_ = -1;
    dragGroupInsertSlot_ = -1;
    draggingGroup_ = false;
    if (GetCapture() == surface_.Handle()) ReleaseCapture();
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
    lastClosedAt_ = GetTickCount64();
    iconCache_.clear();
    allEntries_.clear();
    filtered_.clear();
    ReleaseResources();
    surface_.ReleaseTransientBuffers();
    HeapCompact(GetProcessHeap(), 0);
    if (callbacks_.onClosed) callbacks_.onClosed();
}

void OrganizerPopup::Destroy() {
    visible_ = false;
    if (dragGhost_) {
        dragGhost_->Destroy();
        dragGhost_.reset();
    }
    iconCache_.clear();
    ReleaseResources();
    if (created_) {
        surface_.Destroy();
        created_ = false;
    }
}

bool OrganizerPopup::RenderPreview(HINSTANCE hInstance, bool isDark, const std::wstring& pngPath) {
    hInstance_ = hInstance;
    isDark_ = isDark;
    previewMode_ = true;
    allEntries_ = DesktopOrganizer::Instance().Entries();
    customGroups_ = DesktopOrganizer::Instance().CustomGroups();
    if (allEntries_.empty()) {
        customGroups_ = {"看盘", "开发工具"};
        allEntries_ = {
            {"p1",  L"Chrome",        L"", L"", OrganizeCategory::App,      false, 0, 0, true,  "开发工具"},
            {"p2",  L"VS Code",       L"", L"", OrganizeCategory::App,      false, 0, 0, false, "开发工具"},
            {"p3",  L"微信",          L"", L"", OrganizeCategory::App,      false, 0, 0, true,  ""},
            {"p4",  L"富途牛牛",      L"", L"", OrganizeCategory::App,      false, 0, 0, false, "看盘"},
            {"p5",  L"TradingView",   L"", L"", OrganizeCategory::App,      false, 0, 0, false, "看盘"},
            {"p6",  L"飞书",          L"", L"", OrganizeCategory::App,      false, 0, 0, false, ""},
            {"p7",  L"项目资料",      L"", L"", OrganizeCategory::Folder,   false, 0, 0, false, "开发工具"},
            {"p8",  L"工作文档",      L"", L"", OrganizeCategory::Folder,   false, 0, 0, false, ""},
            {"p9",  L"素材库",        L"", L"", OrganizeCategory::Folder,   false, 0, 0, false, ""},
            {"p10", L"季度报告.pdf",  L"", L"", OrganizeCategory::Document, false, 0, 0, false, ""},
            {"p11", L"会议纪要.docx", L"", L"", OrganizeCategory::Document, false, 0, 0, false, ""},
            {"p12", L"预算表.xlsx",   L"", L"", OrganizeCategory::Document, false, 0, 0, false, "看盘"},
        };
    }
    RebuildFilteredList();

    const int pxW = static_cast<int>(kWinW + kPad * 2.0f);
    const int pxH = static_cast<int>(kWinH + kPad * 2.0f);
    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_OrganizerPreview",
                L"桌面收纳箱预览",
                -32000, -32000, pxW, pxH,
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                &OrganizerPopup::WndProc,
                this))) {
            return false;
        }
        created_ = true;
    }
    surface_.SetDpi(96.0f);
    Render(false);
    const bool ok = SUCCEEDED(surface_.SavePng(pngPath));
    Destroy();
    return ok;
}

void OrganizerPopup::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!rt || !dw) return;
    if (!brush_) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);

    auto mk = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha, bool ellipsis = false) {
        if (out) return;
        dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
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

    mk(fontTitle_, 17.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontBtn_, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontPill_, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontLabel_, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontTile_, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    mk(fontGlyph_, 21.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontHint_, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontClose_, 16.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void OrganizerPopup::ReleaseResources() {
    brush_.Reset();
    fontTitle_.Reset();
    fontBtn_.Reset();
    fontPill_.Reset();
    fontLabel_.Reset();
    fontTile_.Reset();
    fontGlyph_.Reset();
    fontHint_.Reset();
    fontClose_.Reset();
}

float OrganizerPopup::MaxScrollDip() const {
    const int rows = static_cast<int>((filtered_.size() + kCols - 1) / kCols);
    return (std::max)(0.0f, rows * kRowH + 12.0f - kViewportH);
}

void OrganizerPopup::RebuildFilteredList() {
    filtered_.clear();
    for (const auto& e : allEntries_) {
        if (activeCustomGroup_.empty() || e.customGroup == activeCustomGroup_) {
            filtered_.push_back(e);
        }
    }
    scrollY_ = std::clamp(scrollY_, 0.0f, MaxScrollDip());
}

ID2D1Bitmap* OrganizerPopup::GetOrLoadIcon(const OrganizedEntry& e) {
    if (e.archivedPath.empty()) return nullptr;
    auto it = iconCache_.find(e.id);
    if (it != iconCache_.end()) return it->second.Get();

    const IconPixels px = IconLoader::LoadFromPath(e.archivedPath, 128);
    if (!px.IsValid() || !surface_.RenderTarget()) return nullptr;
    ComPtr<ID2D1Bitmap> bmp;
    D2D1_BITMAP_PROPERTIES props{};
    props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    if (SUCCEEDED(surface_.RenderTarget()->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(px.width), static_cast<UINT32>(px.height)),
            px.bgra.data(), static_cast<UINT32>(px.width * 4), props, &bmp)) && bmp) {
        ID2D1Bitmap* raw = bmp.Get();
        iconCache_[e.id] = std::move(bmp);
        return raw;
    }
    return nullptr;
}

void OrganizerPopup::ShowActionsMenu(POINT screenPt) {
    KillTimer(surface_.Handle(), kTimerOutside);
    const UINT cmd = RunOrgGlassMenu(ctx_, hInstance_, isDark_, surface_.Dpi(), screenPt, {
        {kCmdActionOrganize, L"一键收纳桌面"},
        {kCmdActionNewGroup, L"新建自定义分组…"},
        {0, L"", true},
        {kCmdActionRestoreAll, L"全部还原到桌面"},
    });
    if (visible_ && surface_.Handle()) {
        SetForegroundWindow(surface_.Handle());
        SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
    }

    if (cmd == kCmdActionOrganize) {
        if (callbacks_.onOrganizeAll) callbacks_.onOrganizeAll();
        RefreshEntries(true);
    } else if (cmd == kCmdActionNewGroup) {
        KillTimer(surface_.Handle(), kTimerOutside);
        std::wstring newGroup;
        if (ShowOrganizerInputModal(ctx_, hInstance_, isDark_, surface_.Dpi(),
                                    L"新建自定义分组", L"", newGroup)) {
            const std::string trimmed = TrimUtf8(AppLauncher::WideToUtf8(newGroup));
            if (!trimmed.empty()) {
                // AddCustomGroup returns false when the name already exists; in that case
                // just jump to the existing group instead of silently doing nothing.
                DesktopOrganizer::Instance().AddCustomGroup(trimmed);
                const auto& groups = DesktopOrganizer::Instance().CustomGroups();
                if (std::find(groups.begin(), groups.end(), trimmed) != groups.end()) {
                    activeCustomGroup_ = trimmed;
                    RefreshEntries(true);
                }
            }
        }
        if (visible_ && surface_.Handle()) {
            SetForegroundWindow(surface_.Handle());
            SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
        }
    } else if (cmd == kCmdActionRestoreAll) {
        if (callbacks_.onRestoreAll) callbacks_.onRestoreAll();
        RefreshEntries(true);
    }
}

void OrganizerPopup::ShowGroupContextMenu(const std::string& groupName, POINT screenPt) {
    KillTimer(surface_.Handle(), kTimerOutside);
    const bool isPinned = DesktopOrganizer::Instance().IsGroupPinnedToDock(groupName);
    const UINT cmd = RunOrgGlassMenu(ctx_, hInstance_, isDark_, surface_.Dpi(), screenPt, {
        {kCmdGroupTogglePin, isPinned ? L"取消固定到 Dock 栏旁" : L"固定到 Dock 栏旁"},
        {0, L"", true},
        {kCmdGroupRename, L"重命名分组…"},
        {0, L"", true},
        {kCmdGroupDelete, L"删除分组", false, true},
    });
    if (visible_ && surface_.Handle()) {
        SetForegroundWindow(surface_.Handle());
        SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
    }

    if (cmd == kCmdGroupTogglePin) {
        if (DesktopOrganizer::Instance().SetGroupPinnedToDock(groupName, !isPinned)) {
            if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
            Render(true);
        }
    } else if (cmd == kCmdGroupRename) {
        KillTimer(surface_.Handle(), kTimerOutside);
        std::wstring nextName;
        if (ShowOrganizerInputModal(ctx_, hInstance_, isDark_, surface_.Dpi(),
                                    L"重命名分组",
                                    AppLauncher::Utf8ToWide(groupName), nextName)) {
            const std::string trimmed = TrimUtf8(AppLauncher::WideToUtf8(nextName));
            if (!trimmed.empty() && DesktopOrganizer::Instance().RenameCustomGroup(groupName, trimmed)) {
                if (activeCustomGroup_ == groupName) activeCustomGroup_ = trimmed;
                if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
                RefreshEntries(true);
            }
        }
        if (visible_ && surface_.Handle()) {
            SetForegroundWindow(surface_.Handle());
            SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
        }
    } else if (cmd == kCmdGroupDelete) {
        if (DesktopOrganizer::Instance().DeleteCustomGroup(groupName)) {
            if (activeCustomGroup_ == groupName) activeCustomGroup_.clear();
            if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
            RefreshEntries(true);
        }
    }
}

void OrganizerPopup::ShowTileContextMenu(const OrganizedEntry& entry, POINT screenPt) {
    std::vector<OrgMenuEntry> items;
    items.push_back({kCmdOpen, L"打开"});
    if (!entry.pinnedToDock) {
        items.push_back({kCmdPin, L"固定到 Dock 栏"});
    }
    items.push_back({0, L"", true});
    for (size_t gi = 0; gi < customGroups_.size() && gi < 12; ++gi) {
        if (customGroups_[gi] == entry.customGroup) continue;
        items.push_back({static_cast<UINT>(kCmdGroupMoveBase + gi),
                         L"移至「" + AppLauncher::Utf8ToWide(customGroups_[gi]) + L"」"});
    }
    items.push_back({kCmdNewGroupAndMove, L"+ 新建分组并移入…"});
    if (!entry.customGroup.empty()) {
        items.push_back({kCmdClearGroup, L"移出当前分组"});
    }
    items.push_back({0, L"", true});
    items.push_back({kCmdRestore, L"还原到桌面"});

    KillTimer(surface_.Handle(), kTimerOutside);
    const UINT cmd = RunOrgGlassMenu(ctx_, hInstance_, isDark_, surface_.Dpi(), screenPt, std::move(items));
    if (visible_ && surface_.Handle()) {
        SetForegroundWindow(surface_.Handle());
        SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
    }

    if (cmd == kCmdOpen) {
        if (callbacks_.onLaunchEntry) callbacks_.onLaunchEntry(entry);
        Hide();
    } else if (cmd == kCmdPin) {
        if (callbacks_.onPinToDock) callbacks_.onPinToDock(entry);
        RefreshEntries(true);
    } else if (cmd == kCmdRestore) {
        if (callbacks_.onRestoreSingle) callbacks_.onRestoreSingle(entry.id, std::nullopt);
        RefreshEntries(true);
    } else if (cmd == kCmdClearGroup) {
        DesktopOrganizer::Instance().SetEntryCustomGroup(entry.id, "");
        if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
        RefreshEntries(true);
    } else if (cmd == kCmdNewGroupAndMove) {
        KillTimer(surface_.Handle(), kTimerOutside);
        std::wstring newGroup;
        if (ShowOrganizerInputModal(ctx_, hInstance_, isDark_, surface_.Dpi(),
                                    L"新建分组", L"", newGroup)) {
            const std::string trimmed = TrimUtf8(AppLauncher::WideToUtf8(newGroup));
            if (!trimmed.empty()) {
                DesktopOrganizer::Instance().SetEntryCustomGroup(entry.id, trimmed);
                if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
                RefreshEntries(true);
            }
        }
        if (visible_ && surface_.Handle()) {
            SetForegroundWindow(surface_.Handle());
            SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
        }
    } else if (cmd >= kCmdGroupMoveBase && cmd < kCmdGroupMoveBase + customGroups_.size()) {
        const std::string targetGroup = customGroups_[cmd - kCmdGroupMoveBase];
        DesktopOrganizer::Instance().SetEntryCustomGroup(entry.id, targetGroup);
        if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
        RefreshEntries(true);
    }
}

LRESULT OrganizerPopup::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE: {
            if (visible_) {
                HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (!GetMonitorInfoW(mon, &mi)) {
                    mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
                }
                const UINT newDpi = (msg == WM_DPICHANGED && HIWORD(wParam))
                    ? HIWORD(wParam)
                    : LayeredSurface::QueryMonitorDpi(mon);
                const float newScale = static_cast<float>(newDpi > 0 ? newDpi : 96) / 96.0f;
                const int pxW = static_cast<int>(std::ceil((kWinW + kPad * 2.0f) * newScale));
                const int pxH = static_cast<int>(std::ceil((kWinH + kPad * 2.0f) * newScale));
                const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - pxW) / 2;
                const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - pxH) / 2;
                surface_.SetDpi(static_cast<float>(newDpi > 0 ? newDpi : 96));
                surface_.SetBounds(x, y, pxW, pxH);
                Render(true);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            break;
        case WM_TIMER:
            if (wParam == kTimerOutside && visible_ && !draggingTile_) {
                const HWND fg = GetForegroundWindow();
                if (fg != hwnd) {
                    // If the user is actively clicking the Dock Organizer icon, let ToggleAt close cleanly!
                    if (fg == dockHwnd_ && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                        return 0;
                    }
                    Hide();
                }
            }
            return 0;
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            scrollY_ = std::clamp(scrollY_ - (delta > 0 ? 56.0f : -56.0f), 0.0f, MaxScrollDip());
            Render(true);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (pressGroupIdx_ >= 0 && pressGroupIdx_ < static_cast<int>(customGroups_.size())) {
                POINT cur{};
                GetCursorPos(&cur);
                if (!draggingGroup_ && std::abs(cur.x - pressScreenPt_.x) > 6) {
                    draggingGroup_ = true;
                }
                if (draggingGroup_) {
                    dragGroupCursorX_ = dx;
                    int visCount = 0;
                    int insertSlot = 0;
                    for (const auto& h : hits_) {
                        if (h.kind != HitKind::CustomGroupTab) continue;
                        ++visCount;
                        const float midX = (h.rect.left + h.rect.right) * 0.5f;
                        if (midX < dx) ++insertSlot;
                    }
                    int target = (insertSlot > pressGroupIdx_) ? (insertSlot - 1) : insertSlot;
                    const int maxIdx = (std::max)(0, static_cast<int>(customGroups_.size()) - 1);
                    target = std::clamp(target, 0, maxIdx);
                    dragGroupInsertSlot_ = std::clamp(insertSlot, 0, visCount);
                    dragGroupTargetIdx_ = target;
                    Render(true);
                }
                return 0;
            }
            if (pressTileIdx_ >= 0 && dragCurIdx_ >= 0 && dragCurIdx_ < static_cast<int>(filtered_.size())) {
                POINT cur{};
                GetCursorPos(&cur);
                if (!draggingTile_ && (std::abs(cur.x - pressScreenPt_.x) > 7 || std::abs(cur.y - pressScreenPt_.y) > 7)) {
                    draggingTile_ = true;
                    if (!dragGhost_) dragGhost_ = std::make_unique<DragGhostWindow>(ctx_);
                    const IconPixels px = IconLoader::LoadFromPath(draggedEntry_.archivedPath, 96);
                    dragGhost_->Show(hInstance_, px, L"拖拽排序或移入分组", cur, isDark_);
                    Render(true);
                }
                if (draggingTile_) {
                    RECT winRc{};
                    GetWindowRect(hwnd, &winRc);
                    if (!PtInRect(&winRc, cur)) {
                        // Seamlessly hand off to native OLE drag-out to Desktop or Dock!
                        const OrganizedEntry entry = draggedEntry_;
                        if (dragGhost_) dragGhost_->Hide();
                        pressTileIdx_ = -1;
                        dragCurIdx_ = -1;
                        dropGroupIdx_ = -1;
                        draggingTile_ = false;
                        if (GetCapture() == hwnd) ReleaseCapture();
                        RefreshEntries(false);
                        KillTimer(hwnd, kTimerOutside);

                        DWORD effect = DROPEFFECT_NONE;
                        DesktopOrganizer::Instance().RunOleDragMoveToShell(hwnd, entry.archivedPath, &effect);

                        std::error_code ec;
                        if (!std::filesystem::exists(entry.archivedPath, ec)) {
                            DesktopOrganizer::Instance().RemoveEntryById(entry.id);
                            if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
                        }
                        RefreshEntries(true);
                        if (visible_ && surface_.Handle()) {
                            SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);
                        }
                        return 0;
                    }

                    // Check if hovering over a custom group tab pill to move app into that group
                    int hitG = -1;
                    for (const auto& h : hits_) {
                        if (h.kind == HitKind::CustomGroupTab && PtInRectF(h.rect, dx, dy)) {
                            hitG = h.index;
                            break;
                        }
                    }
                    if (hitG >= 0) {
                        if (dragGhost_) {
                            dragGhost_->MoveTo(cur, L"移入「" + AppLauncher::Utf8ToWide(customGroups_[static_cast<size_t>(hitG)]) + L"」");
                        }
                        if (dropGroupIdx_ != hitG) {
                            dropGroupIdx_ = hitG;
                            Render(true);
                        }
                        return 0;
                    }

                    if (dragGhost_) dragGhost_->MoveTo(cur, L"拖拽排序");
                    const bool groupChanged = (dropGroupIdx_ != -1);
                    dropGroupIdx_ = -1;

                    const float gridClipLeft = kPad + 20.0f;
                    const float gridClipRight = kPad + kWinW - 20.0f;
                    const float gridW = kCols * kColW;
                    const float startX = (gridClipLeft + gridClipRight - gridW) * 0.5f;
                    const float startY = (kPad - 2.0f) + 56.0f + 14.0f + 6.0f;
                    const int col = std::clamp(static_cast<int>((dx - startX) / kColW), 0, kCols - 1);
                    const int row = (std::max)(0, static_cast<int>((dy - startY + scrollY_) / kRowH));
                    const int targetIdx = std::clamp(row * kCols + col, 0, static_cast<int>(filtered_.size()) - 1);
                    if (targetIdx != dragCurIdx_) {
                        OrganizedEntry moved = std::move(filtered_[static_cast<size_t>(dragCurIdx_)]);
                        filtered_.erase(filtered_.begin() + dragCurIdx_);
                        filtered_.insert(filtered_.begin() + targetIdx, std::move(moved));
                        dragCurIdx_ = targetIdx;
                        Render(true);
                    } else if (groupChanged) {
                        Render(true);
                    }
                }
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
                if (it->kind == HitKind::BtnClose) {
                    Hide();
                    return 0;
                }
                if (it->kind == HitKind::BtnActionsMenu) {
                    POINT pt{
                        static_cast<LONG>(std::lround(it->rect.left * scale)),
                        static_cast<LONG>(std::lround((it->rect.bottom + 4.0f) * scale))
                    };
                    ClientToScreen(hwnd, &pt);
                    ShowActionsMenu(pt);
                    return 0;
                }
                if (it->kind == HitKind::AllTab) {
                    activeCustomGroup_.clear();
                    activeFilter_ = Filter::All;
                    scrollY_ = 0.0f;
                    RebuildFilteredList();
                    Render(true);
                    return 0;
                }
                if (it->kind == HitKind::CustomGroupTab) {
                    if (it->index >= 0 && it->index < static_cast<int>(customGroups_.size())) {
                        pressGroupIdx_ = it->index;
                        dragGroupTargetIdx_ = it->index;
                        dragGroupInsertSlot_ = it->index;
                        dragGroupCursorX_ = dx;
                        draggingGroup_ = false;
                        GetCursorPos(&pressScreenPt_);
                        SetCapture(hwnd);
                    }
                    return 0;
                }
                if (it->kind == HitKind::Tile) {
                    if (it->index >= 0 && it->index < static_cast<int>(filtered_.size())) {
                        pressTileIdx_ = it->index;
                        dragCurIdx_ = it->index;
                        draggedEntry_ = filtered_[static_cast<size_t>(it->index)];
                        dropGroupIdx_ = -1;
                        GetCursorPos(&pressScreenPt_);
                        draggingTile_ = false;
                        SetCapture(hwnd);
                    }
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (pressGroupIdx_ >= 0) {
                const int fromG = pressGroupIdx_;
                const int toG = dragGroupTargetIdx_;
                const bool wasDragG = draggingGroup_;
                pressGroupIdx_ = -1;
                dragGroupTargetIdx_ = -1;
                dragGroupInsertSlot_ = -1;
                draggingGroup_ = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (wasDragG) {
                    if (fromG != toG && toG >= 0 && toG < static_cast<int>(customGroups_.size())) {
                        if (DesktopOrganizer::Instance().ReorderCustomGroup(static_cast<size_t>(fromG), static_cast<size_t>(toG))) {
                            if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
                        }
                        RefreshEntries(true);
                    } else {
                        Render(true);
                    }
                } else if (fromG >= 0 && fromG < static_cast<int>(customGroups_.size())) {
                    const std::string& g = customGroups_[static_cast<size_t>(fromG)];
                    activeCustomGroup_ = (activeCustomGroup_ == g) ? "" : g;
                    scrollY_ = 0.0f;
                    RebuildFilteredList();
                    Render(true);
                }
                return 0;
            }

            const int origIdx = pressTileIdx_;
            const int finalIdx = dragCurIdx_;
            const int dropG = dropGroupIdx_;
            const bool wasDragging = draggingTile_;
            const OrganizedEntry draggedCopy = draggedEntry_;
            pressTileIdx_ = -1;
            dragCurIdx_ = -1;
            dropGroupIdx_ = -1;
            draggingTile_ = false;
            if (dragGhost_) dragGhost_->Hide();
            if (GetCapture() == hwnd) ReleaseCapture();

            if (origIdx >= 0) {
                if (wasDragging) {
                    if (dropG >= 0 && dropG < static_cast<int>(customGroups_.size())) {
                        DesktopOrganizer::Instance().SetEntryCustomGroup(draggedCopy.id, customGroups_[static_cast<size_t>(dropG)]);
                        if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
                        RefreshEntries(true);
                    } else if (finalIdx != origIdx && finalIdx >= 0 && finalIdx < static_cast<int>(filtered_.size())) {
                        std::vector<std::string> orderedIds;
                        orderedIds.reserve(filtered_.size());
                        for (const auto& e : filtered_) orderedIds.push_back(e.id);
                        if (DesktopOrganizer::Instance().ReorderEntriesByIds(orderedIds)) {
                            if (callbacks_.onPinnedGroupsChanged) callbacks_.onPinnedGroupsChanged();
                        }
                        RefreshEntries(true);
                    } else {
                        Render(true);
                    }
                    return 0;
                }
                if (origIdx < static_cast<int>(filtered_.size())) {
                    if (callbacks_.onLaunchEntry) callbacks_.onLaunchEntry(filtered_[static_cast<size_t>(origIdx)]);
                    Hide();
                }
                return 0;
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
                POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                ClientToScreen(hwnd, &pt);
                if (it->kind == HitKind::Tile && it->index >= 0 && it->index < static_cast<int>(filtered_.size())) {
                    ShowTileContextMenu(filtered_[static_cast<size_t>(it->index)], pt);
                    return 0;
                }
                if (it->kind == HitKind::CustomGroupTab && it->index >= 0 && it->index < static_cast<int>(customGroups_.size())) {
                    ShowGroupContextMenu(customGroups_[static_cast<size_t>(it->index)], pt);
                    return 0;
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (dragGhost_) dragGhost_->Hide();
            pressTileIdx_ = -1;
            dragCurIdx_ = -1;
            dropGroupIdx_ = -1;
            draggingTile_ = false;
            pressGroupIdx_ = -1;
            dragGroupTargetIdx_ = -1;
            dragGroupInsertSlot_ = -1;
            draggingGroup_ = false;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OrganizerPopup::Render(bool updateWindow) {
    if (!surface_.RenderTarget()) return;
    EnsureResources();
    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return;

    hits_.clear();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const D2D1_RECT_F win = D2D1::RectF(kPad, kPad - 2.0f, kPad + kWinW, kPad - 2.0f + kWinH);
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);

    struct Sh { float ex; float ey; float oy; float a; };
    const Sh shs[] = {
        {9.0f, 8.0f, 6.0f, isDark_ ? 0.012f : 0.008f},
        {7.4f, 6.6f, 4.9f, isDark_ ? 0.015f : 0.010f},
        {5.9f, 5.2f, 4.0f, isDark_ ? 0.018f : 0.012f},
        {4.6f, 4.1f, 3.1f, isDark_ ? 0.022f : 0.015f},
        {3.4f, 3.0f, 2.3f, isDark_ ? 0.026f : 0.018f},
        {2.4f, 2.1f, 1.6f, isDark_ ? 0.030f : 0.020f},
        {1.5f, 1.3f, 1.0f, isDark_ ? 0.032f : 0.022f},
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

    ComPtr<ID2D1RoundedRectangleGeometry> winGeo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(win, kWinRadius, kWinRadius), &winGeo))) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), winGeo.Get()), nullptr);

        brush_->SetColor(isDark_ ? Rgba(20, 25, 36, 0.90f) : Rgba(246, 249, 254, 0.92f));
        rt->FillRectangle(win, brush_.Get());

        // Header (56 DIP)
        const D2D1_RECT_F head = D2D1::RectF(win.left, win.top, win.right, win.top + 56.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
        rt->DrawLine(D2D1::Point2F(head.left + 20.0f, head.bottom), D2D1::Point2F(head.right - 20.0f, head.bottom), brush_.Get(), 1.0f);

        // Unified single-row header: Title + count + 全部 + user custom groups + "+ 新建分组"
        const wchar_t* title = L"桌面收纳箱";
        brush_->SetColor(fg);
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fontTitle_.Get(),
                      D2D1::RectF(head.left + 24.0f, head.top, head.left + 126.0f, head.bottom), brush_.Get());

        // Right-side actions
        const D2D1_RECT_F closeRc = D2D1::RectF(head.right - 44.0f, head.top + 15.0f, head.right - 18.0f, head.top + 41.0f);
        if (hoverKind_ == HitKind::BtnClose) {
            brush_->SetColor(Rgba(255, 59, 48, isDark_ ? 0.24f : 0.14f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(closeRc, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(Rgba(220, 38, 38));
        } else {
            brush_->SetColor(muted);
        }
        rt->DrawTextW(L"×", 1, fontClose_.Get(), closeRc, brush_.Get());
        hits_.push_back({HitKind::BtnClose, closeRc, 0});

        const D2D1_RECT_F btnMenu = D2D1::RectF(closeRc.left - 84.0f, head.top + 13.0f, closeRc.left - 10.0f, head.top + 43.0f);
        const bool mHov = (hoverKind_ == HitKind::BtnActionsMenu);
        brush_->SetColor(mHov ? Rgba(0, 110, 235) : Rgba(0, 122, 255));
        rt->FillRoundedRectangle(D2D1::RoundedRect(btnMenu, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        const wchar_t* mTxt = L"管理 ▾";
        rt->DrawTextW(mTxt, static_cast<UINT32>(wcslen(mTxt)), fontBtn_.Get(), btnMenu, brush_.Get());
        hits_.push_back({HitKind::BtnActionsMenu, btnMenu, 0});

        // Single-row user-defined group pills right beside title
        float gx = head.left + 126.0f;
        const float gy = head.top + 14.0f;
        const float maxGx = btnMenu.left - 14.0f;

        wchar_t allLbl[24]{};
        swprintf_s(allLbl, L"全部 %zu", allEntries_.size());
        const D2D1_RECT_F allPill = D2D1::RectF(gx, gy, gx + 72.0f, gy + 28.0f);
        const bool allActive = activeCustomGroup_.empty();
        const bool allHov = (hoverKind_ == HitKind::AllTab);
        if (allActive) {
            brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.28f : 0.14f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(allPill, 14.0f, 14.0f), brush_.Get());
            brush_->SetColor(isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220));
        } else {
            brush_->SetColor(allHov ? (isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(15, 23, 42, 0.06f))
                                    : (isDark_ ? Rgba(255, 255, 255, 0.05f) : Rgba(15, 23, 42, 0.035f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(allPill, 14.0f, 14.0f), brush_.Get());
            brush_->SetColor(muted);
        }
        rt->DrawTextW(allLbl, static_cast<UINT32>(wcslen(allLbl)), fontPill_.Get(), allPill, brush_.Get());
        hits_.push_back({HitKind::AllTab, allPill, 0});
        gx += 80.0f;

        std::vector<std::pair<D2D1_RECT_F, std::wstring>> groupPills;
        groupPills.reserve(customGroups_.size());
        for (size_t gi = 0; gi < customGroups_.size(); ++gi) {
            const std::string& gName = customGroups_[gi];
            size_t cnt = 0;
            for (const auto& e : allEntries_) {
                if (e.customGroup == gName) ++cnt;
            }
            const std::wstring wName = AppLauncher::Utf8ToWide(gName) + L" " + std::to_wstring(cnt);
            float pillW = 68.0f;
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(ctx_.DWriteFactory()->CreateTextLayout(
                    wName.c_str(), static_cast<UINT32>(wName.size()), fontPill_.Get(), 180.0f, 28.0f, &layout)) && layout) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                pillW = (std::max)(56.0f, tm.widthIncludingTrailingWhitespace + 22.0f);
            }
            if (gx + pillW > maxGx) break;
            const D2D1_RECT_F gPill = D2D1::RectF(gx, gy, gx + pillW, gy + 28.0f);
            const bool active = (activeCustomGroup_ == gName);
            const bool hov = (hoverKind_ == HitKind::CustomGroupTab && hoverIndex_ == static_cast<int>(gi));
            const bool isPinnedDock = DesktopOrganizer::Instance().IsGroupPinnedToDock(gName);
            const bool isDropTarget = (draggingTile_ && dropGroupIdx_ == static_cast<int>(gi));
            const bool isDraggedSource = (draggingGroup_ && pressGroupIdx_ == static_cast<int>(gi));
            if (isDraggedSource) {
                brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.14f : 0.08f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(gPill, 14.0f, 14.0f), brush_.Get());
                brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.42f : 0.36f));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(gPill, 14.0f, 14.0f), brush_.Get(), 1.2f);
            } else if (active) {
                brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.30f : 0.15f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(gPill, 14.0f, 14.0f), brush_.Get());
            } else {
                brush_->SetColor(hov && !draggingGroup_ ? (isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(15, 23, 42, 0.07f))
                                                        : (isDark_ ? Rgba(255, 255, 255, 0.055f) : Rgba(15, 23, 42, 0.04f)));
                rt->FillRoundedRectangle(D2D1::RoundedRect(gPill, 14.0f, 14.0f), brush_.Get());
            }
            if (isDropTarget) {
                brush_->SetColor(Rgba(0, 122, 255, 0.88f));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(gPill, 14.0f, 14.0f), brush_.Get(), 1.6f);
            }
            D2D1_COLOR_F labelCol = active ? (isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220)) : fg;
            if (isDraggedSource) {
                labelCol = isDark_ ? Rgba(147, 197, 253, 0.45f) : Rgba(0, 102, 220, 0.42f);
            }
            brush_->SetColor(labelCol);
            rt->DrawTextW(wName.c_str(), static_cast<UINT32>(wName.size()), fontPill_.Get(), gPill, brush_.Get());
            if (isPinnedDock && !isDraggedSource) {
                brush_->SetColor(Rgba(0, 122, 255, 1.0f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gPill.right - 5.0f, gPill.top + 5.0f), 3.0f, 3.0f), brush_.Get());
            }
            hits_.push_back({HitKind::CustomGroupTab, gPill, static_cast<int>(gi)});
            groupPills.emplace_back(gPill, wName);
            gx += pillW + 8.0f;
        }

        // Luminous vertical insertion cursor bar + floating dragged group pill
        if (draggingGroup_ && !groupPills.empty() &&
            pressGroupIdx_ >= 0 && pressGroupIdx_ < static_cast<int>(groupPills.size())) {
            const int slot = std::clamp(dragGroupInsertSlot_, 0, static_cast<int>(groupPills.size()));
            float barX = 0.0f;
            if (slot == 0) {
                barX = groupPills[0].first.left - 4.0f;
            } else if (slot == static_cast<int>(groupPills.size())) {
                barX = groupPills.back().first.right + 4.0f;
            } else {
                barX = (groupPills[static_cast<size_t>(slot - 1)].first.right +
                        groupPills[static_cast<size_t>(slot)].first.left) * 0.5f;
            }
            const float barTop = gy - 3.0f;
            const float barBot = gy + 31.0f;
            brush_->SetColor(Rgba(0, 122, 255, 0.18f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barX - 4.5f, barTop, barX + 4.5f, barBot), 4.5f, 4.5f), brush_.Get());
            brush_->SetColor(Rgba(0, 122, 255, 1.0f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barX - 1.5f, barTop, barX + 1.5f, barBot), 1.5f, 1.5f), brush_.Get());
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(barX, barTop), 3.0f, 3.0f), brush_.Get());
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(barX, barBot), 3.0f, 3.0f), brush_.Get());

            const auto& src = groupPills[static_cast<size_t>(pressGroupIdx_)];
            const float pw = src.first.right - src.first.left;
            const float cx = std::clamp(dragGroupCursorX_, head.left + 126.0f + pw * 0.5f, maxGx - pw * 0.5f);
            const D2D1_RECT_F floatPill = D2D1::RectF(cx - pw * 0.5f, gy - 2.0f, cx + pw * 0.5f, gy + 26.0f);
            brush_->SetColor(Rgba(0, 0, 0, isDark_ ? 0.34f : 0.16f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(floatPill.left, floatPill.top + 3.0f, floatPill.right, floatPill.bottom + 4.0f), 14.0f, 14.0f),
                brush_.Get());
            brush_->SetColor(Rgba(0, 122, 255, 0.96f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(floatPill, 14.0f, 14.0f), brush_.Get());
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
            rt->DrawTextW(src.second.c_str(), static_cast<UINT32>(src.second.size()), fontPill_.Get(), floatPill, brush_.Get());
        }

        // Spacious 6-column Launchpad grid viewport
        const D2D1_RECT_F gridClip = D2D1::RectF(win.left + 20.0f, head.bottom + 14.0f, win.right - 20.0f, win.bottom - 38.0f);
        if (filtered_.empty()) {
            const wchar_t* emptyTxt = activeCustomGroup_.empty()
                ? L"收纳箱为空 · 点击右上角「管理 ▾」一键收纳桌面，或将图标拖入收纳箱"
                : L"此分组暂无内容 · 右键任意收纳项即可「移至」此分组";
            brush_->SetColor(muted);
            rt->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), fontHint_.Get(), gridClip, brush_.Get());
        } else {
            rt->PushAxisAlignedClip(gridClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const float gridW = kCols * kColW;
            const float startX = (gridClip.left + gridClip.right - gridW) * 0.5f;
            const float startY = gridClip.top + 6.0f - scrollY_;

            for (size_t i = 0; i < filtered_.size(); ++i) {
                const int col = static_cast<int>(i % kCols);
                const int row = static_cast<int>(i / kCols);
                const D2D1_RECT_F tile = D2D1::RectF(
                    startX + col * kColW + 5.0f, startY + row * kRowH,
                    startX + (col + 1) * kColW - 5.0f, startY + row * kRowH + 100.0f);
                if (tile.bottom < gridClip.top - 10.0f || tile.top > gridClip.bottom + 10.0f) continue;

                const bool hov = (hoverKind_ == HitKind::Tile && hoverIndex_ == static_cast<int>(i));
                const bool isDragged = (draggingTile_ && dropGroupIdx_ < 0 && dragCurIdx_ == static_cast<int>(i));
                if (isDragged) {
                    brush_->SetColor(Rgba(0, 122, 255, 0.10f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tile, 14.0f, 14.0f), brush_.Get());
                    brush_->SetColor(Rgba(0, 122, 255, 0.55f));
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(tile, 14.0f, 14.0f), brush_.Get(), 1.2f);
                    if (tile.top >= gridClip.top - 20.0f && tile.bottom <= gridClip.bottom + 20.0f) {
                        hits_.push_back({HitKind::Tile, tile, static_cast<int>(i)});
                    }
                    continue;
                }
                if (hov && !draggingTile_) {
                    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.085f) : Rgba(0, 122, 255, 0.085f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tile, 14.0f, 14.0f), brush_.Get());
                }

                const auto& e = filtered_[i];
                const float icSz = 54.0f;
                const float icX = (tile.left + tile.right - icSz) * 0.5f;
                const D2D1_RECT_F icRc = D2D1::RectF(icX, tile.top + 11.0f, icX + icSz, tile.top + 11.0f + icSz);
                const float alpha = isDragged ? 0.25f : 1.0f;
                if (ID2D1Bitmap* bmp = GetOrLoadIcon(e)) {
                    rt->DrawBitmap(bmp, icRc, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    D2D1_COLOR_F c0 = Rgba(14, 165, 233, alpha), c1 = Rgba(37, 99, 235, alpha);
                    if (e.category == OrganizeCategory::Folder) { c0 = Rgba(251, 191, 36, alpha); c1 = Rgba(234, 88, 12, alpha); }
                    else if (e.category == OrganizeCategory::Document) { c0 = Rgba(16, 185, 129, alpha); c1 = Rgba(5, 150, 105, alpha); }
                    FillGradRect(rt, icRc, 13.0f, c0, c1);
                    const wchar_t* glyph = (e.category == OrganizeCategory::Folder) ? L"夹" : (e.category == OrganizeCategory::Document ? L"文" : L"应");
                    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f * alpha));
                    rt->DrawTextW(glyph, 1, fontGlyph_.Get(), icRc, brush_.Get());
                }

                if (e.pinnedToDock && !isDragged) {
                    brush_->SetColor(Rgba(0, 122, 255, 1.0f));
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icRc.right - 2.0f, icRc.top + 2.0f), 4.6f, 4.6f), brush_.Get());
                    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
                    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(icRc.right - 2.0f, icRc.top + 2.0f), 4.6f, 4.6f), brush_.Get(), 1.3f);
                }

                brush_->SetColor(isDragged ? Rgba(148, 163, 184, 0.45f) : fg);
                rt->DrawTextW(e.displayName.c_str(), static_cast<UINT32>(e.displayName.size()), fontTile_.Get(),
                              D2D1::RectF(tile.left + 4.0f, icRc.bottom + 6.0f, tile.right - 4.0f, tile.bottom - 5.0f),
                              brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

                if (tile.top >= gridClip.top - 20.0f && tile.bottom <= gridClip.bottom + 20.0f) {
                    hits_.push_back({HitKind::Tile, tile, static_cast<int>(i)});
                }
            }
            rt->PopAxisAlignedClip();

            const float maxScr = MaxScrollDip();
            if (maxScr > 1.0f) {
                const float trackH = gridClip.bottom - gridClip.top - 8.0f;
                const float thumbH = (std::max)(36.0f, trackH * (kViewportH / (kViewportH + maxScr)));
                const float thumbY = gridClip.top + 4.0f + (trackH - thumbH) * (scrollY_ / maxScr);
                const D2D1_RECT_F thumbRc = D2D1::RectF(win.right - 12.0f, thumbY, win.right - 7.0f, thumbY + thumbH);
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.22f) : Rgba(15, 23, 42, 0.18f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(thumbRc, 2.5f, 2.5f), brush_.Get());
            }
        }

        const wchar_t* footHint = L"左键打开 · 拖拽可排序或移入分组 · 右键分组可「固定到 Dock 栏旁」· 拖出至 Dock 或桌面";
        brush_->SetColor(muted);
        rt->DrawTextW(footHint, static_cast<UINT32>(wcslen(footHint)), fontHint_.Get(),
                      D2D1::RectF(win.left + 20.0f, win.bottom - 30.0f, win.right - 20.0f, win.bottom - 8.0f), brush_.Get());

        rt->PopLayer();
    }

    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(255, 255, 255, 0.88f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(win.left + 0.8f, win.top + 0.8f, win.right - 0.8f, win.bottom - 0.8f), kWinRadius - 0.8f, kWinRadius - 0.8f), brush_.Get(), 1.0f);
    brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(win, kWinRadius, kWinRadius), brush_.Get(), 0.9f);

    surface_.EndDrawAndPresent(updateWindow);
}

} // namespace dg
