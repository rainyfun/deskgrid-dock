#include "ui/group_drawer_popup.h"

#include <algorithm>
#include <atomic>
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

inline D2D1_COLOR_F AccentBlue(float a = 1.0f) {
    return Rgba(0, 122, 255, a);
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
            D2D1::LinearGradientBrushProperties(
                D2D1::Point2F(rc.left, rc.top),
                D2D1::Point2F(rc.left, rc.bottom)),
            sc.Get(), &gb)) && gb) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), gb.Get());
    }
}

struct DrawerMenuEntry {
    UINT id = 0;
    std::wstring label;
    bool isSeparator = false;
    bool isDanger = false;
};

struct DrawerGlassMenuState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    std::vector<DrawerMenuEntry> items;
    std::vector<D2D1_RECT_F> itemRects;
    int hoveredIdx = -1;
    UINT selectedId = 0;
    bool done = false;
    ULONGLONG openedAt = 0;
    bool wasOutsideDown = false;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> font;

    static constexpr float kPad = 14.0f;
    static constexpr float kMenuW = 180.0f;
    static constexpr float kRowH = 30.0f;
    static constexpr float kSepH = 9.0f;
    static constexpr float kPadV = 6.0f;
    static constexpr UINT_PTR kTimerOutside = 841;

    float ContentHeight() const {
        float h = kPadV * 2.0f;
        for (const auto& it : items) h += it.isSeparator ? kSepH : kRowH;
        return h;
    }

    void Render() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt || !ctx) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        if (!font && ctx->DWriteFactory()) {
            ctx->DWriteFactory()->CreateTextFormat(
                L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.5f, L"zh-CN", &font);
            if (font) {
                font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        }
        rt = surface.BeginDraw();
        if (!rt) return;
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const float bodyH = ContentHeight();
        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 2.0f, kPad + kMenuW, kPad - 2.0f + bodyH);
        const float r = 13.0f;

        struct Sh { float ex; float ey; float oy; float a; };
        const Sh shs[] = {
            {8.0f, 7.0f, 5.0f, isDark ? 0.040f : 0.018f},
            {5.5f, 5.0f, 3.6f, isDark ? 0.050f : 0.022f},
            {3.2f, 2.8f, 2.2f, isDark ? 0.060f : 0.026f},
            {1.5f, 1.4f, 1.0f, isDark ? 0.065f : 0.028f},
        };
        for (const auto& s : shs) {
            brush->SetColor(D2D1::ColorF(0.01f, 0.03f, 0.08f, s.a));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                                              card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                                  r + s.ex * 0.35f, r + s.ey * 0.35f),
                brush.Get());
        }
        brush->SetColor(isDark ? Rgba(30, 36, 49, 0.94f) : Rgba(252, 253, 255, 0.94f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get());

        itemRects.assign(items.size(), D2D1::RectF(0, 0, 0, 0));
        float y = card.top + kPadV;
        const D2D1_COLOR_F fg = isDark ? Rgba(248, 250, 252, 0.95f) : Rgba(15, 23, 42, 0.95f);
        const D2D1_COLOR_F sepCol = isDark ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.08f);
        const D2D1_COLOR_F dangerCol = isDark ? Rgba(251, 113, 133, 0.98f) : Rgba(220, 38, 38, 0.96f);

        for (size_t i = 0; i < items.size(); ++i) {
            const auto& it = items[i];
            if (it.isSeparator) {
                const float sy = std::round(y + kSepH * 0.5f) + 0.5f;
                brush->SetColor(sepCol);
                rt->DrawLine(D2D1::Point2F(card.left + 12.0f, sy), D2D1::Point2F(card.right - 12.0f, sy), brush.Get(), 1.0f);
                y += kSepH;
                continue;
            }
            const D2D1_RECT_F rc = D2D1::RectF(card.left + 6.0f, y, card.right - 6.0f, y + kRowH);
            itemRects[i] = rc;
            const bool hov = (static_cast<int>(i) == hoveredIdx);
            if (hov) {
                brush->SetColor(it.isDanger
                    ? (isDark ? Rgba(244, 63, 94, 0.24f) : Rgba(239, 68, 68, 0.12f))
                    : AccentBlue(isDark ? 0.26f : 0.13f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 8.0f, 8.0f), brush.Get());
            }
            brush->SetColor(it.isDanger ? dangerCol : (hov ? (isDark ? Rgba(147, 197, 253) : AccentBlue()) : fg));
            if (font) {
                rt->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()), font.Get(),
                              D2D1::RectF(rc.left + 11.0f, rc.top, rc.right - 10.0f, rc.bottom),
                              brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            y += kRowH;
        }
        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.92f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.8f, card.top + 0.8f, card.right - 0.8f, card.bottom - 0.8f), r - 0.8f, r - 0.8f), brush.Get(), 1.0f);
        brush->SetColor(isDark ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get(), 0.9f);
        surface.EndDrawAndPresent(true);
    }
};

LRESULT CALLBACK DrawerGlassMenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = (msg == WM_NCCREATE)
        ? static_cast<DrawerGlassMenuState*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams)
        : reinterpret_cast<DrawerGlassMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_TIMER:
            if (wParam == DrawerGlassMenuState::kTimerOutside) {
                const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                                  (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                if (down && !st->wasOutsideDown && (GetTickCount64() - st->openedAt > 120)) {
                    POINT cur{};
                    GetCursorPos(&cur);
                    RECT rc{};
                    GetWindowRect(hwnd, &rc);
                    if (!PtInRect(&rc, cur)) { st->done = true; return 0; }
                }
                st->wasOutsideDown = down;
            }
            break;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            break;
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int hov = -1;
            for (size_t i = 0; i < st->items.size(); ++i) {
                if (!st->items[i].isSeparator && PtInRectF(st->itemRects[i], dx, dy)) {
                    hov = static_cast<int>(i);
                    break;
                }
            }
            if (hov != st->hoveredIdx) { st->hoveredIdx = hov; st->Render(); }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (size_t i = 0; i < st->items.size(); ++i) {
                if (!st->items[i].isSeparator && PtInRectF(st->itemRects[i], dx, dy)) {
                    st->selectedId = st->items[i].id;
                    break;
                }
            }
            st->done = true;
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && (GetTickCount64() - st->openedAt > 100)) {
                st->done = true;
                return 0;
            }
            break;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

UINT RunDrawerGlassMenu(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    POINT screenPt,
    std::vector<DrawerMenuEntry> items) {
    DrawerGlassMenuState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.items = std::move(items);
    st.openedAt = GetTickCount64();

    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    const int pxW = static_cast<int>(std::ceil((DrawerGlassMenuState::kMenuW + DrawerGlassMenuState::kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((st.ContentHeight() + DrawerGlassMenuState::kPad * 2.0f) * scale));

    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    int x = screenPt.x - static_cast<int>(std::round(DrawerGlassMenuState::kPad * scale));
    int y = screenPt.y - static_cast<int>(std::round(DrawerGlassMenuState::kPad * scale));
    if (x + pxW > mi.rcWork.right) x = mi.rcWork.right - pxW;
    if (y + pxH > mi.rcWork.bottom) y = screenPt.y - pxH + static_cast<int>(std::round(DrawerGlassMenuState::kPad * scale));
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_DrawerGlassMenu",
            L"DrawerGlassMenu",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &DrawerGlassMenuWndProc,
            &st))) {
        return 0;
    }
    st.surface.SetDpi(dpi > 0.0f ? dpi : 96.0f);
    st.Render();
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetTimer(st.surface.Handle(), DrawerGlassMenuState::kTimerOutside, 20, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(st.surface.Handle(), DrawerGlassMenuState::kTimerOutside);
    const UINT sel = st.selectedId;
    st.brush.Reset();
    st.font.Reset();
    st.surface.Destroy();
    return sel;
}

} // namespace

GroupDrawerPopup::GroupDrawerPopup(D2DContext& ctx)
    : ctx_(ctx) {}

GroupDrawerPopup::~GroupDrawerPopup() {
    Destroy();
}

LRESULT CALLBACK GroupDrawerPopup::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = (msg == WM_NCCREATE)
        ? static_cast<GroupDrawerPopup*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams)
        : reinterpret_cast<GroupDrawerPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void GroupDrawerPopup::LoadGroupEntries() {
    entries_.clear();
    scrollY_ = 0.0f;
    for (const auto& e : DesktopOrganizer::Instance().Entries()) {
        if (e.category == OrganizeCategory::App && e.customGroup == activeGroup_) {
            entries_.push_back(e);
        }
    }
}

void GroupDrawerPopup::ComputeWindowBounds(float* outBodyH) {
    float contentH = 0.0f;
    if (entries_.empty()) {
        contentH = 116.0f;
    } else {
        const int rows = (static_cast<int>(entries_.size()) + kColumns - 1) / kColumns;
        contentH = static_cast<float>(rows) * kCellH + 18.0f;
    }
    const float bodyH = std::clamp(contentH, 112.0f, kMaxBodyH);
    maxScrollY_ = (std::max)(0.0f, contentH - bodyH);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);
    if (outBodyH) *outBodyH = bodyH;
}

void GroupDrawerPopup::PositionWindow(POINT anchorPx, float scale) {
    float bodyH = 180.0f;
    ComputeWindowBounds(&bodyH);
    const float popH = kHeaderH + bodyH + kFooterH;
    const int pxW = static_cast<int>(std::ceil((kPopW + kShadowPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((popH + kShadowPad * 2.0f) * scale));

    HMONITOR mon = MonitorFromPoint(anchorPx, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const int gapAboveDock = static_cast<int>(std::round(10.0f * scale));
    int x = anchorPx.x - pxW / 2;
    int y = anchorPx.y - gapAboveDock - pxH + static_cast<int>(std::round(kShadowPad * scale));
    const int minX = mi.rcWork.left;
    const int maxX = (std::max)(minX, static_cast<int>(mi.rcWork.right) - pxW);
    const int minY = mi.rcWork.top;
    const int maxY = (std::max)(minY, static_cast<int>(mi.rcWork.bottom) - pxH);
    x = std::clamp(x, minX, maxX);
    y = std::clamp(y, minY, maxY);
    surface_.SetBounds(x, y, pxW, pxH);
}

void GroupDrawerPopup::ToggleOrShowGroup(
    HINSTANCE hInstance,
    HWND dockHwnd,
    POINT anchorBottomCenterPx,
    bool isDark,
    const std::string& groupName,
    GroupDrawerCallbacks callbacks) {
    if (visible_ && activeGroup_ == groupName) {
        Hide();
        return;
    }
    const bool switchingInPlace = visible_ && activeGroup_ != groupName;
    if (switchingInPlace) {
        if (dragGhost_) dragGhost_->Hide();
        if (GetCapture() == surface_.Handle()) ReleaseCapture();
        hoverId_.clear();
        hoverIndex_ = -1;
        pressIdx_ = -1;
        dragCurIdx_ = -1;
        dragging_ = false;
    }
    hInstance_ = hInstance;
    dockHwnd_ = dockHwnd;
    isDark_ = isDark;
    previewMode_ = false;
    activeGroup_ = groupName;
    callbacks_ = std::move(callbacks);
    lastAnchorPx_ = anchorBottomCenterPx;
    LoadGroupEntries();

    HMONITOR mon = MonitorFromPoint(anchorBottomCenterPx, MONITOR_DEFAULTTOPRIMARY);
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_GroupDrawer",
                L"DeskGrid 应用分组",
                anchorBottomCenterPx.x, anchorBottomCenterPx.y, 440, 320,
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                &GroupDrawerPopup::WndProc,
                this))) {
            return;
        }
        created_ = true;
    }

    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    PositionWindow(anchorBottomCenterPx, scale);
    Render(true);
    if (!switchingInPlace) {
        surface_.Show(SW_SHOW);
    }
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(surface_.Handle());
    SetFocus(surface_.Handle());
    visible_ = true;
}

void GroupDrawerPopup::RefreshIfVisible() {
    if (!created_ || !visible_ || previewMode_) return;
    if (!DesktopOrganizer::Instance().IsGroupPinnedToDock(activeGroup_)) {
        Hide();
        return;
    }
    LoadGroupEntries();
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    PositionWindow(lastAnchorPx_, scale);
    Render(true);
}

void GroupDrawerPopup::Hide() {
    if (!created_ || !visible_) return;
    if (dragGhost_) dragGhost_->Hide();
    if (GetCapture() == surface_.Handle()) ReleaseCapture();
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
    hoverId_.clear();
    hoverIndex_ = -1;
    pressIdx_ = -1;
    dragCurIdx_ = -1;
    dragging_ = false;
    iconCache_.clear();
    entries_.clear();
    ReleaseResources();
    surface_.ReleaseTransientBuffers();
}

void GroupDrawerPopup::Destroy() {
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

void GroupDrawerPopup::UpdateTheme(bool isDark) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (created_ && visible_) Render(true);
}

bool GroupDrawerPopup::RenderPreview(HINSTANCE hInstance, bool isDark, const std::wstring& pngPath) {
    hInstance_ = hInstance;
    isDark_ = isDark;
    previewMode_ = true;
    activeGroup_ = "开发工具";
    entries_ = {
        {"g1", L"VS Code",        L"", L"", OrganizeCategory::App, false, 0, 0, false, "开发工具"},
        {"g2", L"Android Studio", L"", L"", OrganizeCategory::App, false, 0, 0, false, "开发工具"},
        {"g3", L"GitHub",         L"", L"", OrganizeCategory::App, false, 0, 0, false, "开发工具"},
        {"g4", L"Termius",        L"", L"", OrganizeCategory::App, false, 0, 0, false, "开发工具"},
        {"g5", L"Antigravity",    L"", L"", OrganizeCategory::App, false, 0, 0, false, "开发工具"},
        {"g6", L"Clash Verge",    L"", L"", OrganizeCategory::App, false, 0, 0, false, "开发工具"},
    };
    float bodyH = 180.0f;
    ComputeWindowBounds(&bodyH);
    const int pxW = static_cast<int>(kPopW + kShadowPad * 2.0f);
    const int pxH = static_cast<int>(kHeaderH + bodyH + kFooterH + kShadowPad * 2.0f);
    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_GroupDrawerPreview",
                L"GroupDrawerPreview",
                -32000, -32000, pxW, pxH,
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                &GroupDrawerPopup::WndProc,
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

void GroupDrawerPopup::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!rt || !dw) return;
    if (!brush_) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);
    auto mk = [&](ComPtr<IDWriteTextFormat>& out, const wchar_t* face, float sz,
                  DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha, bool wrap = false, bool ellipsis = false) {
        if (out) return;
        dw->CreateTextFormat(face, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
        if (out) {
            out->SetTextAlignment(ha);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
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
    mk(fontTitle_, L"Segoe UI", 13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);
    mk(fontBadge_, L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontLabel_, L"Segoe UI", 11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, false, true);
    mk(fontFooter_, L"Segoe UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);
    mk(fontFooterBtn_, L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, false, false);
    mk(fontEmpty_, L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true, false);
    mk(fontGlyph_, L"Segoe UI", 18.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void GroupDrawerPopup::ReleaseResources() {
    brush_.Reset();
    fontTitle_.Reset();
    fontBadge_.Reset();
    fontLabel_.Reset();
    fontFooter_.Reset();
    fontFooterBtn_.Reset();
    fontEmpty_.Reset();
    fontGlyph_.Reset();
}

ID2D1Bitmap* GroupDrawerPopup::GetOrLoadIcon(const OrganizedEntry& e) {
    if (e.archivedPath.empty()) return nullptr;
    auto it = iconCache_.find(e.id);
    if (it != iconCache_.end()) return it->second.Get();
    const IconPixels px = IconLoader::LoadFromPath(e.archivedPath, 96);
    if (!px.IsValid() || !surface_.RenderTarget()) return nullptr;
    ComPtr<ID2D1Bitmap> bmp;
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (SUCCEEDED(surface_.RenderTarget()->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(px.width), static_cast<UINT32>(px.height)),
            px.bgra.data(), static_cast<UINT32>(px.width * 4), props, &bmp)) && bmp) {
        ID2D1Bitmap* raw = bmp.Get();
        iconCache_[e.id] = std::move(bmp);
        return raw;
    }
    return nullptr;
}

void GroupDrawerPopup::ShowItemContextMenu(size_t idx, POINT screenPt) {
    if (idx >= entries_.size() || !surface_.Handle()) return;
    const OrganizedEntry item = entries_[idx];
    constexpr UINT kCmdOpen = 1;
    constexpr UINT kCmdPin = 2;
    constexpr UINT kCmdUngroup = 3;
    constexpr UINT kCmdRestore = 4;

    std::vector<DrawerMenuEntry> items;
    items.push_back({kCmdOpen, L"打开", false, false});
    if (!item.pinnedToDock) items.push_back({kCmdPin, L"固定到 Dock 栏", false, false});
    items.push_back({0, L"", true, false});
    items.push_back({kCmdUngroup, L"移出此分组", false, false});
    items.push_back({kCmdRestore, L"还原到桌面", false, true});

    menuOpen_ = true;
    const UINT cmd = RunDrawerGlassMenu(ctx_, hInstance_, isDark_, surface_.Dpi(), screenPt, std::move(items));
    menuOpen_ = false;
    if (visible_ && surface_.Handle()) SetForegroundWindow(surface_.Handle());

    if (cmd == kCmdOpen) {
        if (callbacks_.onLaunchEntry) callbacks_.onLaunchEntry(item);
        Hide();
    } else if (cmd == kCmdPin) {
        if (callbacks_.onPinToDock) callbacks_.onPinToDock(item);
        LoadGroupEntries();
        Render(true);
    } else if (cmd == kCmdUngroup) {
        DesktopOrganizer::Instance().SetEntryCustomGroup(item.id, "");
        if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
        LoadGroupEntries();
        PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
        Render(true);
    } else if (cmd == kCmdRestore) {
        if (callbacks_.onRestoreSingle) callbacks_.onRestoreSingle(item.id);
        if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
        LoadGroupEntries();
        PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
        Render(true);
    }
}

LRESULT GroupDrawerPopup::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && visible_ && !previewMode_ && !menuOpen_ && !dragging_) {
                HWND nextHwnd = reinterpret_cast<HWND>(lParam);
                POINT cur{};
                GetCursorPos(&cur);
                const bool clickOnDock = (dockHwnd_ != nullptr) &&
                    (nextHwnd == dockHwnd_ || WindowFromPoint(cur) == dockHwnd_);
                if (clickOnDock) {
                    return 0;
                }
                Hide();
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { Hide(); return 0; }
            break;
        case WM_MOUSEWHEEL: {
            if (maxScrollY_ > 0.0f) {
                const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                scrollY_ = std::clamp(scrollY_ - (delta / 120.0f) * 44.0f, 0.0f, maxScrollY_);
                Render(true);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (pressIdx_ >= 0 && dragCurIdx_ >= 0 && static_cast<size_t>(dragCurIdx_) < entries_.size()) {
                POINT cur{};
                GetCursorPos(&cur);
                if (!dragging_ && (std::abs(cur.x - pressScreenPt_.x) > 7 || std::abs(cur.y - pressScreenPt_.y) > 7)) {
                    dragging_ = true;
                    if (!dragGhost_) dragGhost_ = std::make_unique<DragGhostWindow>(ctx_);
                    const IconPixels px = IconLoader::LoadFromPath(entries_[static_cast<size_t>(dragCurIdx_)].archivedPath, 96);
                    dragGhost_->Show(hInstance_, px, L"拖拽排序", cur, isDark_);
                    Render(true);
                }
                if (dragging_) {
                    if (dragGhost_) dragGhost_->MoveTo(cur);
                    const float gridLeft = kShadowPad + 12.0f;
                    const float gridTop = kShadowPad - 2.0f + kHeaderH + 9.0f;
                    const float cellW = (kPopW - 24.0f) / static_cast<float>(kColumns);
                    const int col = std::clamp(static_cast<int>((dx - gridLeft) / cellW), 0, kColumns - 1);
                    const int row = (std::max)(0, static_cast<int>((dy - gridTop + scrollY_) / kCellH));
                    const int targetIdx = std::clamp(row * kColumns + col, 0, static_cast<int>(entries_.size()) - 1);
                    if (targetIdx != dragCurIdx_) {
                        OrganizedEntry moved = std::move(entries_[static_cast<size_t>(dragCurIdx_)]);
                        entries_.erase(entries_.begin() + dragCurIdx_);
                        entries_.insert(entries_.begin() + targetIdx, std::move(moved));
                        dragCurIdx_ = targetIdx;
                        Render(true);
                    }
                }
                return 0;
            }
            std::string hid;
            int hi = -1;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (PtInRectF(it->rect, dx, dy)) { hid = it->id; hi = it->index; break; }
            }
            if (hid != hoverId_ || hi != hoverIndex_) {
                hoverId_ = hid;
                hoverIndex_ = hi;
                Render(true);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (it->id == "item" && PtInRectF(it->rect, dx, dy) &&
                    it->index >= 0 && static_cast<size_t>(it->index) < entries_.size()) {
                    pressIdx_ = it->index;
                    dragCurIdx_ = it->index;
                    dragging_ = false;
                    GetCursorPos(&pressScreenPt_);
                    SetCapture(hwnd);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const bool wasDragging = dragging_;
            const int origIdx = pressIdx_;
            const int finalIdx = dragCurIdx_;
            pressIdx_ = -1;
            dragCurIdx_ = -1;
            dragging_ = false;
            if (dragGhost_) dragGhost_->Hide();
            if (GetCapture() == hwnd) ReleaseCapture();

            if (origIdx >= 0 && static_cast<size_t>(finalIdx) < entries_.size()) {
                if (wasDragging) {
                    if (finalIdx != origIdx) {
                        std::vector<std::string> ids;
                        ids.reserve(entries_.size());
                        for (const auto& e : entries_) ids.push_back(e.id);
                        DesktopOrganizer::Instance().ReorderEntriesByIds(ids);
                        if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
                    }
                    Render(true);
                    return 0;
                }
                const OrganizedEntry item = entries_[static_cast<size_t>(origIdx)];
                if (callbacks_.onLaunchEntry) callbacks_.onLaunchEntry(item);
                Hide();
                return 0;
            }
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (it->id == "open_org" && PtInRectF(it->rect, dx, dy)) {
                    const std::string g = activeGroup_;
                    Hide();
                    if (callbacks_.onOpenOrganizer) callbacks_.onOpenOrganizer(g);
                    return 0;
                }
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (it->id == "item" && PtInRectF(it->rect, dx, dy) &&
                    it->index >= 0 && static_cast<size_t>(it->index) < entries_.size()) {
                    POINT sp{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                    ClientToScreen(hwnd, &sp);
                    ShowItemContextMenu(static_cast<size_t>(it->index), sp);
                    return 0;
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (dragGhost_) dragGhost_->Hide();
            pressIdx_ = -1;
            dragCurIdx_ = -1;
            dragging_ = false;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void GroupDrawerPopup::Render(bool updateWindow) {
    if (!surface_.RenderTarget()) return;
    EnsureResources();
    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return;

    hits_.clear();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    float bodyH = 180.0f;
    ComputeWindowBounds(&bodyH);
    const float popH = kHeaderH + bodyH + kFooterH;
    const D2D1_RECT_F card = D2D1::RectF(kShadowPad, kShadowPad - 2.0f, kShadowPad + kPopW, kShadowPad - 2.0f + popH);

    // Silky ambient shadow
    struct Sh { float ex; float ey; float oy; float a; };
    const Sh shs[] = {
        {10.0f, 9.0f, 6.5f, isDark_ ? 0.030f : 0.015f},
        { 7.5f, 6.5f, 5.0f, isDark_ ? 0.036f : 0.018f},
        { 5.2f, 4.5f, 3.6f, isDark_ ? 0.044f : 0.022f},
        { 3.4f, 3.0f, 2.4f, isDark_ ? 0.052f : 0.025f},
        { 1.8f, 1.6f, 1.2f, isDark_ ? 0.056f : 0.026f},
    };
    for (const auto& s : shs) {
        brush_->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                                          card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                              kRadius + s.ex * 0.4f, kRadius + s.ey * 0.4f),
            brush_.Get());
    }

    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.90f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F sep = isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.07f);

    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(card, kRadius, kRadius), &geo))) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);

        brush_->SetColor(isDark_ ? Rgba(26, 32, 46, kBgOpacity) : Rgba(250, 252, 255, kBgOpacity));
        rt->FillRectangle(card, brush_.Get());

        // Header
        const D2D1_RECT_F hdr = D2D1::RectF(card.left, card.top, card.right, card.top + kHeaderH);
        const std::wstring wTitle = AppLauncher::Utf8ToWide(activeGroup_);
        brush_->SetColor(fg);
        rt->DrawTextW(wTitle.c_str(), static_cast<UINT32>(wTitle.size()), fontTitle_.Get(),
                      D2D1::RectF(hdr.left + 16.0f, hdr.top, hdr.right - 76.0f, hdr.bottom),
                      brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        wchar_t cntBuf[32]{};
        swprintf_s(cntBuf, L"%zu 项", entries_.size());
        const D2D1_RECT_F badgeRc = D2D1::RectF(hdr.right - 64.0f, hdr.top + 13.0f, hdr.right - 16.0f, hdr.top + 33.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(15, 23, 42, 0.06f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 10.0f, 10.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(cntBuf, static_cast<UINT32>(wcslen(cntBuf)), fontBadge_.Get(), badgeRc, brush_.Get());

        brush_->SetColor(sep);
        rt->DrawLine(D2D1::Point2F(card.left, hdr.bottom - 0.5f), D2D1::Point2F(card.right, hdr.bottom - 0.5f), brush_.Get(), 1.0f);

        // Body
        const D2D1_RECT_F body = D2D1::RectF(card.left, hdr.bottom, card.right, hdr.bottom + bodyH);
        rt->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (entries_.empty()) {
            brush_->SetColor(muted);
            const wchar_t* emptyTxt = L"该分组暂无应用\n打开收纳箱即可将应用移入此分组";
            rt->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), fontEmpty_.Get(),
                          D2D1::RectF(body.left + 20.0f, body.top, body.right - 20.0f, body.bottom), brush_.Get());
        } else {
            const float padX = 12.0f;
            const float gapX = 6.0f;
            const float cellW = (kPopW - padX * 2.0f - gapX * (kColumns - 1)) / static_cast<float>(kColumns);
            const D2D1_COLOR_F pal[6][2] = {
                {Rgba(56, 189, 248), Rgba(2, 132, 199)},
                {Rgba(74, 222, 128), Rgba(22, 163, 74)},
                {Rgba(71, 85, 105),  Rgba(30, 41, 59)},
                {Rgba(45, 212, 191), Rgba(15, 118, 110)},
                {Rgba(129, 140, 248), Rgba(79, 70, 229)},
                {Rgba(96, 165, 250), Rgba(37, 99, 235)},
            };
            for (size_t i = 0; i < entries_.size(); ++i) {
                const int col = static_cast<int>(i) % kColumns;
                const int rIdx = static_cast<int>(i) / kColumns;
                const float x0 = body.left + padX + static_cast<float>(col) * (cellW + gapX);
                const float y0 = body.top + 9.0f + static_cast<float>(rIdx) * kCellH - scrollY_;
                const D2D1_RECT_F cell = D2D1::RectF(x0, y0, x0 + cellW, y0 + kCellH - 4.0f);
                if (cell.bottom < body.top || cell.top > body.bottom) continue;

                const bool isDragSlot = (dragging_ && dragCurIdx_ == static_cast<int>(i));
                if (isDragSlot) {
                    brush_->SetColor(AccentBlue(0.10f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(cell, 13.0f, 13.0f), brush_.Get());
                    brush_->SetColor(AccentBlue(0.55f));
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(cell, 13.0f, 13.0f), brush_.Get(), 1.2f);
                    continue;
                }

                const bool hov = (hoverId_ == "item" && hoverIndex_ == static_cast<int>(i));
                if (hov) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.24f : 0.12f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(cell, 13.0f, 13.0f), brush_.Get());
                }

                const float icSz = 44.0f;
                const float icL = (cell.left + cell.right - icSz) * 0.5f;
                const D2D1_RECT_F icRc = D2D1::RectF(icL, cell.top + 8.0f, icL + icSz, cell.top + 8.0f + icSz);
                if (ID2D1Bitmap* bmp = GetOrLoadIcon(entries_[i])) {
                    rt->DrawBitmap(bmp, icRc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    const size_t pi = i % 6;
                    FillGradRect(rt, icRc, 11.0f, pal[pi][0], pal[pi][1]);
                    const std::wstring ch = entries_[i].displayName.empty() ? L"A" : entries_[i].displayName.substr(0, 1);
                    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
                    rt->DrawTextW(ch.c_str(), 1, fontGlyph_.Get(), icRc, brush_.Get());
                }

                brush_->SetColor(fg);
                rt->DrawTextW(entries_[i].displayName.c_str(), static_cast<UINT32>(entries_[i].displayName.size()), fontLabel_.Get(),
                              D2D1::RectF(cell.left + 2.0f, icRc.bottom + 4.0f, cell.right - 2.0f, cell.bottom - 3.0f),
                              brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                hits_.push_back({"item", cell, static_cast<int>(i)});
            }
        }
        rt->PopAxisAlignedClip();

        // Scrollbar
        if (maxScrollY_ > 0.5f) {
            const float trackTop = body.top + 6.0f;
            const float trackH = (body.bottom - 6.0f) - trackTop;
            const float thumbH = (std::max)(24.0f, trackH * (bodyH / (bodyH + maxScrollY_)));
            const float thumbY = trackTop + (trackH - thumbH) * (scrollY_ / maxScrollY_);
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.22f) : Rgba(15, 23, 42, 0.18f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.right - 6.5f, thumbY, card.right - 3.0f, thumbY + thumbH), 2.0f, 2.0f), brush_.Get());
        }

        // Footer
        const D2D1_RECT_F ftr = D2D1::RectF(card.left, body.bottom, card.right, card.bottom);
        brush_->SetColor(sep);
        rt->DrawLine(D2D1::Point2F(card.left, ftr.top + 0.5f), D2D1::Point2F(card.right, ftr.top + 0.5f), brush_.Get(), 1.0f);
        brush_->SetColor(muted);
        const wchar_t* fLeft = L"已固定到 Dock 旁 · 可拖拽排序";
        rt->DrawTextW(fLeft, static_cast<UINT32>(wcslen(fLeft)), fontFooter_.Get(),
                      D2D1::RectF(ftr.left + 16.0f, ftr.top, ftr.right - 116.0f, ftr.bottom),
                      brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const D2D1_RECT_F openBtn = D2D1::RectF(ftr.right - 112.0f, ftr.top + 6.0f, ftr.right - 14.0f, ftr.bottom - 6.0f);
        if (hoverId_ == "open_org") {
            brush_->SetColor(AccentBlue(0.12f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(openBtn, 7.0f, 7.0f), brush_.Get());
        }
        brush_->SetColor(AccentBlue());
        const wchar_t* openLbl = L"打开收纳箱 ↗";
        rt->DrawTextW(openLbl, static_cast<UINT32>(wcslen(openLbl)), fontFooterBtn_.Get(),
                      D2D1::RectF(openBtn.left + 4.0f, openBtn.top, openBtn.right - 4.0f, openBtn.bottom), brush_.Get());
        hits_.push_back({"open_org", openBtn, -1});

        rt->PopLayer();
    }

    // Specular & hairline borders
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.90f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.8f, card.top + 0.8f, card.right - 0.8f, card.bottom - 0.8f), kRadius - 0.8f, kRadius - 0.8f), brush_.Get(), 1.0f);
    brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(card, kRadius, kRadius), brush_.Get(), 0.9f);

    surface_.EndDrawAndPresent(updateWindow);
}

} // namespace dg
