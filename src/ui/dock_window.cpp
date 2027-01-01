#include "ui/dock_window.h"
#include "sys/notification_center.h"
#include <cwctype>

#include <d2d1helper.h>
#include <dwmapi.h>
#include <imm.h>
#include <ole2.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>

#include "app/logger.h"
#include "app/resource.h"
#include "sys/taskbar_shield.h"
#include "ui/glass_confirm_dialog.h"

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

constexpr float kShelfRadius = 22.0f;
constexpr float kShelfPadV = 8.0f;
constexpr float kDotReserve = 6.0f;
constexpr float kShadowBottom = 22.0f;
constexpr float kShadowSide = 28.0f;
constexpr float kTooltipReserve = 58.0f;
constexpr double kMinWindowWidthDip = 420.0;

std::wstring ResolveFolderTargetPath(const std::wstring& rawPath) {
    if (rawPath.empty()) return {};
    const std::wstring p = IconLoader::ResolveExistingOrFallbackPath(rawPath);
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return p;
    }
    if (p.size() >= 4 && _wcsicmp(p.c_str() + p.size() - 4, L".lnk") == 0) {
        const std::wstring target = IconLoader::ResolveShortcutTarget(p);
        if (!target.empty()) {
            const DWORD tAttrs = GetFileAttributesW(target.c_str());
            if (tAttrs != INVALID_FILE_ATTRIBUTES && (tAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                return target;
            }
        }
    }
    return {};
}

bool ReadSystemPrefersDark() {
    DWORD value = 1; // default light
    DWORD size = sizeof(value);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &size) == ERROR_SUCCESS) {
        return value == 0;
    }
    return false;
}

D2D1_COLOR_F ColorFromRgba(uint8_t r, uint8_t g, uint8_t b, float a) {
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        a);
}

D2D1_COLOR_F HashAccentColor(const std::wstring& s) {
    uint32_t h = 2166136261u;
    for (wchar_t ch : s) {
        h ^= static_cast<uint32_t>(ch);
        h *= 16777619u;
    }
    static const D2D1_COLOR_F kPalette[] = {
        ColorFromRgba(59, 130, 246, 1.0f),
        ColorFromRgba(16, 185, 129, 1.0f),
        ColorFromRgba(99, 102, 241, 1.0f),
        ColorFromRgba(244, 63, 94, 1.0f),
        ColorFromRgba(245, 158, 11, 1.0f),
        ColorFromRgba(14, 165, 233, 1.0f),
        ColorFromRgba(168, 85, 247, 1.0f),
    };
    return kPalette[h % std::size(kPalette)];
}

// ---------------------------------------------------------------------------
// Pure Direct2D Liquid Glass Trash Confirmation Modal
// ---------------------------------------------------------------------------

struct TrashConfirmModalState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    bool isEmpty = false;
    bool accepted = false;
    bool done = false;
    std::string hoveredBtn;

    D2D1_RECT_F cancelRect{};
    D2D1_RECT_F confirmRect{};

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontBody;
    ComPtr<IDWriteTextFormat> fontBtn;

    static constexpr float kWinW = 360.0f;
    static constexpr float kWinH = 236.0f;
    static constexpr float kPad = 18.0f;

    void EnsureResources() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        if (!rt || !dw) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        auto makeFmt = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_WORD_WRAPPING wrap) {
            if (out) return;
            dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(wrap);
            }
        };
        makeFmt(fontTitle, 15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_WORD_WRAPPING_NO_WRAP);
        makeFmt(fontBody, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_WORD_WRAPPING_WRAP);
        makeFmt(fontBtn, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    void Render(bool updateWindow = true) {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt) return;
        EnsureResources();
        rt = surface.BeginDraw();
        if (!rt) return;

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 4.0f, kWinW - kPad, kWinH - kPad - 4.0f);
        const float radius = 20.0f;

        // 8-layer silky macOS floating shadow
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh layers[] = {
            {14.0f, 14.0f, 10.0f, isDark ? 0.07f : 0.020f},
            {11.0f, 11.0f,  8.0f, isDark ? 0.08f : 0.024f},
            { 9.0f,  9.0f,  7.0f, isDark ? 0.09f : 0.028f},
            { 7.0f,  7.0f,  5.0f, isDark ? 0.10f : 0.032f},
            { 5.0f,  5.0f,  4.0f, isDark ? 0.11f : 0.034f},
            { 3.0f,  3.0f,  2.0f, isDark ? 0.11f : 0.034f},
            { 1.5f,  1.5f,  1.5f, isDark ? 0.12f : 0.030f},
            { 0.5f,  0.5f,  0.5f, isDark ? 0.10f : 0.024f},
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
            {0.0f, isDark ? ColorFromRgba(46, 50, 62, 0.95f) : ColorFromRgba(252, 253, 255, 0.97f)},
            {1.0f, isDark ? ColorFromRgba(28, 31, 41, 0.94f) : ColorFromRgba(238, 243, 251, 0.95f)},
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
        brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.18f) : ColorFromRgba(255, 255, 255, 0.96f));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f),
                              radius - 1.0f, radius - 1.0f),
            brush.Get(), 1.0f);
        brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.14f) : ColorFromRgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, radius, radius), brush.Get(), 0.9f);

        const D2D1_COLOR_F fg = isDark ? ColorFromRgba(248, 250, 252, 0.96f) : ColorFromRgba(17, 24, 39, 0.96f);
        const D2D1_COLOR_F muted = isDark ? ColorFromRgba(241, 245, 249, 0.66f) : ColorFromRgba(15, 23, 42, 0.60f);
        const D2D1_COLOR_F appleRed = ColorFromRgba(255, 59, 48, 1.0f);
        const D2D1_COLOR_F appleBlue = ColorFromRgba(0, 122, 255, 1.0f);

        // Top circular badge with crisp vector icon
        const float cx = (card.left + card.right) * 0.5f;
        const float badgeY = card.top + 38.0f;
        brush->SetColor(isEmpty ? appleBlue : appleRed);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, badgeY), 22.0f, 22.0f), brush.Get());

        brush->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        if (isEmpty) {
            // Crisp checkmark glyph
            rt->DrawLine(D2D1::Point2F(cx - 7.5f, badgeY + 0.5f), D2D1::Point2F(cx - 2.0f, badgeY + 6.0f), brush.Get(), 2.6f);
            rt->DrawLine(D2D1::Point2F(cx - 2.0f, badgeY + 6.0f), D2D1::Point2F(cx + 8.5f, badgeY - 5.5f), brush.Get(), 2.6f);
        } else {
            // Clean vector trash-bin icon
            rt->DrawLine(D2D1::Point2F(cx - 8.5f, badgeY - 5.5f), D2D1::Point2F(cx + 8.5f, badgeY - 5.5f), brush.Get(), 1.9f);
            rt->DrawLine(D2D1::Point2F(cx - 3.5f, badgeY - 8.5f), D2D1::Point2F(cx + 3.5f, badgeY - 8.5f), brush.Get(), 1.9f);
            rt->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx - 6.5f, badgeY - 3.5f, cx + 6.5f, badgeY + 9.5f), 2.2f, 2.2f),
                brush.Get(), 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - 2.5f, badgeY - 0.5f), D2D1::Point2F(cx - 2.5f, badgeY + 6.0f), brush.Get(), 1.5f);
            rt->DrawLine(D2D1::Point2F(cx + 2.5f, badgeY - 0.5f), D2D1::Point2F(cx + 2.5f, badgeY + 6.0f), brush.Get(), 1.5f);
        }

        // Title & description
        const wchar_t* title = isEmpty ? L"回收站已为空" : L"清空回收站";
        const wchar_t* desc = isEmpty
            ? L"当前回收站中没有需要清理的项目。"
            : L"确定要永久清空回收站中的所有项目吗？\n此操作无法撤销。";

        brush->SetColor(fg);
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fontTitle.Get(),
                      D2D1::RectF(card.left + 16.0f, card.top + 68.0f, card.right - 16.0f, card.top + 96.0f),
                      brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        brush->SetColor(muted);
        rt->DrawTextW(desc, static_cast<UINT32>(wcslen(desc)), fontBody.Get(),
                      D2D1::RectF(card.left + 22.0f, card.top + 96.0f, card.right - 22.0f, card.top + 142.0f),
                      brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        // Capsule buttons
        const float btnY = card.bottom - 52.0f;
        const float btnH = 34.0f;
        if (isEmpty) {
            cancelRect = D2D1::RectF(0, 0, 0, 0);
            confirmRect = D2D1::RectF(cx - 84.0f, btnY, cx + 84.0f, btnY + btnH);
            brush->SetColor(hoveredBtn == "confirm" ? ColorFromRgba(0, 108, 232, 1.0f) : appleBlue);
            rt->FillRoundedRectangle(D2D1::RoundedRect(confirmRect, 10.0f, 10.0f), brush.Get());
            brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
            rt->DrawTextW(L"知道了", 3, fontBtn.Get(), confirmRect, brush.Get());
        } else {
            const float halfW = (card.right - card.left - 44.0f - 10.0f) * 0.5f;
            cancelRect = D2D1::RectF(card.left + 22.0f, btnY, card.left + 22.0f + halfW, btnY + btnH);
            confirmRect = D2D1::RectF(cancelRect.right + 10.0f, btnY, card.right - 22.0f, btnY + btnH);

            brush->SetColor(hoveredBtn == "cancel"
                ? (isDark ? ColorFromRgba(255, 255, 255, 0.16f) : ColorFromRgba(15, 23, 42, 0.10f))
                : (isDark ? ColorFromRgba(255, 255, 255, 0.10f) : ColorFromRgba(15, 23, 42, 0.06f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(cancelRect, 10.0f, 10.0f), brush.Get());
            brush->SetColor(fg);
            rt->DrawTextW(L"取消", 2, fontBtn.Get(), cancelRect, brush.Get());

            brush->SetColor(hoveredBtn == "confirm" ? ColorFromRgba(224, 46, 36, 1.0f) : appleRed);
            rt->FillRoundedRectangle(D2D1::RoundedRect(confirmRect, 10.0f, 10.0f), brush.Get());
            brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
            rt->DrawTextW(L"清空回收站", 5, fontBtn.Get(), confirmRect, brush.Get());
        }

        surface.EndDrawAndPresent(updateWindow);
    }
};

bool HitRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

LRESULT CALLBACK TrashConfirmWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<TrashConfirmModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<TrashConfirmModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->accepted = false; st->done = true; return 0; }
            if (wParam == VK_RETURN) { st->accepted = !st->isEmpty; st->done = true; return 0; }
            break;
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            std::string hov;
            if (!st->isEmpty && HitRectF(st->cancelRect, dx, dy)) hov = "cancel";
            else if (HitRectF(st->confirmRect, dx, dy)) hov = "confirm";
            if (hov != st->hoveredBtn) {
                st->hoveredBtn = hov;
                st->Render(true);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (!st->isEmpty && HitRectF(st->cancelRect, dx, dy)) {
                st->accepted = false;
                st->done = true;
            } else if (HitRectF(st->confirmRect, dx, dy)) {
                st->accepted = !st->isEmpty;
                st->done = true;
            }
            return 0;
        }
        case WM_CLOSE:
            st->accepted = false;
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowTrashConfirmModal(D2DContext& ctx, HINSTANCE hInstance, bool isDark, bool isEmpty) {
    TrashConfirmModalState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.isEmpty = isEmpty;

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    const int pxW = static_cast<int>(std::ceil(TrashConfirmModalState::kWinW * scale));
    const int pxH = static_cast<int>(std::ceil(TrashConfirmModalState::kWinH * scale));
    const int x = mi.rcMonitor.left + ((mi.rcMonitor.right - mi.rcMonitor.left) - pxW) / 2;
    const int y = mi.rcMonitor.top + ((mi.rcMonitor.bottom - mi.rcMonitor.top) - pxH) / 2 - static_cast<int>(30 * scale);

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_TrashConfirmGlass",
            L"清空回收站",
            x, y, pxW, pxH,
            WS_EX_TOPMOST,
            &TrashConfirmWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    st.surface.Destroy();
    return st.accepted;
}

// ---------------------------------------------------------------------------
// Pure Direct2D Liquid Glass 3-Item App Context Menu (reliable WM_LBUTTONDOWN)
// ---------------------------------------------------------------------------

constexpr int kDockActOpenLoc = 1;
constexpr int kDockActRename = 2;
constexpr int kDockActRemove = 3;
constexpr int kDockActNewWin = 4;
constexpr int kDockActOpenSettings = 5;
constexpr int kGroupActOpen = 10;
constexpr int kGroupActManage = 11;
constexpr int kGroupActUnpin = 12;

void DrawLiquidGlassMenuCard(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* brush,
    const D2D1_RECT_F& card,
    float radius,
    bool isDark) {
    struct Sh { float ex; float ey; float oy; float a; };
    const Sh layers[] = {
        {12.0f, 12.0f, 9.0f, isDark ? 0.06f : 0.018f},
        { 9.0f,  9.0f, 7.0f, isDark ? 0.07f : 0.022f},
        { 7.0f,  7.0f, 5.0f, isDark ? 0.09f : 0.028f},
        { 5.0f,  5.0f, 4.0f, isDark ? 0.10f : 0.030f},
        { 3.0f,  3.0f, 2.0f, isDark ? 0.11f : 0.030f},
        { 1.5f,  1.5f, 1.5f, isDark ? 0.11f : 0.028f},
        { 0.5f,  0.5f, 0.5f, isDark ? 0.09f : 0.022f},
    };
    for (const auto& s : layers) {
        brush->SetColor(D2D1::ColorF(0.02f, 0.04f, 0.09f, s.a));
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f,
                            card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f),
                radius + s.ex * 0.45f, radius + s.ey * 0.45f),
            brush);
    }

    D2D1_GRADIENT_STOP stops[2] = {
        {0.0f, isDark ? ColorFromRgba(46, 50, 62, 0.95f) : ColorFromRgba(252, 253, 255, 0.97f)},
        {1.0f, isDark ? ColorFromRgba(28, 31, 41, 0.94f) : ColorFromRgba(238, 243, 251, 0.95f)},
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
    brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.18f) : ColorFromRgba(255, 255, 255, 0.96f));
    rt->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f),
                          radius - 1.0f, radius - 1.0f),
        brush, 1.0f);
    brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.14f) : ColorFromRgba(15, 23, 42, 0.10f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(card, radius, radius), brush, 0.9f);
}

void UpdateDockImePosition(HWND hwnd, float caretDipX, float inputTopDip, float inputBottomDip, float scale) {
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

struct DockCtxMenuItem {
    int id = 0;
    std::wstring label;
    bool separator = false;
    bool destructive = false;
};

struct DockCtxMenuState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    bool done = false;
    int selectedId = 0;
    int hoverIdx = -1;
    bool wasOutsideDown = false;
    ULONGLONG openedAt = 0;

    std::vector<DockCtxMenuItem> items;
    std::vector<D2D1_RECT_F> rowRects;
    D2D1_RECT_F cardRect{};
    float winW = 212.0f;
    float winH = 120.0f;

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontLabel;

    static constexpr float kShadowPad = 14.0f;
    static constexpr float kCardW = 184.0f;
    static constexpr float kPadV = 7.0f;
    static constexpr float kPadH = 6.0f;
    static constexpr float kRowH = 31.0f;
    static constexpr float kSepH = 9.0f;
    static constexpr UINT_PTR kTimerOutside = 811;

    void ComputeLayout() {
        float contentH = kPadV * 2.0f;
        for (const auto& it : items) {
            contentH += it.separator ? kSepH : kRowH;
        }
        winW = kCardW + kShadowPad * 2.0f;
        winH = contentH + kShadowPad * 2.0f;
        cardRect = D2D1::RectF(kShadowPad, kShadowPad - 2.0f, kShadowPad + kCardW, kShadowPad - 2.0f + contentH);

        rowRects.clear();
        rowRects.reserve(items.size());
        float y = cardRect.top + kPadV;
        for (const auto& it : items) {
            if (it.separator) {
                rowRects.push_back(D2D1::RectF(cardRect.left + 12.0f, y, cardRect.right - 12.0f, y + kSepH));
                y += kSepH;
            } else {
                rowRects.push_back(D2D1::RectF(cardRect.left + kPadH, y, cardRect.right - kPadH, y + kRowH));
                y += kRowH;
            }
        }
    }

    void EnsureResources() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        if (!rt || !dw) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        if (!fontLabel) {
            dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                 13.0f, L"zh-CN", &fontLabel);
            if (fontLabel) {
                fontLabel->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                fontLabel->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fontLabel->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        }
    }

    void Render(bool updateWindow = true) {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt) return;
        EnsureResources();
        rt = surface.BeginDraw();
        if (!rt) return;

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        DrawLiquidGlassMenuCard(rt, brush.Get(), cardRect, 14.0f, isDark);

        const D2D1_COLOR_F fg = isDark ? ColorFromRgba(248, 250, 252, 0.95f) : ColorFromRgba(17, 24, 39, 0.94f);
        const D2D1_COLOR_F appleRed = ColorFromRgba(255, 59, 48, 1.0f);
        const D2D1_COLOR_F sepCol = isDark ? ColorFromRgba(255, 255, 255, 0.12f) : ColorFromRgba(15, 23, 42, 0.09f);

        for (size_t i = 0; i < items.size() && i < rowRects.size(); ++i) {
            const auto& it = items[i];
            const auto& rr = rowRects[i];
            if (it.separator) {
                const float sy = std::round((rr.top + rr.bottom) * 0.5f) + 0.5f;
                brush->SetColor(sepCol);
                rt->DrawLine(D2D1::Point2F(rr.left, sy), D2D1::Point2F(rr.right, sy), brush.Get(), 1.0f);
                continue;
            }
            const bool isHov = (static_cast<int>(i) == hoverIdx);
            if (isHov) {
                if (it.destructive) {
                    brush->SetColor(isDark ? ColorFromRgba(255, 69, 58, 0.24f) : ColorFromRgba(255, 59, 48, 0.12f));
                } else {
                    brush->SetColor(isDark ? ColorFromRgba(10, 132, 255, 0.30f) : ColorFromRgba(0, 122, 255, 0.14f));
                }
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 8.0f, 8.0f), brush.Get());
            }

            D2D1_COLOR_F textCol = fg;
            if (it.destructive) textCol = appleRed;
            else if (isHov) textCol = isDark ? D2D1::ColorF(1, 1, 1, 1) : ColorFromRgba(0, 92, 210, 1.0f);

            brush->SetColor(textCol);
            rt->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()), fontLabel.Get(),
                          D2D1::RectF(rr.left + 12.0f, rr.top, rr.right - 12.0f, rr.bottom),
                          brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        surface.EndDrawAndPresent(updateWindow);
    }

    void MoveHover(int delta) {
        if (items.empty()) return;
        const int n = static_cast<int>(items.size());
        int idx = hoverIdx;
        for (int tries = 0; tries < n; ++tries) {
            idx = (idx + delta + n) % n;
            if (!items[static_cast<size_t>(idx)].separator) {
                hoverIdx = idx;
                Render(true);
                return;
            }
        }
    }
};

LRESULT CALLBACK DockCtxMenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<DockCtxMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<DockCtxMenuState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int hov = -1;
            for (size_t i = 0; i < st->items.size() && i < st->rowRects.size(); ++i) {
                if (!st->items[i].separator && HitRectF(st->rowRects[i], dx, dy)) {
                    hov = static_cast<int>(i);
                    break;
                }
            }
            if (hov != st->hoverIdx) {
                st->hoverIdx = hov;
                st->Render(true);
            }
            return 0;
        }
        // Select immediately on WM_LBUTTONDOWN for 100% reliability (no lost mouse-up, no WA_INACTIVE race).
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (size_t i = 0; i < st->items.size() && i < st->rowRects.size(); ++i) {
                if (!st->items[i].separator && HitRectF(st->rowRects[i], dx, dy)) {
                    st->selectedId = st->items[i].id;
                    st->done = true;
                    return 0;
                }
            }
            if (!HitRectF(st->cardRect, dx, dy)) {
                st->selectedId = 0;
                st->done = true;
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->selectedId = 0; st->done = true; return 0; }
            if (wParam == VK_UP) { st->MoveHover(-1); return 0; }
            if (wParam == VK_DOWN) { st->MoveHover(1); return 0; }
            if (wParam == VK_RETURN && st->hoverIdx >= 0 && st->hoverIdx < static_cast<int>(st->items.size())) {
                if (!st->items[static_cast<size_t>(st->hoverIdx)].separator) {
                    st->selectedId = st->items[static_cast<size_t>(st->hoverIdx)].id;
                    st->done = true;
                }
                return 0;
            }
            break;
        case WM_TIMER:
            if (wParam == DockCtxMenuState::kTimerOutside) {
                const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                                  (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                if (down && !st->wasOutsideDown && (GetTickCount64() - st->openedAt > 120)) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    RECT wr{};
                    GetWindowRect(hwnd, &wr);
                    if (!PtInRect(&wr, pt)) {
                        st->selectedId = 0;
                        st->done = true;
                    }
                }
                st->wasOutsideDown = down;
            }
            return 0;
        case WM_CLOSE:
            st->selectedId = 0;
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int ShowDockItemGlassMenu(
    D2DContext& ctx,
    HINSTANCE hInstance,
    HWND owner,
    POINT screenPt,
    bool isDark,
    bool canNewWindow,
    bool canOpenLocation,
    bool canRemove,
    bool settingsOnly = false) {
    DockCtxMenuState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    if (settingsOnly) {
        st.items.push_back({kDockActOpenSettings, L"打开设置…"});
    } else {
        if (canNewWindow) {
            st.items.push_back({kDockActNewWin, L"新开窗口"});
            st.items.push_back({0, L"", true});
        }
        if (canOpenLocation) {
            st.items.push_back({kDockActOpenLoc, L"打开文件所在位置"});
        }
        st.items.push_back({kDockActRename, L"重命名…"});
        if (canRemove) {
            st.items.push_back({0, L"", true});
            st.items.push_back({kDockActRemove, L"从 Dock 移除", false, true});
        }
    }
    st.ComputeLayout();

    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const UINT dpi = owner ? GetDpiForWindow(owner) : 96;
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    const int pxW = static_cast<int>(std::ceil(st.winW * scale));
    const int pxH = static_cast<int>(std::ceil(st.winH * scale));
    const int margin = static_cast<int>(std::round(8.0f * scale));
    const int shPad = static_cast<int>(std::round(DockCtxMenuState::kShadowPad * scale));

    int x = screenPt.x - pxW / 2;
    int y = screenPt.y - pxH + shPad - static_cast<int>(std::round(8.0f * scale));
    x = std::clamp(x, static_cast<int>(mi.rcMonitor.left) + margin - shPad,
                   (std::max)(static_cast<int>(mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.right) - pxW - margin + shPad));
    y = std::clamp(y, static_cast<int>(mi.rcMonitor.top) + margin - shPad,
                   (std::max)(static_cast<int>(mi.rcMonitor.top), static_cast<int>(mi.rcMonitor.bottom) - pxH - margin + shPad));

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_DockItemGlassMenu",
            L"DockMenu",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &DockCtxMenuWndProc,
            &st))) {
        return 0;
    }
    st.surface.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    st.openedAt = GetTickCount64();
    st.wasOutsideDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), DockCtxMenuState::kTimerOutside, 20, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(st.surface.Handle(), DockCtxMenuState::kTimerOutside);
    st.surface.Destroy();
    return st.selectedId;
}

int ShowGroupStackGlassMenu(
    D2DContext& ctx,
    HINSTANCE hInstance,
    HWND owner,
    POINT screenPt,
    bool isDark) {
    DockCtxMenuState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.items.push_back({kGroupActOpen, L"打开分组"});
    st.items.push_back({kGroupActManage, L"在收纳箱中管理…"});
    st.items.push_back({0, L"", true});
    st.items.push_back({kGroupActUnpin, L"从 Dock 栏移出", false, true});
    st.ComputeLayout();

    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const UINT dpi = owner ? GetDpiForWindow(owner) : 96;
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    const int pxW = static_cast<int>(std::ceil(st.winW * scale));
    const int pxH = static_cast<int>(std::ceil(st.winH * scale));
    const int margin = static_cast<int>(std::round(8.0f * scale));
    const int shPad = static_cast<int>(std::round(DockCtxMenuState::kShadowPad * scale));

    int x = screenPt.x - pxW / 2;
    int y = screenPt.y - pxH + shPad - static_cast<int>(std::round(8.0f * scale));
    x = std::clamp(x, static_cast<int>(mi.rcMonitor.left) + margin - shPad,
                   (std::max)(static_cast<int>(mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.right) - pxW - margin + shPad));
    y = std::clamp(y, static_cast<int>(mi.rcMonitor.top) + margin - shPad,
                   (std::max)(static_cast<int>(mi.rcMonitor.top), static_cast<int>(mi.rcMonitor.bottom) - pxH - margin + shPad));

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_GroupStackGlassMenu",
            L"GroupMenu",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &DockCtxMenuWndProc,
            &st))) {
        return 0;
    }
    st.surface.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    st.openedAt = GetTickCount64();
    st.wasOutsideDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), DockCtxMenuState::kTimerOutside, 20, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(st.surface.Handle(), DockCtxMenuState::kTimerOutside);
    st.surface.Destroy();
    return st.selectedId;
}

// ---------------------------------------------------------------------------
// Pure Direct2D Liquid Glass Rename Modal (with Chinese IME caret tracking)
// ---------------------------------------------------------------------------

struct DockRenameModalState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    bool caretVisible = true;
    bool accepted = false;
    bool done = false;
    bool allowEmpty = false;
    std::wstring titleText = L"重命名应用";
    std::wstring subtitleText = L"修改在 Dock 栏上显示的名称";
    std::wstring placeholderText = L"输入新名称";
    std::wstring text;
    std::string hoveredBtn;

    D2D1_RECT_F inputRect{};
    D2D1_RECT_F cancelRect{};
    D2D1_RECT_F saveRect{};
    float lastCaretDipX = 48.0f;

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontSub;
    ComPtr<IDWriteTextFormat> fontInput;
    ComPtr<IDWriteTextFormat> fontBtn;

    static constexpr float kWinW = 364.0f;
    static constexpr float kWinH = 214.0f;
    static constexpr float kPad = 18.0f;
    static constexpr UINT_PTR kCaretTimer = 821;

    void EnsureResources() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        if (!rt || !dw) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        auto makeFmt = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha, bool ellipsis = false) {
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
        makeFmt(fontTitle, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        makeFmt(fontSub, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        makeFmt(fontInput, 13.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
        makeFmt(fontBtn, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    void PasteFromClipboard(HWND hwnd) {
        if (!OpenClipboard(hwnd)) return;
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* s = static_cast<const wchar_t*>(GlobalLock(h));
            if (s) {
                for (const wchar_t* p = s; *p; ++p) {
                    if (*p >= 32 && text.size() < 64) text.push_back(*p);
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
    }

    void Render(bool updateWindow = true) {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt) return;
        EnsureResources();
        rt = surface.BeginDraw();
        if (!rt) return;

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 4.0f, kWinW - kPad, kWinH - kPad - 4.0f);
        DrawLiquidGlassMenuCard(rt, brush.Get(), card, 20.0f, isDark);

        const D2D1_COLOR_F fg = isDark ? ColorFromRgba(248, 250, 252, 0.96f) : ColorFromRgba(17, 24, 39, 0.96f);
        const D2D1_COLOR_F muted = isDark ? ColorFromRgba(241, 245, 249, 0.62f) : ColorFromRgba(15, 23, 42, 0.56f);
        const D2D1_COLOR_F appleBlue = ColorFromRgba(0, 122, 255, 1.0f);

        brush->SetColor(fg);
        rt->DrawTextW(titleText.c_str(), static_cast<UINT32>(titleText.size()), fontTitle.Get(),
                      D2D1::RectF(card.left + 22.0f, card.top + 16.0f, card.right - 22.0f, card.top + 42.0f),
                      brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        brush->SetColor(muted);
        rt->DrawTextW(subtitleText.c_str(), static_cast<UINT32>(subtitleText.size()), fontSub.Get(),
                      D2D1::RectF(card.left + 22.0f, card.top + 40.0f, card.right - 22.0f, card.top + 60.0f),
                      brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        inputRect = D2D1::RectF(card.left + 22.0f, card.top + 68.0f, card.right - 22.0f, card.top + 104.0f);
        brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.09f) : ColorFromRgba(255, 255, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(inputRect, 10.0f, 10.0f), brush.Get());
        brush->SetColor(D2D1::ColorF(appleBlue.r, appleBlue.g, appleBlue.b, 0.28f));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(inputRect.left - 1.5f, inputRect.top - 1.5f, inputRect.right + 1.5f, inputRect.bottom + 1.5f), 11.5f, 11.5f),
            brush.Get(), 3.0f);
        brush->SetColor(appleBlue);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inputRect, 10.0f, 10.0f), brush.Get(), 1.4f);

        const D2D1_RECT_F textArea = D2D1::RectF(inputRect.left + 12.0f, inputRect.top, inputRect.right - 12.0f, inputRect.bottom);
        const std::wstring disp = text.empty() ? placeholderText : text;
        brush->SetColor(text.empty() ? muted : fg);
        rt->DrawTextW(disp.c_str(), static_cast<UINT32>(disp.size()), fontInput.Get(),
                      textArea, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        float cx = textArea.left;
        if (!text.empty() && ctx && ctx->DWriteFactory()) {
            ComPtr<IDWriteTextLayout> lay;
            if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                    text.c_str(), static_cast<UINT32>(text.size()),
                    fontInput.Get(), 400.0f, 36.0f, &lay)) && lay) {
                DWRITE_TEXT_METRICS tm{};
                lay->GetMetrics(&tm);
                cx = (std::min)(textArea.right - 2.0f, textArea.left + tm.widthIncludingTrailingWhitespace + 1.5f);
            }
        }
        lastCaretDipX = cx;
        UpdateDockImePosition(surface.Handle(), lastCaretDipX, inputRect.top, inputRect.bottom, surface.Scale());

        if (caretVisible) {
            brush->SetColor(appleBlue);
            rt->DrawLine(D2D1::Point2F(cx, inputRect.top + 9.0f), D2D1::Point2F(cx, inputRect.bottom - 9.0f), brush.Get(), 1.6f);
        }

        const float btnY = card.bottom - 52.0f;
        const float btnH = 34.0f;
        const float halfW = (card.right - card.left - 44.0f - 10.0f) * 0.5f;
        cancelRect = D2D1::RectF(card.left + 22.0f, btnY, card.left + 22.0f + halfW, btnY + btnH);
        saveRect = D2D1::RectF(cancelRect.right + 10.0f, btnY, card.right - 22.0f, btnY + btnH);

        brush->SetColor(hoveredBtn == "cancel"
            ? (isDark ? ColorFromRgba(255, 255, 255, 0.16f) : ColorFromRgba(15, 23, 42, 0.10f))
            : (isDark ? ColorFromRgba(255, 255, 255, 0.10f) : ColorFromRgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cancelRect, 10.0f, 10.0f), brush.Get());
        brush->SetColor(fg);
        rt->DrawTextW(L"取消", 2, fontBtn.Get(), cancelRect, brush.Get());

        const bool canSave = allowEmpty || !text.empty();
        brush->SetColor(canSave
            ? (hoveredBtn == "save" ? ColorFromRgba(0, 108, 232, 1.0f) : appleBlue)
            : (isDark ? ColorFromRgba(0, 122, 255, 0.36f) : ColorFromRgba(0, 122, 255, 0.42f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(saveRect, 10.0f, 10.0f), brush.Get());
        brush->SetColor(D2D1::ColorF(1, 1, 1, canSave ? 1.0f : 0.85f));
        rt->DrawTextW(L"保存", 2, fontBtn.Get(), saveRect, brush.Get());

        surface.EndDrawAndPresent(updateWindow);
    }
};

LRESULT CALLBACK DockRenameWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<DockRenameModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<DockRenameModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_SETFOCUS:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
            UpdateDockImePosition(hwnd, st->lastCaretDipX, st->inputRect.top, st->inputRect.bottom, scale);
            break;
        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == 27) { st->accepted = false; st->done = true; return 0; }
            if (ch == L'\r' || ch == L'\n') {
                if (st->allowEmpty || !st->text.empty()) { st->accepted = true; st->done = true; }
                return 0;
            }
            if (ch == 8) {
                if (!st->text.empty()) {
                    st->text.pop_back();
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
            if (ch >= 32 && st->text.size() < 64) {
                st->text.push_back(ch);
                st->caretVisible = true;
                st->Render(true);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            std::string hov;
            if (HitRectF(st->cancelRect, dx, dy)) hov = "cancel";
            else if (HitRectF(st->saveRect, dx, dy)) hov = "save";
            if (hov != st->hoveredBtn) {
                st->hoveredBtn = hov;
                st->Render(true);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (HitRectF(st->cancelRect, dx, dy)) {
                st->accepted = false;
                st->done = true;
            } else if (HitRectF(st->saveRect, dx, dy) && (st->allowEmpty || !st->text.empty())) {
                st->accepted = true;
                st->done = true;
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == DockRenameModalState::kCaretTimer) {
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

bool ShowDockRenameModal(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    const std::wstring& currentName,
    std::wstring& outName) {
    DockRenameModalState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.text = currentName;

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    const int pxW = static_cast<int>(std::ceil(DockRenameModalState::kWinW * scale));
    const int pxH = static_cast<int>(std::ceil(DockRenameModalState::kWinH * scale));
    const int x = mi.rcMonitor.left + ((mi.rcMonitor.right - mi.rcMonitor.left) - pxW) / 2;
    const int y = mi.rcMonitor.top + ((mi.rcMonitor.bottom - mi.rcMonitor.top) - pxH) / 2 - static_cast<int>(30 * scale);

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_DockRenameGlass",
            L"重命名应用",
            x, y, pxW, pxH,
            WS_EX_TOPMOST,
            &DockRenameWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), DockRenameModalState::kCaretTimer, 530, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(st.surface.Handle(), DockRenameModalState::kCaretTimer);
    st.surface.Destroy();
    if (st.accepted) {
        outName = st.text;
        return true;
    }
    return false;
}

bool ShowAccountAliasModal(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    const std::wstring& defaultTitle,
    const std::wstring& currentAlias,
    std::wstring& outAlias) {
    DockRenameModalState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.allowEmpty = true;
    st.titleText = L"自定义账号备注";
    st.subtitleText = L"原名称：" + defaultTitle + L"（清空保存可恢复）";
    st.placeholderText = L"如：大号 / 工作号 / 私人号";
    st.text = currentAlias;

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    const int pxW = static_cast<int>(std::ceil(DockRenameModalState::kWinW * scale));
    const int pxH = static_cast<int>(std::ceil(DockRenameModalState::kWinH * scale));
    const int x = mi.rcMonitor.left + ((mi.rcMonitor.right - mi.rcMonitor.left) - pxW) / 2;
    const int y = mi.rcMonitor.top + ((mi.rcMonitor.bottom - mi.rcMonitor.top) - pxH) / 2 - static_cast<int>(30 * scale);

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_DockAliasGlass",
            L"自定义账号备注",
            x, y, pxW, pxH,
            WS_EX_TOPMOST,
            &DockRenameWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    st.Render(true);
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), DockRenameModalState::kCaretTimer, 530, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(st.surface.Handle(), DockRenameModalState::kCaretTimer);
    st.surface.Destroy();
    if (st.accepted) {
        outAlias = st.text;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Native OLE IDropTarget for Hard-Forbidding Drops on Dock Zone
// (Shows native prohibited cursor everywhere on Dock EXCEPT the Recycle Bin)
// ---------------------------------------------------------------------------

class DockDropTarget final : public IDropTarget {
public:
    explicit DockDropTarget(DockWindow* dock) : dock_(dock) {}

    void Detach() { dock_ = nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppvObject = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&refCount_));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(InterlockedDecrement(&refCount_));
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        (void)pDataObj;
        return UpdateEffect(pt, pdwEffect);
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL pt, DWORD* pdwEffect) override {
        return UpdateEffect(pt, pdwEffect);
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        if (dock_) dock_->SetDropZoneHover(DockDropZone::None);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;
        *pdwEffect = DROPEFFECT_NONE;
        if (!dock_ || dock_->IsInSelfOleDrag() || !pDataObj) return S_OK;

        const POINT screenPt{pt.x, pt.y};
        int insertIdx = -1;
        const DockDropZone zone = dock_->ClassifyDropZone(screenPt, &insertIdx);
        dock_->SetDropZoneHover(DockDropZone::None, -1);
        if (zone == DockDropZone::None) {
            return S_OK;
        }

        FORMATETC fmt{};
        fmt.cfFormat = CF_HDROP;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;
        STGMEDIUM stg{};
        if (SUCCEEDED(pDataObj->GetData(&fmt, &stg)) && stg.hGlobal) {
            HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            if (hDrop) {
                const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                std::vector<std::wstring> paths;
                paths.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring buf(len + 1, L'\0');
                    DragQueryFileW(hDrop, i, buf.data(), len + 1);
                    buf.resize(len);
                    paths.push_back(std::move(buf));
                }
                GlobalUnlock(stg.hGlobal);
                if (!paths.empty()) {
                    if (zone == DockDropZone::Trash) {
                        dock_->HandleDroppedFilesOnTrash(paths);
                    } else if (zone == DockDropZone::Organizer) {
                        dock_->HandleDroppedFilesOnOrganizer(paths);
                    } else if (zone == DockDropZone::FolderHub) {
                        dock_->HandleDroppedFilesOnFolderHub(paths);
                    } else if (zone == DockDropZone::AppZone) {
                        dock_->HandleDroppedFilesOnDock(paths, insertIdx);
                    }
                    *pdwEffect = DROPEFFECT_MOVE;
                }
            }
            ReleaseStgMedium(&stg);
        }
        return S_OK;
    }

private:
    HRESULT UpdateEffect(POINTL pt, DWORD* pdwEffect) {
        if (!pdwEffect) return E_POINTER;
        if (!dock_ || dock_->IsInSelfOleDrag()) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        const POINT screenPt{pt.x, pt.y};
        int insertIdx = -1;
        const DockDropZone zone = dock_->ClassifyDropZone(screenPt, &insertIdx);
        dock_->SetDropZoneHover(zone, insertIdx);
        *pdwEffect = (zone != DockDropZone::None) ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
        return S_OK;
    }

    LONG refCount_ = 1;
    DockWindow* dock_ = nullptr;
};

} // namespace

// ---------------------------------------------------------------------------
// Modeless Pure-D2D Liquid Glass Multi-Window Hover Switcher Card (Scheme B)
// Locked tokens: cardWidth=284, cardRadius=16, glassOpacity=0.90, rowIconSize=18, showAliasHint=true
// ---------------------------------------------------------------------------

struct WindowSwitcherPopup {
    static constexpr float kShadowPad = 14.0f;
    static constexpr float kCardW = 284.0f;
    static constexpr float kCardRadius = 16.0f;
    static constexpr float kGlassOpacity = 0.90f;
    static constexpr float kRowIconSz = 18.0f;
    static constexpr float kArrowH = 6.0f;
    static constexpr float kHeaderH = 36.0f;
    static constexpr float kFooterH = 22.0f;
    static constexpr float kPad = 8.0f;
    static constexpr float kRowH = 34.0f;
    static constexpr size_t kMaxRows = 7;

    D2DContext* ctx = nullptr;
    HINSTANCE hInstance = nullptr;
    LayeredSurface surface;
    bool created = false;
    bool visible = false;
    bool isDark = false;
    bool mouseInside = false;
    bool trackingLeave = false;

    std::string cachedFallbackId;
    std::wstring appName;
    std::vector<AppWindowInfo> windows;
    std::vector<AccountBadgeInfo> rowBadges;
    std::vector<ComPtr<ID2D1Bitmap>> rowBitmaps;
    ComPtr<ID2D1Bitmap> fallbackBitmap;
    int hoverRow = -1;
    bool hoverClose = false;
    bool hoverNewBtn = false;

    D2D1_RECT_F cardRect{};
    D2D1_RECT_F newBtnRect{};
    D2D1_RECT_F footerRect{};
    std::vector<D2D1_RECT_F> rowRects;
    std::vector<D2D1_RECT_F> closeRects;
    float curCardW = kCardW;
    float arrowX = kShadowPad + kCardW * 0.5f;
    float winW = kCardW + kShadowPad * 2.0f;
    float winH = 180.0f;

    std::function<void()> onNewWindow;
    std::function<void(size_t rowIdx)> onRequestRenameRow;
    std::function<void(const AppWindowInfo&)> onRowActivated;
    std::function<void()> onMouseEnter;
    std::function<void()> onMouseLeave;
    std::function<void()> onDismiss;

    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontBadge;
    ComPtr<IDWriteTextFormat> fontBtn;
    ComPtr<IDWriteTextFormat> fontRow;
    ComPtr<IDWriteTextFormat> fontRowBold;
    ComPtr<IDWriteTextFormat> fontPreview;
    ComPtr<IDWriteTextFormat> fontUnreadPill;
    ComPtr<IDWriteTextFormat> fontTag;
    ComPtr<IDWriteTextFormat> fontHint;
    ComPtr<IDWriteTextFormat> fontClose;

    ~WindowSwitcherPopup() { Destroy(); }

    void Destroy() {
        visible = false;
        mouseInside = false;
        trackingLeave = false;
        rowBadges.clear();
        rowBitmaps.clear();
        fallbackBitmap.Reset();
        cachedFallbackId.clear();
        brush.Reset();
        fontTitle.Reset();
        fontBadge.Reset();
        fontBtn.Reset();
        fontRow.Reset();
        fontRowBold.Reset();
        fontPreview.Reset();
        fontUnreadPill.Reset();
        fontTag.Reset();
        fontHint.Reset();
        fontClose.Reset();
        if (created) {
            surface.Destroy();
            created = false;
        }
    }

    void EnsureResources() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        IDWriteFactory* dw = ctx ? ctx->DWriteFactory() : nullptr;
        if (!rt || !dw) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);

        auto makeFmt = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w,
                           DWRITE_TEXT_ALIGNMENT ha, bool ellipsis = false) {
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

        makeFmt(fontTitle, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        makeFmt(fontBadge, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontBtn, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontRow, 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        makeFmt(fontRowBold, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        makeFmt(fontPreview, 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        makeFmt(fontUnreadPill, 10.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontTag, 10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontHint, 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
        makeFmt(fontClose, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    ComPtr<ID2D1Bitmap> UploadPixels(const IconPixels& px) {
        ComPtr<ID2D1Bitmap> bmp;
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt || !px.HasVisiblePixels()) return bmp;
        const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        rt->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(px.width), static_cast<UINT32>(px.height)),
            px.bgra.data(),
            static_cast<UINT32>(px.width * 4),
            &props, &bmp);
        return bmp;
    }

    void ComputeLayout() {
        const size_t nRows = (std::min)(windows.size(), kMaxRows);
        bool anyUnread = false;
        float rowsH = 0.0f;
        for (size_t i = 0; i < nRows; ++i) {
            const bool hasBadge = (i < rowBadges.size() && rowBadges[i].HasBadge());
            if (hasBadge) anyUnread = true;
            rowsH += hasBadge ? 46.0f : kRowH;
        }
        curCardW = anyUnread ? 310.0f : kCardW;
        const float cardH = kPad + kHeaderH + 1.0f + 5.0f + rowsH + 4.0f + kFooterH + kPad * 0.5f;
        winW = curCardW + kShadowPad * 2.0f;
        winH = cardH + kShadowPad * 2.0f + kArrowH;
        cardRect = D2D1::RectF(kShadowPad, kShadowPad - 2.0f, kShadowPad + curCardW, kShadowPad - 2.0f + cardH);

        newBtnRect = D2D1::RectF(cardRect.right - kPad - 52.0f, cardRect.top + kPad + 4.0f,
                                 cardRect.right - kPad, cardRect.top + kPad + 28.0f);

        rowRects.clear();
        closeRects.clear();
        rowRects.reserve(nRows);
        closeRects.reserve(nRows);
        float y = cardRect.top + kPad + kHeaderH + 6.0f;
        for (size_t i = 0; i < nRows; ++i) {
            const bool hasBadge = (i < rowBadges.size() && rowBadges[i].HasBadge());
            const float rh = hasBadge ? 46.0f : kRowH;
            D2D1_RECT_F rr = D2D1::RectF(cardRect.left + kPad, y, cardRect.right - kPad, y + rh - 2.0f);
            rowRects.push_back(rr);
            const float cy = hasBadge ? (rr.top + 14.0f) : ((rr.top + rr.bottom) * 0.5f);
            closeRects.push_back(D2D1::RectF(rr.right - 26.0f, cy - 11.0f, rr.right - 4.0f, cy + 11.0f));
            y += rh;
        }
        footerRect = D2D1::RectF(cardRect.left + kPad, y + 3.0f, cardRect.right - kPad, y + 3.0f + kFooterH);
    }

    void Render(bool updateWindow = true) {
        if (!created) return;
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt) return;
        EnsureResources();
        rt = surface.BeginDraw();
        if (!rt) return;

        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        // 1. Soft multi-pass ambient drop shadow
        struct ShadowLayer { float ex; float ey; float oy; float alpha; };
        const ShadowLayer shadows[] = {
            {11.0f, 10.0f, 7.0f, isDark ? 0.14f : 0.045f},
            {7.0f,  6.5f,  5.0f, isDark ? 0.18f : 0.055f},
            {3.5f,  3.5f,  3.0f, isDark ? 0.22f : 0.065f},
            {1.0f,  1.2f,  1.5f, isDark ? 0.26f : 0.075f},
        };
        for (const auto& sh : shadows) {
            brush->SetColor(D2D1::ColorF(0.03f, 0.06f, 0.13f, sh.alpha));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(cardRect.left - sh.ex, cardRect.top + sh.oy - sh.ey * 0.35f,
                                cardRect.right + sh.ex, cardRect.bottom + sh.oy + sh.ey * 0.65f),
                    kCardRadius + sh.ex * 0.4f, kCardRadius + sh.ey * 0.4f),
                brush.Get());
        }

        // 2. Liquid Glass card body (opacity = 0.90)
        const D2D1_COLOR_F glassBg = isDark
            ? ColorFromRgba(22, 30, 46, kGlassOpacity)
            : ColorFromRgba(248, 250, 252, kGlassOpacity);
        const D2D1_COLOR_F borderCol = isDark
            ? ColorFromRgba(255, 255, 255, 0.16f)
            : ColorFromRgba(255, 255, 255, 0.85f);
        const D2D1_COLOR_F outerEdgeCol = isDark
            ? ColorFromRgba(0, 0, 0, 0.35f)
            : ColorFromRgba(15, 23, 42, 0.10f);

        const D2D1_ROUNDED_RECT bodyRR = D2D1::RoundedRect(cardRect, kCardRadius, kCardRadius);
        brush->SetColor(glassBg);
        rt->FillRoundedRectangle(bodyRR, brush.Get());

        // Downward pointer triangle anchored at arrowX
        const float clampedAx = std::clamp(arrowX, cardRect.left + 20.0f, cardRect.right - 20.0f);
        if (ctx && ctx->D2DFactory()) {
            ComPtr<ID2D1PathGeometry> tri;
            if (SUCCEEDED(ctx->D2DFactory()->CreatePathGeometry(&tri))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(tri->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(clampedAx - 6.0f, cardRect.bottom - 0.5f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(clampedAx + 6.0f, cardRect.bottom - 0.5f));
                    sink->AddLine(D2D1::Point2F(clampedAx, cardRect.bottom + kArrowH));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                }
                brush->SetColor(glassBg);
                rt->FillGeometry(tri.Get(), brush.Get());
                brush->SetColor(outerEdgeCol);
                rt->DrawLine(D2D1::Point2F(clampedAx - 6.0f, cardRect.bottom),
                             D2D1::Point2F(clampedAx, cardRect.bottom + kArrowH), brush.Get(), 0.9f);
                rt->DrawLine(D2D1::Point2F(clampedAx + 6.0f, cardRect.bottom),
                             D2D1::Point2F(clampedAx, cardRect.bottom + kArrowH), brush.Get(), 0.9f);
            }
        }

        // Crisp inner specular + outer subtle border
        brush->SetColor(borderCol);
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cardRect.left + 0.8f, cardRect.top + 0.8f,
                                          cardRect.right - 0.8f, cardRect.bottom - 0.8f),
                              kCardRadius - 0.8f, kCardRadius - 0.8f),
            brush.Get(), 1.0f);
        brush->SetColor(outerEdgeCol);
        rt->DrawRoundedRectangle(bodyRR, brush.Get(), 0.9f);

        // 3. Header: app name + window count pill + "+ 新建" button
        const D2D1_COLOR_F fg = isDark ? ColorFromRgba(248, 250, 252, 0.96f) : ColorFromRgba(15, 23, 42, 0.95f);
        const D2D1_COLOR_F muted = isDark ? ColorFromRgba(148, 163, 184, 0.92f) : ColorFromRgba(100, 116, 139, 0.92f);
        const D2D1_COLOR_F sepCol = isDark ? ColorFromRgba(255, 255, 255, 0.11f) : ColorFromRgba(15, 23, 42, 0.08f);
        const D2D1_COLOR_F appleBlue = isDark ? ColorFromRgba(96, 165, 250, 1.0f) : ColorFromRgba(0, 122, 255, 1.0f);

        const float headerMidY = cardRect.top + kPad + kHeaderH * 0.5f - 2.0f;
        const float titleLeft = cardRect.left + kPad + 6.0f;
        const float badgeW = 20.0f;
        const float titleMaxRight = newBtnRect.left - 8.0f - badgeW - 6.0f;
        float titleTextW = 60.0f;
        if (ctx && ctx->DWriteFactory() && fontTitle && !appName.empty()) {
            ComPtr<IDWriteTextLayout> lay;
            if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                    appName.c_str(), static_cast<UINT32>(appName.size()),
                    fontTitle.Get(), (std::max)(40.0f, titleMaxRight - titleLeft), 24.0f, &lay)) && lay) {
                DWRITE_TEXT_METRICS tm{};
                lay->GetMetrics(&tm);
                titleTextW = (std::min)(titleMaxRight - titleLeft, tm.widthIncludingTrailingWhitespace + 2.0f);
            }
        }
        brush->SetColor(fg);
        rt->DrawTextW(appName.c_str(), static_cast<UINT32>(appName.size()), fontTitle.Get(),
                      D2D1::RectF(titleLeft, headerMidY - 12.0f, titleLeft + titleTextW + 4.0f, headerMidY + 12.0f),
                      brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const D2D1_RECT_F badgeRc = D2D1::RectF(
            titleLeft + titleTextW + 6.0f, headerMidY - 9.0f,
            titleLeft + titleTextW + 6.0f + badgeW, headerMidY + 9.0f);
        brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.14f) : ColorFromRgba(15, 23, 42, 0.08f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 9.0f, 9.0f), brush.Get());
        const std::wstring countStr = std::to_wstring(windows.size());
        brush->SetColor(muted);
        rt->DrawTextW(countStr.c_str(), static_cast<UINT32>(countStr.size()), fontBadge.Get(), badgeRc, brush.Get());

        // "+ 新建" pill button
        if (hoverNewBtn) {
            brush->SetColor(isDark ? ColorFromRgba(59, 130, 246, 1.0f) : ColorFromRgba(0, 122, 255, 1.0f));
        } else {
            brush->SetColor(isDark ? ColorFromRgba(59, 130, 246, 0.24f) : ColorFromRgba(0, 122, 255, 0.13f));
        }
        rt->FillRoundedRectangle(D2D1::RoundedRect(newBtnRect, 7.0f, 7.0f), brush.Get());
        brush->SetColor(hoverNewBtn ? D2D1::ColorF(1, 1, 1, 1) : (isDark ? ColorFromRgba(147, 197, 253, 1.0f) : ColorFromRgba(0, 102, 220, 1.0f)));
        rt->DrawTextW(L"+ 新建", 4, fontBtn.Get(), newBtnRect, brush.Get());

        // Hairline separator
        const float sepY = std::round(cardRect.top + kPad + kHeaderH) + 0.5f;
        brush->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(cardRect.left + kPad + 4.0f, sepY),
                     D2D1::Point2F(cardRect.right - kPad - 4.0f, sepY), brush.Get(), 1.0f);

        // 4. Window rows
        const D2D1_COLOR_F appleRed = ColorFromRgba(255, 59, 48, 1.0f);
        for (size_t i = 0; i < rowRects.size() && i < windows.size(); ++i) {
            const auto& w = windows[i];
            const auto& rr = rowRects[i];
            const auto& cr = closeRects[i];
            const bool isHov = (static_cast<int>(i) == hoverRow);
            const bool hasBadge = (i < rowBadges.size() && rowBadges[i].HasBadge());
            const AccountBadgeInfo badge = hasBadge ? rowBadges[i] : AccountBadgeInfo{};

            if (isHov) {
                brush->SetColor(isDark ? ColorFromRgba(96, 165, 250, 0.20f) : ColorFromRgba(0, 122, 255, 0.12f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 9.0f, 9.0f), brush.Get());
            } else if (hasBadge) {
                brush->SetColor(ColorFromRgba(255, 59, 48, isDark ? 0.14f : 0.07f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 9.0f, 9.0f), brush.Get());
            } else if (w.isForeground) {
                brush->SetColor(isDark ? ColorFromRgba(59, 130, 246, 0.15f) : ColorFromRgba(0, 122, 255, 0.08f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 9.0f, 9.0f), brush.Get());
            }

            const float midY = hasBadge ? (rr.top + 14.5f) : ((rr.top + rr.bottom) * 0.5f);
            const float dotX = rr.left + 13.0f;
            if (hasBadge) {
                brush->SetColor(ColorFromRgba(255, 59, 48, 0.25f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, midY), 6.2f, 6.2f), brush.Get());
                brush->SetColor(appleRed);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, midY), 3.6f, 3.6f), brush.Get());
            } else if (w.isForeground) {
                brush->SetColor(ColorFromRgba(0, 122, 255, isDark ? 0.28f : 0.18f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, midY), 6.2f, 6.2f), brush.Get());
                brush->SetColor(appleBlue);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, midY), 3.6f, 3.6f), brush.Get());
            } else if (w.minimized) {
                brush->SetColor(ColorFromRgba(100, 116, 139, 0.62f));
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, midY), 3.3f, 3.3f), brush.Get(), 1.4f);
            } else {
                brush->SetColor(ColorFromRgba(100, 116, 139, 0.42f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, midY), 3.3f, 3.3f), brush.Get());
            }

            // 18x18 live tray / window icon
            ID2D1Bitmap* rowBmp = (i < rowBitmaps.size() && rowBitmaps[i])
                ? rowBitmaps[i].Get()
                : fallbackBitmap.Get();
            const float iconLeft = dotX + 10.0f;
            if (rowBmp) {
                rt->DrawBitmap(
                    rowBmp,
                    D2D1::RectF(iconLeft, midY - kRowIconSz * 0.5f, iconLeft + kRowIconSz, midY + kRowIconSz * 0.5f),
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
            const float textLeft = iconLeft + kRowIconSz + 8.0f;

            float rightLimit = (isHov && !w.isTrayOnly) ? (cr.left - 4.0f) : (rr.right - 8.0f);
            if (hasBadge) {
                std::wstring pillTxt;
                float pillW = 20.0f;
                if (badge.count > 0) {
                    pillTxt = badge.count > 99 ? L"99+" : std::to_wstring(badge.count);
                    pillW = badge.count > 99 ? 30.0f : (badge.count > 9 ? 24.0f : 18.0f);
                } else {
                    pillTxt = L"新消息";
                    pillW = 42.0f;
                }
                const D2D1_RECT_F pillRc = D2D1::RectF(rightLimit - pillW, midY - 9.0f, rightLimit, midY + 9.0f);
                brush->SetColor(appleRed);
                rt->FillRoundedRectangle(D2D1::RoundedRect(pillRc, 9.0f, 9.0f), brush.Get());
                brush->SetColor(D2D1::ColorF(1, 1, 1, 1));
                if (fontUnreadPill) {
                    rt->DrawTextW(pillTxt.c_str(), static_cast<UINT32>(pillTxt.size()), fontUnreadPill.Get(), pillRc, brush.Get());
                }
                rightLimit = pillRc.left - 6.0f;
            }
            if (!hasBadge && (w.isTrayOnly || w.minimized)) {
                const wchar_t* tagText = w.isTrayOnly ? L"后台" : L"最小化";
                const UINT32 tagLen = w.isTrayOnly ? 2u : 3u;
                const float tagW = w.isTrayOnly ? 32.0f : 40.0f;
                const D2D1_RECT_F tagRc = D2D1::RectF(rightLimit - tagW, midY - 9.0f, rightLimit, midY + 9.0f);
                brush->SetColor(isDark ? ColorFromRgba(255, 255, 255, 0.10f) : ColorFromRgba(15, 23, 42, 0.06f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(tagRc, 5.0f, 5.0f), brush.Get());
                brush->SetColor(muted);
                rt->DrawTextW(tagText, tagLen, fontTag.Get(), tagRc, brush.Get());
                rightLimit = tagRc.left - 6.0f;
            }

            const bool hasAlias = !w.customAlias.empty();
            const std::wstring& displayLabel = hasAlias ? w.customAlias : w.title;
            IDWriteTextFormat* fmt = (hasAlias || hasBadge) ? fontRowBold.Get() : fontRow.Get();

            float labelRight = rightLimit;
            if (hasAlias && rightLimit - textLeft > 56.0f && ctx && ctx->DWriteFactory() && fmt) {
                const float chipW = 28.0f;
                ComPtr<IDWriteTextLayout> lay;
                float measW = 0.0f;
                if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                        displayLabel.c_str(), static_cast<UINT32>(displayLabel.size()),
                        fmt, (std::max)(24.0f, rightLimit - textLeft - chipW - 5.0f), 22.0f, &lay)) && lay) {
                    DWRITE_TEXT_METRICS tm{};
                    lay->GetMetrics(&tm);
                    measW = tm.widthIncludingTrailingWhitespace;
                }
                const float chipLeft = (std::min)(rightLimit - chipW, textLeft + measW + 5.0f);
                const D2D1_RECT_F chipRc = D2D1::RectF(chipLeft, midY - 8.0f, chipLeft + chipW, midY + 8.0f);
                brush->SetColor(isDark ? ColorFromRgba(96, 165, 250, 0.22f) : ColorFromRgba(0, 122, 255, 0.12f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(chipRc, 4.0f, 4.0f), brush.Get());
                brush->SetColor(isDark ? ColorFromRgba(147, 197, 253, 1.0f) : ColorFromRgba(0, 102, 220, 1.0f));
                rt->DrawTextW(L"备注", 2, fontTag.Get(), chipRc, brush.Get());
                labelRight = chipLeft - 4.0f;
            }

            brush->SetColor((!hasAlias && !hasBadge && (w.minimized || w.isTrayOnly))
                ? (isDark ? ColorFromRgba(248, 250, 252, 0.66f) : ColorFromRgba(15, 23, 42, 0.62f))
                : fg);
            const D2D1_RECT_F titleRc = hasBadge
                ? D2D1::RectF(textLeft, rr.top + 3.0f, (std::max)(textLeft + 10.0f, labelRight), rr.top + 25.0f)
                : D2D1::RectF(textLeft, rr.top, (std::max)(textLeft + 10.0f, labelRight), rr.bottom);
            rt->DrawTextW(displayLabel.c_str(), static_cast<UINT32>(displayLabel.size()), fmt,
                          titleRc, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

            if (hasBadge && fontPreview) {
                std::wstring prev;
                if (!badge.lastSender.empty() && !badge.lastBody.empty()) {
                    prev = badge.lastSender + L"：" + badge.lastBody;
                } else if (!badge.lastBody.empty()) {
                    prev = badge.lastBody;
                } else if (!badge.lastSender.empty()) {
                    prev = badge.lastSender;
                } else {
                    prev = L"有新未读消息";
                }
                for (auto& ch : prev) {
                    if (ch == L'\r' || ch == L'\n') ch = L' ';
                }
                brush->SetColor(isDark ? ColorFromRgba(252, 165, 165, 0.88f) : ColorFromRgba(185, 28, 28, 0.82f));
                rt->DrawTextW(prev.c_str(), static_cast<UINT32>(prev.size()), fontPreview.Get(),
                              D2D1::RectF(textLeft, rr.top + 23.0f, rr.right - 10.0f, rr.bottom - 3.0f),
                              brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            if (isHov && !w.isTrayOnly) {
                if (hoverClose) {
                    brush->SetColor(ColorFromRgba(255, 59, 48, isDark ? 0.28f : 0.16f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(cr, 6.0f, 6.0f), brush.Get());
                    brush->SetColor(ColorFromRgba(220, 38, 38, 1.0f));
                } else {
                    brush->SetColor(muted);
                }
                rt->DrawTextW(L"×", 1, fontClose.Get(), cr, brush.Get());
            }
        }

        // 5. Subtle footer hint (showAliasHint = true)
        const float footSepY = std::round(footerRect.top - 1.0f) + 0.5f;
        brush->SetColor(sepCol);
        rt->DrawLine(D2D1::Point2F(cardRect.left + kPad + 4.0f, footSepY),
                     D2D1::Point2F(cardRect.right - kPad - 4.0f, footSepY), brush.Get(), 0.8f);
        brush->SetColor(muted);
        rt->DrawTextW(L"右键任意一行可自定义备注名", 13, fontHint.Get(), footerRect, brush.Get());

        surface.EndDrawAndPresent(updateWindow);
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<WindowSwitcherPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<WindowSwitcherPopup*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return TRUE;
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        const float scale = self->surface.Scale() > 0.0f ? self->surface.Scale() : 1.0f;
        switch (msg) {
            case WM_MOUSEMOVE: {
                if (!self->trackingLeave) {
                    TRACKMOUSEEVENT tme{};
                    tme.cbSize = sizeof(tme);
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = hwnd;
                    TrackMouseEvent(&tme);
                    self->trackingLeave = true;
                }
                if (!self->mouseInside) {
                    self->mouseInside = true;
                    if (self->onMouseEnter) self->onMouseEnter();
                }
                const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
                const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
                const bool hNew = HitRectF(self->newBtnRect, dx, dy);
                int hRow = -1;
                bool hClose = false;
                for (size_t i = 0; i < self->rowRects.size(); ++i) {
                    if (HitRectF(self->rowRects[i], dx, dy)) {
                        hRow = static_cast<int>(i);
                        hClose = HitRectF(self->closeRects[i], dx, dy);
                        break;
                    }
                }
                if (hNew != self->hoverNewBtn || hRow != self->hoverRow || hClose != self->hoverClose) {
                    self->hoverNewBtn = hNew;
                    self->hoverRow = hRow;
                    self->hoverClose = hClose;
                    self->Render(true);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                self->trackingLeave = false;
                self->mouseInside = false;
                self->hoverNewBtn = false;
                self->hoverRow = -1;
                self->hoverClose = false;
                self->Render(true);
                if (self->onMouseLeave) self->onMouseLeave();
                return 0;
            case WM_RBUTTONUP: {
                const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
                const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
                for (size_t i = 0; i < self->rowRects.size() && i < self->windows.size(); ++i) {
                    if (HitRectF(self->rowRects[i], dx, dy)) {
                        auto cb = self->onRequestRenameRow;
                        if (cb) cb(i);
                        return 0;
                    }
                }
                return 0;
            }
            case WM_LBUTTONDOWN: {
                const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
                const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
                if (HitRectF(self->newBtnRect, dx, dy)) {
                    auto cb = self->onNewWindow;
                    self->Hide();
                    if (self->onDismiss) self->onDismiss();
                    if (cb) cb();
                    return 0;
                }
                for (size_t i = 0; i < self->rowRects.size() && i < self->windows.size(); ++i) {
                    if (!HitRectF(self->rowRects[i], dx, dy)) continue;
                    HWND targetHwnd = self->windows[i].hwnd;
                    if (!self->windows[i].isTrayOnly && HitRectF(self->closeRects[i], dx, dy)) {
                        AppLauncher::CloseWindowGracefully(targetHwnd);
                        self->windows.erase(self->windows.begin() + static_cast<ptrdiff_t>(i));
                        self->hoverRow = -1;
                        self->hoverClose = false;
                        if (self->windows.size() < 2) {
                            self->Hide();
                            if (self->onDismiss) self->onDismiss();
                        } else {
                            self->ComputeLayout();
                            self->Render(true);
                        }
                        return 0;
                    }
                    const AppWindowInfo chosen = self->windows[i];
                    auto actCb = self->onRowActivated;
                    self->Hide();
                    if (self->onDismiss) self->onDismiss();
                    if (actCb) actCb(chosen);
                    if (chosen.isTrayOnly) {
                        SystemStatus::Instance().WakeTrayEntry(
                            chosen.trayOwnerHwnd, chosen.pid, chosen.trayUid,
                            chosen.trayCallbackMsg, chosen.trayVersion);
                    } else {
                        AppLauncher::FocusWindow(chosen.hwnd);
                    }
                    return 0;
                }
                return 0;
            }
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void ShowAt(
        D2DContext& d2d,
        HINSTANCE hInst,
        HWND owner,
        bool dark,
        const std::string& slotId,
        const std::wstring& fallbackIconPath,
        const std::wstring& title,
        const std::vector<AppWindowInfo>& wins,
        const std::vector<AccountBadgeInfo>& badges,
        POINT anchorScreenPt) {
        if (wins.size() < 2) {
            Hide();
            return;
        }
        ctx = &d2d;
        hInstance = hInst;
        isDark = dark;
        appName = title;
        windows = wins;
        rowBadges = badges;
        hoverRow = -1;
        hoverClose = false;
        hoverNewBtn = false;
        ComputeLayout();

        HMONITOR mon = MonitorFromPoint(anchorScreenPt, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) {
            mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        }
        const UINT dpi = owner ? GetDpiForWindow(owner) : 96;
        const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

        const int pxW = static_cast<int>(std::ceil(winW * scale));
        const int pxH = static_cast<int>(std::ceil(winH * scale));
        const int shPad = static_cast<int>(std::round(kShadowPad * scale));
        const int margin = static_cast<int>(std::round(8.0f * scale));

        int x = anchorScreenPt.x - pxW / 2;
        x = std::clamp(x, static_cast<int>(mi.rcMonitor.left) + margin - shPad,
                       (std::max)(static_cast<int>(mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.right) - pxW - margin + shPad));
        const int y = anchorScreenPt.y - pxH + shPad;
        arrowX = static_cast<float>(anchorScreenPt.x - x) / scale;

        if (!created) {
            if (FAILED(surface.Create(
                    d2d, hInst,
                    L"DeskGridNativeV2_WindowSwitcher",
                    L"DeskGridWindowSwitcher",
                    x, y, pxW, pxH,
                    WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                    &WindowSwitcherPopup::WndProc,
                    this))) {
                return;
            }
            created = true;
        } else {
            surface.SetBounds(x, y, pxW, pxH);
        }
        surface.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));

        // Lazily rasterize per-row live tray/window icons (36x36 crisp for 18 DIP at high DPI).
        if (cachedFallbackId != slotId || !fallbackBitmap) {
            cachedFallbackId = slotId;
            fallbackBitmap.Reset();
            const IconPixels fbPx = IconLoader::LoadForDockItem(slotId, fallbackIconPath, 36);
            if (fbPx.HasVisiblePixels()) {
                fallbackBitmap = UploadPixels(fbPx);
            }
        }
        rowBitmaps.clear();
        rowBitmaps.reserve(windows.size());
        for (const auto& w : windows) {
            ComPtr<ID2D1Bitmap> bmp;
            if (w.hIcon) {
                const IconPixels px = IconLoader::LoadFromHIcon(w.hIcon, 36);
                if (px.HasVisiblePixels()) {
                    bmp = UploadPixels(px);
                }
            }
            rowBitmaps.push_back(std::move(bmp));
        }

        Render(true);
        if (!visible) {
            surface.Show(SW_SHOWNOACTIVATE);
            SetWindowPos(surface.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            visible = true;
        }
    }

    void Hide() {
        if (!visible || !created) return;
        ShowWindow(surface.Handle(), SW_HIDE);
        visible = false;
        mouseInside = false;
        trackingLeave = false;
        hoverRow = -1;
        hoverClose = false;
        hoverNewBtn = false;
        rowBitmaps.clear();
        fallbackBitmap.Reset();
        cachedFallbackId.clear();
        brush.Reset();
        surface.ReleaseTransientBuffers();
    }

    bool ContainsScreenPoint(POINT pt) const {
        if (!visible || !created || !surface.Handle()) return false;
        RECT wr{};
        if (!GetWindowRect(surface.Handle(), &wr)) return false;
        return PtInRect(&wr, pt) != FALSE;
    }
};

DockWindow::DockWindow(D2DContext& ctx)
    : ctx_(ctx) {}

DockWindow::~DockWindow() {
    Destroy();
}

LRESULT CALLBACK DockWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool DockWindow::Initialize(HINSTANCE hInstance, const AppConfig& config, bool showWindow, bool addTrayIcon) {
    Destroy();
    hInstance_ = hInstance;
    config_ = config;
    wmTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

    ApplyConfig(config_);
    DetectTheme();

    HRESULT hr = surface_.Create(
        ctx_,
        hInstance_,
        L"DeskGridNativeV2_DockWindow",
        L"DeskGrid",
        -32000,
        -32000,
        800,
        220,
        WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        &DockWindow::WndProc,
        this);
    if (FAILED(hr)) {
        Logger::Instance().Error("DockWindow surface Create failed");
        return false;
    }

    EnsureResources();
    RecomputeWindowBounds();
    UpdateDisplayRefreshRate();
    UploadIcons();

    trashEmpty_ = IconLoader::IsRecycleBinEmpty();
    runningMap_ = AppLauncher::RefreshRunningMap(items_, GetCurrentProcessId());

    // Snap initial sizes straight to resting layout (zero jump on first frame).
    const double centerX = (static_cast<double>(surface_.Width()) / surface_.Scale()) * 0.5;
    const auto divs = DividerIndices();
    const auto restSizes = magnify::LayoutSizes(
        static_cast<int>(slots_.size()),
        std::nullopt,
        centerX,
        divs,
        fittedBaseSize_,
        fittedMaxScale_,
        maxOuterSpan_);
    for (size_t i = 0; i < slots_.size() && i < restSizes.size(); ++i) {
        slots_[i].currentSize = restSizes[i];
        slots_[i].targetSize = restSizes[i];
    }

    if (addTrayIcon) {
        AddSystemTrayIcon();
    }

    RenderFrame(showWindow);

    if (showWindow) {
        RevealPrepared();
    }

    return true;
}

void DockWindow::RevealPrepared() {
    if (!surface_.Handle() || surfaceShown_) return;
    showProgress_ = 1.0;
    showVel_ = 0.0;
    surfaceShown_ = true;
    auto* dt = new DockDropTarget(this);
    if (SUCCEEDED(RegisterDragDrop(surface_.Handle(), dt))) {
        dropTarget_ = dt;
    } else {
        dt->Release();
        DragAcceptFiles(surface_.Handle(), TRUE);
    }
    RenderFrame(true);
    surface_.Show(SW_SHOWNOACTIVATE);
    SetTimer(surface_.Handle(), kTimerPoll, 1000, nullptr);
    SetTimer(surface_.Handle(), kTimerFgCheck, 100, nullptr);
}

void DockWindow::Destroy() {
    animRunning_ = false;
    HideWindowSwitcher();
    if (organizerPopup_) {
        organizerPopup_->Destroy();
        organizerPopup_.reset();
    }
    if (groupDrawerPopup_) {
        groupDrawerPopup_->Destroy();
        groupDrawerPopup_.reset();
    }
    if (folderStackPopup_) {
        folderStackPopup_->Destroy();
        folderStackPopup_.reset();
    }
    if (dragGhost_) {
        dragGhost_->Destroy();
        dragGhost_.reset();
    }
    if (windowSwitcher_) {
        windowSwitcher_->Destroy();
        windowSwitcher_.reset();
    }
    if (surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerPoll);
        KillTimer(surface_.Handle(), kTimerFgCheck);
        KillTimer(surface_.Handle(), kTimerSwitcher);
        if (dropTarget_) {
            RevokeDragDrop(surface_.Handle());
            static_cast<DockDropTarget*>(dropTarget_)->Detach();
            dropTarget_->Release();
            dropTarget_ = nullptr;
        }
    }
    surfaceShown_ = false;
    RemoveSystemTrayIcon();
    if (trayIcon_) {
        DestroyIcon(trayIcon_);
        trayIcon_ = nullptr;
    }
    ReleaseResources();
    for (auto& s : slots_) {
        s.bitmap.Reset();
        s.hasBitmap = false;
    }
    surface_.Destroy();
}

void DockWindow::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    if (!rt) return;

    if (!solidBrush_) {
        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &solidBrush_);
    }
    if (!tooltipFont_ && ctx_.DWriteFactory()) {
        ctx_.DWriteFactory()->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.5f,
            L"zh-CN",
            &tooltipFont_);
        if (tooltipFont_) {
            tooltipFont_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tooltipFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            tooltipFont_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }
    if (!fallbackFont_ && ctx_.DWriteFactory()) {
        ctx_.DWriteFactory()->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            20.0f,
            L"zh-CN",
            &fallbackFont_);
        if (fallbackFont_) {
            fallbackFont_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fallbackFont_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
}

void DockWindow::EnsureShelfGradients() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    if (!rt) return;

    if (!shelfStopsLight_) {
        const float topA = std::clamp(shelfGlassOpacity_ + 0.02f, 0.55f, 0.98f);
        const float botA = std::clamp(shelfGlassOpacity_ - 0.06f, 0.48f, 0.96f);
        D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, ColorFromRgba(255, 255, 255, topA)},
            {1.0f, ColorFromRgba(238, 243, 252, botA)},
        };
        rt->CreateGradientStopCollection(stops, 2, &shelfStopsLight_);
    }
    if (!shelfStopsDark_) {
        const float topA = std::clamp(shelfGlassOpacity_, 0.55f, 0.98f);
        const float botA = std::clamp(shelfGlassOpacity_ - 0.04f, 0.50f, 0.96f);
        D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, ColorFromRgba(52, 56, 66, topA)},
            {1.0f, ColorFromRgba(34, 37, 45, botA)},
        };
        rt->CreateGradientStopCollection(stops, 2, &shelfStopsDark_);
    }
    if (!trashStops_) {
        D2D1_GRADIENT_STOP stops[3] = {
            {0.0f, ColorFromRgba(243, 245, 248, 0.96f)},
            {0.55f, ColorFromRgba(207, 213, 223, 0.94f)},
            {1.0f, ColorFromRgba(154, 163, 178, 0.96f)},
        };
        rt->CreateGradientStopCollection(stops, 3, &trashStops_);
    }
}

void DockWindow::ReleaseResources() {
    solidBrush_.Reset();
    tooltipFont_.Reset();
    fallbackFont_.Reset();
    shelfStopsLight_.Reset();
    shelfStopsDark_.Reset();
    trashStops_.Reset();
}

std::vector<int> DockWindow::DividerIndices() const {
    std::vector<int> divs;
    const int n = static_cast<int>(slots_.size());
    if (appStartIndex_ > 0 && appStartIndex_ < n) {
        divs.push_back(appStartIndex_);
    }
    if (groupStackStartIndex_ > appStartIndex_ && groupStackStartIndex_ < n) {
        divs.push_back(groupStackStartIndex_);
    }
    const int trashIdx = rightStackEndIndex_;
    if (trashIdx > groupStackStartIndex_ && trashIdx < n) {
        divs.push_back(trashIdx);
    }
    return divs;
}

void DockWindow::ApplyConfig(const AppConfig& config) {
    slots_.clear();
    items_.clear();
    loadedIconCount_ = 0;

    preferredIconSize_ = std::clamp(static_cast<double>(config.settings.iconSize), magnify::MIN_ICON_SIZE, 96.0);
    preferredMaxScale_ = std::clamp(config.settings.magnifyScale, 1.0, 2.2);
    maxSpanRatio_ = std::clamp(config.settings.dockMaxSpanRatio, 0.55, 0.94);
    const float nextOp = static_cast<float>(std::clamp(config.settings.dockGlassOpacity, 0.55, 0.98));
    if (std::abs(nextOp - shelfGlassOpacity_) > 0.004f) {
        shelfGlassOpacity_ = nextOp;
        shelfStopsLight_.Reset();
        shelfStopsDark_.Reset();
    }
    dockBottomOffset_ = std::clamp(static_cast<double>(config.settings.dockBottomOffset), 0.0, 96.0);

    // Zone 1 (Left customizable utility zone): user-orderable [搜索 · 收纳箱 · 设置]
    std::vector<std::string> cleanOrder;
    const std::string validTools[3] = {"spotlight", "organizer", "settings"};
    for (const auto& t : config.settings.leftToolOrder) {
        if ((t == validTools[0] || t == validTools[1] || t == validTools[2]) &&
            std::find(cleanOrder.begin(), cleanOrder.end(), t) == cleanOrder.end()) {
            cleanOrder.push_back(t);
        }
    }
    for (const auto& t : validTools) {
        if (std::find(cleanOrder.begin(), cleanOrder.end(), t) == cleanOrder.end()) {
            cleanOrder.push_back(t);
        }
    }
    config_.settings.leftToolOrder = cleanOrder;

    for (const auto& key : cleanOrder) {
        SlotState ts;
        if (key == "spotlight") {
            ts.id = "__spotlight__";
            ts.displayName = L"搜索";
            ts.isSpotlight = true;
            ts.target.id = "__spotlight__";
        } else if (key == "organizer") {
            ts.id = "__organizer__";
            ts.displayName = L"收纳箱";
            ts.isOrganizer = true;
            ts.target.id = "__organizer__";
        } else {
            ts.id = "__settings__";
            ts.displayName = L"设置";
            ts.isSettings = true;
            ts.target.id = "__settings__";
        }
        slots_.push_back(std::move(ts));
    }

    // Zone 2 (Middle user-managed applications ONLY; folders & documents route into the single blue Folder Hub!)
    auto isHubItem = [](const DockItem& it) -> bool {
        if (it.id == "explorer") return false;
        if (it.type == "folder" || it.type == "file") return true;
        return !ResolveFolderTargetPath(AppLauncher::Utf8ToWide(it.path)).empty();
    };
    appStartIndex_ = static_cast<int>(slots_.size());
    std::vector<std::wstring> dockPaths;
    dockPaths.reserve(config_.items.size() * 2);
    for (size_t ci = 0; ci < config_.items.size(); ++ci) {
        const auto& it = config_.items[ci];
        if (isHubItem(it)) continue;
        SlotState slot;
        slot.id = it.id;
        slot.displayName = AppLauncher::Utf8ToWide(it.name);
        slot.configItemIdx = static_cast<int>(ci);
        slot.target.id = it.id;
        slot.target.launchPath = AppLauncher::Utf8ToWide(it.path);
        dockPaths.push_back(slot.target.launchPath);
        if (it.id != "explorer") {
            slot.target.launchPath = IconLoader::ResolveExistingOrFallbackPath(slot.target.launchPath);
            dockPaths.push_back(slot.target.launchPath);
            const std::wstring resolved = IconLoader::ResolveShortcutTarget(slot.target.launchPath);
            if (!resolved.empty()) {
                slot.target.resolvedExePath = resolved;
                slot.target.exeBaseNameLower = AppLauncher::LowerBaseName(resolved);
            } else {
                slot.target.exeBaseNameLower = AppLauncher::LowerBaseName(slot.target.launchPath);
            }
        }
        items_.push_back(slot.target);
        slots_.push_back(std::move(slot));
    }
    DesktopOrganizer::Instance().SyncPinnedStates(dockPaths);
    appEndIndex_ = static_cast<int>(slots_.size());

    // Zone 3 (Multi-Stack pinned Organizer groups & single classic-blue Folder Hub, freely reorderable)
    groupStackStartIndex_ = static_cast<int>(slots_.size());
    const auto pinnedGroups = DesktopOrganizer::Instance().DockPinnedGroups();
    std::vector<std::string> availTokens;
    for (const auto& gName : pinnedGroups) {
        if (!gName.empty()) {
            availTokens.push_back("group:" + gName);
        }
    }
    availTokens.push_back("__folder_hub__");

    std::vector<std::string> cleanRightOrder;
    for (const auto& tok : config.settings.rightStackOrder) {
        if (std::find(availTokens.begin(), availTokens.end(), tok) != availTokens.end() &&
            std::find(cleanRightOrder.begin(), cleanRightOrder.end(), tok) == cleanRightOrder.end()) {
            cleanRightOrder.push_back(tok);
        }
    }
    for (const auto& gName : pinnedGroups) {
        if (gName.empty()) continue;
        const std::string tok = "group:" + gName;
        if (std::find(cleanRightOrder.begin(), cleanRightOrder.end(), tok) == cleanRightOrder.end()) {
            cleanRightOrder.push_back(tok);
        }
    }
    if (std::find(cleanRightOrder.begin(), cleanRightOrder.end(), "__folder_hub__") == cleanRightOrder.end()) {
        cleanRightOrder.push_back("__folder_hub__");
    }
    config_.settings.rightStackOrder = cleanRightOrder;

    folderHubIndex_ = groupStackStartIndex_;
    for (const auto& tok : cleanRightOrder) {
        if (tok == "__folder_hub__") {
            folderHubIndex_ = static_cast<int>(slots_.size());
            SlotState hub;
            hub.id = "__folder_hub__";
            hub.displayName = L"文件夹";
            hub.isFolderHub = true;
            hub.target.id = "__folder_hub__";
            slots_.push_back(std::move(hub));
        } else if (tok.rfind("group:", 0) == 0) {
            const std::string gName = tok.substr(6);
            SlotState gs;
            gs.id = "__group_stack__" + gName;
            gs.groupName = gName;
            gs.displayName = AppLauncher::Utf8ToWide(gName);
            gs.isGroupStack = true;
            gs.target.id = gs.id;
            slots_.push_back(std::move(gs));
        }
    }
    rightStackEndIndex_ = static_cast<int>(slots_.size());

    // Zone 4 (Right): 回收站
    SlotState trash;
    trash.id = "__trash__";
    trash.displayName = L"回收站";
    trash.isTrash = true;
    trash.target.id = "__trash__";
    slots_.push_back(std::move(trash));
}

void DockWindow::DetectTheme() {
    if (themeOverrideSet_) {
        isDark_ = themeOverrideDark_;
        return;
    }
    if (config_.settings.theme == "dark") {
        isDark_ = true;
    } else if (config_.settings.theme == "light") {
        isDark_ = false;
    } else {
        isDark_ = ReadSystemPrefersDark();
    }
}

void DockWindow::RecomputeWindowBounds() {
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }

    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));

    const double monDipW = static_cast<double>(mi.rcMonitor.right - mi.rcMonitor.left) / scale;
    const double monDipH = static_cast<double>(mi.rcMonitor.bottom - mi.rcMonitor.top) / scale;
    maxOuterSpan_ = monDipW * maxSpanRatio_;
    hoverOuterSpan_ = (std::max)(maxOuterSpan_, monDipW - 24.0);

    const auto divs = DividerIndices();

    const auto fitted = magnify::FitDockMetrics(
        static_cast<int>(slots_.size()),
        preferredIconSize_,
        preferredMaxScale_,
        maxOuterSpan_,
        divs,
        hoverOuterSpan_);
    fittedBaseSize_ = fitted.baseSize;
    fittedMaxScale_ = fitted.maxScale;

    const double maxIconH = fittedBaseSize_ * fittedMaxScale_ + 14.0;
    const double winDipW = (std::min)(monDipW, (std::max)(kMinWindowWidthDip, hoverOuterSpan_ + kShadowSide * 2.0));
    const double winDipH = kTooltipReserve + maxIconH + kShelfPadV * 2.0 + kDotReserve + dockBottomOffset_ + kShadowBottom;

    const int winPxW = static_cast<int>(std::ceil(winDipW * scale));
    const int winPxH = static_cast<int>(std::ceil(winDipH * scale));
    const int winPxX = mi.rcMonitor.left + static_cast<int>(std::round(((monDipW - winDipW) * 0.5) * scale));
    const int winPxY = mi.rcMonitor.bottom - winPxH;

    // Ensure window never exceeds monitor height.
    const int clampedH = (std::min)(winPxH, static_cast<int>(std::round(monDipH * scale)));
    surface_.SetBounds(winPxX, winPxY, winPxW, clampedH);
}

void DockWindow::UploadBitmapForSlot(SlotState& slot, const IconPixels& pixels) {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    if (!rt || !pixels.HasVisiblePixels()) return;

    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    ComPtr<ID2D1Bitmap> bmp;
    const HRESULT hr = rt->CreateBitmap(
        D2D1::SizeU(static_cast<UINT32>(pixels.width), static_cast<UINT32>(pixels.height)),
        pixels.bgra.data(),
        static_cast<UINT32>(pixels.width * 4),
        &props,
        &bmp);
    if (SUCCEEDED(hr) && bmp) {
        slot.bitmap = std::move(bmp);
        slot.hasBitmap = true;
    }
}

void DockWindow::UploadIcons() {
    loadedIconCount_ = 0;
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int peakPx = std::clamp(
        static_cast<int>(std::ceil(fittedBaseSize_ * fittedMaxScale_ * scale)),
        64,
        160);
    for (auto& slot : slots_) {
        slot.bitmap.Reset();
        slot.hasBitmap = false;
        slot.groupThumbs.clear();
        if (slot.isGroupStack) {
            ID2D1DCRenderTarget* rt = surface_.RenderTarget();
            if (rt) {
                const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f,
                    96.0f);
                const auto& entries = DesktopOrganizer::Instance().Entries();
                for (const auto& e : entries) {
                    if (slot.groupThumbs.size() >= 4) break;
                    if (e.category != OrganizeCategory::App || e.customGroup != slot.groupName) continue;
                    const IconPixels px = IconLoader::LoadFromPath(e.archivedPath, 64);
                    if (!px.HasVisiblePixels()) continue;
                    ComPtr<ID2D1Bitmap> bmp;
                    if (SUCCEEDED(rt->CreateBitmap(
                            D2D1::SizeU(static_cast<UINT32>(px.width), static_cast<UINT32>(px.height)),
                            px.bgra.data(),
                            static_cast<UINT32>(px.width * 4),
                            &props,
                            &bmp)) && bmp) {
                        slot.groupThumbs.push_back(std::move(bmp));
                    }
                }
            }
            continue;
        }
        if (IsSystemSlot(slot)) continue; // custom vector-rendered macOS icons

        const IconPixels px = IconLoader::LoadForDockItem(slot.id, slot.target.launchPath, peakPx);
        UploadBitmapForSlot(slot, px);
        if (slot.hasBitmap) {
            ++loadedIconCount_;
        }
    }
}

void DockWindow::ReloadConfig(const AppConfig& config) {
    const bool prevAutoHide = config_.settings.autoHide;
    const bool visualChanged =
        (config.settings.iconSize != config_.settings.iconSize ||
         std::abs(config.settings.magnifyScale - config_.settings.magnifyScale) > 0.001 ||
         config.settings.dockBottomOffset != config_.settings.dockBottomOffset ||
         std::abs(config.settings.dockGlassOpacity - config_.settings.dockGlassOpacity) > 0.004 ||
         std::abs(config.settings.dockMaxSpanRatio - config_.settings.dockMaxSpanRatio) > 0.004 ||
         config.settings.theme != config_.settings.theme);

    bool itemsChanged = (&config == &config_) ||
                        (config.items.size() != config_.items.size()) ||
                        (config.settings.leftToolOrder != config_.settings.leftToolOrder) ||
                        (config.settings.rightStackOrder != config_.settings.rightStackOrder);
    if (!itemsChanged) {
        for (size_t i = 0; i < config.items.size(); ++i) {
            if (config.items[i].id != config_.items[i].id ||
                config.items[i].path != config_.items[i].path ||
                config.items[i].name != config_.items[i].name) {
                itemsChanged = true;
                break;
            }
        }
    }

    config_ = config;
    if (itemsChanged) {
        ApplyConfig(config_);
        DetectTheme();
        RecomputeWindowBounds();
        UploadIcons();
        trashEmpty_ = IconLoader::IsRecycleBinEmpty();
        runningMap_ = AppLauncher::RefreshRunningMap(items_, GetCurrentProcessId());
    } else {
        preferredIconSize_ = std::clamp(static_cast<double>(config_.settings.iconSize), magnify::MIN_ICON_SIZE, 96.0);
        preferredMaxScale_ = std::clamp(config_.settings.magnifyScale, 1.0, 2.2);
        maxSpanRatio_ = std::clamp(config_.settings.dockMaxSpanRatio, 0.55, 0.94);
        const float nextOp = static_cast<float>(std::clamp(config_.settings.dockGlassOpacity, 0.55, 0.98));
        if (std::abs(nextOp - shelfGlassOpacity_) > 0.004f) {
            shelfGlassOpacity_ = nextOp;
            shelfStopsLight_.Reset();
            shelfStopsDark_.Reset();
        }
        dockBottomOffset_ = std::clamp(static_cast<double>(config_.settings.dockBottomOffset), 0.0, 96.0);
        DetectTheme();
        RecomputeWindowBounds();
    }
    mouseDipX_.reset();
    hoveredIndex_ = -1;

    const double centerX = (static_cast<double>(surface_.Width()) / surface_.Scale()) * 0.5;
    const auto divs = DividerIndices();
    const auto restSizes = magnify::LayoutSizes(
        static_cast<int>(slots_.size()),
        std::nullopt,
        centerX,
        divs,
        fittedBaseSize_,
        fittedMaxScale_,
        maxOuterSpan_);
    for (size_t i = 0; i < slots_.size() && i < restSizes.size(); ++i) {
        slots_[i].currentSize = restSizes[i];
        slots_[i].targetSize = restSizes[i];
    }
    if (!config_.settings.autoHide) {
        autoHideRevealed_ = false;
        autoHideHoldUntil_ = 0;
        autoHideEdgeSince_ = 0;
    } else if (prevAutoHide && visualChanged) {
        autoHideRevealed_ = true;
        autoHideHoldUntil_ = (std::max)(autoHideHoldUntil_, GetTickCount64() + 1800ULL);
    } else if (!prevAutoHide && config_.settings.autoHide) {
        autoHideRevealed_ = false;
        autoHideHoldUntil_ = 0;
    }
    OnForegroundCheckTick();
    RenderFrame(true);
}

void DockWindow::SetDarkTheme(bool isDark) {
    themeOverrideSet_ = true;
    themeOverrideDark_ = isDark;
    if (organizerPopup_) {
        organizerPopup_->UpdateTheme(isDark_);
    }
    if (groupDrawerPopup_) {
        groupDrawerPopup_->UpdateTheme(isDark_);
    }
    if (folderStackPopup_) {
        folderStackPopup_->UpdateTheme(isDark_);
    }
    DetectTheme();
    RenderFrame(!hiddenByFullscreen_);
}

void DockWindow::ShowAndRaise() {
    if (!surface_.Handle()) return;
    hiddenByFullscreen_ = false;
    showProgress_ = 1.0;
    showVel_ = 0.0;
    surfaceShown_ = true;
    surface_.Show(SW_SHOWNOACTIVATE);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RenderFrame(true);
}

void DockWindow::ToggleRevealByHotkey() {
    if (!surface_.Handle()) return;
    if (manualRevealActive_ && !hiddenByFullscreen_) {
        manualRevealActive_ = false;
        manualRevealUntil_ = 0;
        OnForegroundCheckTick();
        return;
    }

    manualRevealActive_ = true;
    manualRevealUntil_ = GetTickCount64() + 5000;
    hiddenByFullscreen_ = false;
    if (!surfaceShown_) {
        surface_.Show(SW_SHOWNOACTIVATE);
        surfaceShown_ = true;
    }
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (showProgress_ < 0.05) {
        showVel_ = 1.8; // Crisp upward spring pop-in impulse!
    }
    forceRedraw_ = true;
    animRunning_ = true;
    RenderFrame(true);
}

bool DockWindow::IsScreenPointOnTrash(POINT screenPt) const {
    if (!surface_.Handle() || hiddenByFullscreen_ || showProgress_ < 0.5) return false;
    POINT clientPt = screenPt;
    ScreenToClient(surface_.Handle(), &clientPt);
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int idx = HitTestSlot(static_cast<double>(clientPt.x) / scale,
                                static_cast<double>(clientPt.y) / scale);
    return (idx >= 0 && idx < static_cast<int>(slots_.size()) && slots_[static_cast<size_t>(idx)].isTrash);
}

DockDropZone DockWindow::ClassifyDropZone(POINT screenPt, int* outInsertIdx) const {
    if (outInsertIdx) *outInsertIdx = -1;
    if (!surface_.Handle() || hiddenByFullscreen_ || showProgress_ < 0.5) return DockDropZone::None;
    POINT clientPt = screenPt;
    ScreenToClient(surface_.Handle(), &clientPt);
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double dipX = static_cast<double>(clientPt.x) / scale;
    const double dipY = static_cast<double>(clientPt.y) / scale;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const double winDipH = static_cast<double>(surface_.Height()) / scale;
    const double shelfBottom = winDipH - dockBottomOffset_ - kShadowBottom;
    const double shelfTop = shelfBottom - (fittedBaseSize_ + kShelfPadV * 2.0 + kDotReserve);

    const auto divs = DividerIndices();
    std::vector<double> curSizes;
    curSizes.reserve(slots_.size());
    for (const auto& s : slots_) curSizes.push_back(s.currentSize);
    const auto centers = magnify::CentersFromSizes(curSizes, winDipW * 0.5, divs);

    auto computeInsertIdx = [&]() -> int {
        int idx = 0;
        for (int i = appStartIndex_; i < appEndIndex_ && i < static_cast<int>(centers.size()); ++i) {
            if (dipX >= centers[static_cast<size_t>(i)]) ++idx;
        }
        return std::clamp(idx, 0, (std::max)(0, appEndIndex_ - appStartIndex_));
    };

    const int idx = HitTestSlot(dipX, dipY);
    if (idx >= 0 && idx < static_cast<int>(slots_.size())) {
        if (slots_[static_cast<size_t>(idx)].isTrash) return DockDropZone::Trash;
        if (slots_[static_cast<size_t>(idx)].isOrganizer) return DockDropZone::Organizer;
        if (slots_[static_cast<size_t>(idx)].isFolderHub) return DockDropZone::FolderHub;
        if (!slots_[static_cast<size_t>(idx)].isSettings && !slots_[static_cast<size_t>(idx)].isSpotlight) {
            if (outInsertIdx) *outInsertIdx = computeInsertIdx();
            return DockDropZone::AppZone;
        }
    }
    const double outerSpan = magnify::DockOuterSpan(curSizes, divs);
    const double extraLeft = winDipW * 0.5 - outerSpan * 0.5 - 24.0;
    const double extraRight = winDipW * 0.5 + outerSpan * 0.5 + 24.0;
    if (dipX >= extraLeft && dipX <= extraRight && dipY >= shelfTop - 20.0 && dipY <= shelfBottom + 10.0) {
        if (outInsertIdx) *outInsertIdx = computeInsertIdx();
        return DockDropZone::AppZone;
    }
    return DockDropZone::None;
}

void DockWindow::SetDropZoneHover(DockDropZone zone, int insertIdx) {
    const bool t = (zone == DockDropZone::Trash);
    const bool o = (zone == DockDropZone::Organizer);
    const bool f = (zone == DockDropZone::FolderHub);
    const bool a = (zone == DockDropZone::AppZone);
    const int effIdx = a ? insertIdx : -1;
    if (zone != DockDropZone::None) {
        autoHideRevealed_ = true;
        autoHideHoldUntil_ = (std::max)(autoHideHoldUntil_, GetTickCount64() + 1200ULL);
    }
    if (f) {
        if (surface_.Handle() && (!folderStackPopup_ || !folderStackPopup_->IsVisible()) && !folderHubDragHover_) {
            SetTimer(surface_.Handle(), kTimerSpringFolder, 350, nullptr);
        }
    } else if (surface_.Handle() && folderHubDragHover_) {
        KillTimer(surface_.Handle(), kTimerSpringFolder);
    }
    if (trashDragHover_ != t || organizerDragHover_ != o || folderHubDragHover_ != f || dockZoneDragHover_ != a || externalDragInsertIdx_ != effIdx) {
        trashDragHover_ = t;
        organizerDragHover_ = o;
        folderHubDragHover_ = f;
        dockZoneDragHover_ = a;
        externalDragInsertIdx_ = effIdx;
        forceRedraw_ = true;
        animRunning_ = true;
        RenderFrame(true);
    }
}

void DockWindow::SetTrashDragHover(bool hovering) {
    SetDropZoneHover(hovering ? DockDropZone::Trash : DockDropZone::None);
}

bool DockWindow::IsInSelfOleDrag() const {
    return inSelfOleDrag_ || (folderStackPopup_ && folderStackPopup_->IsInSelfOleDrag());
}

void DockWindow::OpenFolderHubPopup(bool toggleIfVisible) {
    if (folderHubIndex_ < 0 || folderHubIndex_ >= static_cast<int>(slots_.size())) return;
    if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
        groupDrawerPopup_->Hide();
    }
    DesktopOrganizer::Instance().EnsureFilesSubdirMigrated(config_.settings.organizeStorageDir);
    if (!folderStackPopup_) {
        folderStackPopup_ = std::make_unique<FolderStackPopup>(ctx_);
    }
    if (!toggleIfVisible && folderStackPopup_->IsVisible()) {
        return;
    }
    const RECT shelf = ComputeDockShelfScreenRect();
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const auto divs = DividerIndices();
    std::vector<double> curSizes;
    curSizes.reserve(slots_.size());
    for (const auto& st : slots_) curSizes.push_back(st.currentSize);
    const auto centers = magnify::CentersFromSizes(curSizes, winDipW * 0.5, divs);
    POINT anchor{static_cast<LONG>(std::lround(centers[static_cast<size_t>(folderHubIndex_)] * scale)), 0};
    ClientToScreen(surface_.Handle(), &anchor);
    anchor.y = shelf.top;

    FolderStackCallbacks fCbs;
    fCbs.getPinnedItems = [this]() {
        std::vector<HubPinnedItem> out;
        for (const auto& it : config_.items) {
            if (it.id == "explorer") continue;
            const std::wstring wp = AppLauncher::Utf8ToWide(it.path);
            const std::wstring dir = ResolveFolderTargetPath(wp);
            if (it.type == "folder" || it.type == "file" || !dir.empty()) {
                out.push_back({it.id, AppLauncher::Utf8ToWide(it.name), wp, dir, !dir.empty() || it.type == "folder"});
            }
        }
        return out;
    };
    fCbs.onRemovePinnedItem = [this](const std::string& pinnedId) {
        config_.items.erase(
            std::remove_if(config_.items.begin(), config_.items.end(),
                           [&](const DockItem& it) { return it.id == pinnedId; }),
            config_.items.end());
        SaveNativeConfig();
    };
    fCbs.onRenamePinnedItem = [this](const std::string& pinnedId, const std::wstring& newName) {
        for (auto& it : config_.items) {
            if (it.id == pinnedId) {
                it.name = AppLauncher::WideToUtf8(newName);
                SaveNativeConfig();
                break;
            }
        }
    };
    fCbs.onEntriesChanged = [this]() {
        if (organizerPopup_ && organizerPopup_->IsVisible()) organizerPopup_->RefreshEntries(true);
        RenderFrame(true);
    };
    fCbs.getStorageDir = [this]() {
        return DesktopOrganizer::ResolveFilesStorageDir(config_.settings.organizeStorageDir).wstring();
    };
    fCbs.onDropFiles = [this](const std::vector<std::wstring>& paths) {
        HandleDroppedFilesOnFolderHub(paths);
    };

    folderStackPopup_->ToggleOrShowHub(hInstance_, anchor, isDark_, std::move(fCbs));
    RenderFrame(true);
}

void DockWindow::HandleDroppedFilesOnOrganizer(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    int archivedApps = 0;
    int archivedHub = 0;
    for (const auto& p : paths) {
        OrganizedEntry entry;
        if (DesktopOrganizer::Instance().ArchiveSinglePath(
                p, config_.settings.organizeStorageDir, /*pinToDock=*/false, entry)) {
            if (entry.category == OrganizeCategory::App) ++archivedApps;
            else ++archivedHub;
        }
    }
    if (archivedApps > 0 || archivedHub > 0) {
        if (organizerPopup_ && organizerPopup_->IsVisible()) {
            organizerPopup_->RefreshEntries(true);
        }
        if (folderStackPopup_ && folderStackPopup_->IsVisible()) {
            folderStackPopup_->RefreshIfVisible();
        }
        for (auto& s : slots_) {
            if (archivedApps > 0 && s.isOrganizer) s.bounceVel = -6.8;
            if (archivedHub > 0 && s.isFolderHub) s.bounceVel = -6.8;
        }
        forceRedraw_ = true;
        animRunning_ = true;
        RenderFrame(true);
    }
}

void DockWindow::HandleDroppedFilesOnFolderHub(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    bool configChanged = false;
    bool orgChanged = false;
    for (const auto& p : paths) {
        if (DesktopOrganizer::IsPathOnDesktop(p)) {
            OrganizedEntry entry;
            if (DesktopOrganizer::Instance().ArchiveSinglePath(
                    p, config_.settings.organizeStorageDir, /*pinToDock=*/false, entry)) {
                orgChanged = true;
                continue;
            }
        }
        const std::wstring resolvedDir = ResolveFolderTargetPath(p);
        const bool isDir = !resolvedDir.empty();
        std::filesystem::path fp(p);
        std::wstring displayName = isDir ? fp.filename().wstring() : fp.stem().wstring();
        const bool alreadyPinned = std::any_of(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
            return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), p.c_str()) == 0;
        });
        if (!alreadyPinned) {
            DockItem item;
            item.id = (isDir ? "folder_" : "file_") + std::to_string(GetTickCount64() & 0xFFFFFF) + "_" + std::to_string(config_.items.size());
            item.type = isDir ? "folder" : "file";
            item.name = AppLauncher::WideToUtf8(displayName);
            item.path = AppLauncher::WideToUtf8(p);
            config_.items.push_back(std::move(item));
            configChanged = true;
        }
    }
    if (configChanged) {
        SaveNativeConfig();
    }
    if (orgChanged && organizerPopup_ && organizerPopup_->IsVisible()) {
        organizerPopup_->RefreshEntries(true);
    }
    if (folderStackPopup_ && folderStackPopup_->IsVisible()) {
        folderStackPopup_->RefreshIfVisible();
    }
    for (auto& s : slots_) {
        if (s.isFolderHub) { s.bounceVel = -6.8; break; }
    }
    forceRedraw_ = true;
    animRunning_ = true;
    RenderFrame(true);
}

void DockWindow::HandleDroppedFilesOnDock(const std::vector<std::wstring>& paths, int insertIdx) {
    if (paths.empty()) return;
    std::vector<std::wstring> hubPaths;
    bool changed = false;
    int appCount = (std::max)(0, appEndIndex_ - appStartIndex_);
    int insertAppPos = (insertIdx >= 0) ? std::clamp(insertIdx, 0, appCount) : appCount;
    for (const auto& p : paths) {
        const std::wstring resolvedDir = ResolveFolderTargetPath(p);
        const bool isDir = !resolvedDir.empty();
        const auto cat = DesktopOrganizer::ClassifyPath(p);
        // Route ALL folders and documents cleanly into the single blue Folder Hub!
        if (isDir || cat != OrganizeCategory::App) {
            hubPaths.push_back(p);
            continue;
        }
        std::wstring finalPath = p;
        std::wstring displayName;
        if (DesktopOrganizer::IsPathOnDesktop(p)) {
            OrganizedEntry entry;
            if (DesktopOrganizer::Instance().ArchiveSinglePath(
                    p, config_.settings.organizeStorageDir, /*pinToDock=*/true, entry)) {
                finalPath = entry.archivedPath;
                displayName = entry.displayName;
            }
        } else if (DesktopOrganizer::Instance().FindByArchivedPath(p)) {
            DesktopOrganizer::Instance().SetPinnedStateForPath(p, true);
        }
        if (displayName.empty()) {
            std::filesystem::path fp(finalPath);
            displayName = fp.stem().wstring();
        }
        const std::string utf8Path = AppLauncher::WideToUtf8(finalPath);
        const bool alreadyPinned = std::any_of(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
            return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), finalPath.c_str()) == 0;
        });
        if (!alreadyPinned) {
            DockItem item;
            item.id = "custom_" + std::to_string(GetTickCount64() & 0xFFFFFF) + "_" + std::to_string(config_.items.size());
            item.type = "app";
            item.name = AppLauncher::WideToUtf8(displayName);
            item.path = utf8Path;
            int rawPos = static_cast<int>(config_.items.size());
            if (insertAppPos < appCount) {
                const int slotIdx = appStartIndex_ + insertAppPos;
                if (slotIdx >= appStartIndex_ && slotIdx < appEndIndex_ && slots_[static_cast<size_t>(slotIdx)].configItemIdx >= 0) {
                    rawPos = slots_[static_cast<size_t>(slotIdx)].configItemIdx;
                }
            }
            rawPos = std::clamp(rawPos, 0, static_cast<int>(config_.items.size()));
            config_.items.insert(config_.items.begin() + rawPos, std::move(item));
            ++insertAppPos;
            changed = true;
        }
    }
    if (!hubPaths.empty()) {
        HandleDroppedFilesOnFolderHub(hubPaths);
    }
    if (changed) {
        SaveNativeConfig();
        ReloadConfig(config_);
        if (organizerPopup_ && organizerPopup_->IsVisible()) {
            organizerPopup_->RefreshEntries(true);
        }
    }
}

void DockWindow::OpenGroupDrawerPopup(int slotIdx) {
    if (!surface_.Handle() || slotIdx < 0 || slotIdx >= static_cast<int>(slots_.size())) return;
    const auto& slot = slots_[static_cast<size_t>(slotIdx)];
    if (!slot.isGroupStack) return;
    if (!groupDrawerPopup_) {
        groupDrawerPopup_ = std::make_unique<GroupDrawerPopup>(ctx_);
    }
    const RECT shelf = ComputeDockShelfScreenRect();
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const auto divs = DividerIndices();
    std::vector<double> curSizes;
    curSizes.reserve(slots_.size());
    for (const auto& st : slots_) curSizes.push_back(st.currentSize);
    const auto centers = magnify::CentersFromSizes(curSizes, winDipW * 0.5, divs);
    POINT anchor{static_cast<LONG>(std::lround(centers[static_cast<size_t>(slotIdx)] * scale)), 0};
    ClientToScreen(surface_.Handle(), &anchor);
    anchor.y = shelf.top;

    GroupDrawerCallbacks gCbs;
    gCbs.onLaunchEntry = [](const OrganizedEntry& e) {
        ShellExecuteW(nullptr, L"open", e.archivedPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    };
    gCbs.onPinToDock = [this](const OrganizedEntry& e) {
        const bool exists = std::any_of(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
            return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), e.archivedPath.c_str()) == 0;
        });
        if (!exists) {
            DockItem item;
            item.id = "org_" + e.id;
            item.type = "app";
            item.name = AppLauncher::WideToUtf8(e.displayName);
            item.path = AppLauncher::WideToUtf8(e.archivedPath);
            config_.items.push_back(std::move(item));
            DesktopOrganizer::Instance().SetPinnedStateForPath(e.archivedPath, true);
            SaveNativeConfig();
            ReloadConfig(config_);
            if (organizerPopup_ && organizerPopup_->IsVisible()) {
                organizerPopup_->RefreshEntries(true);
            }
        }
    };
    gCbs.onRestoreSingle = [this](const std::string& id) {
        std::wstring archivedPath;
        if (const auto* found = DesktopOrganizer::Instance().FindById(id)) {
            archivedPath = found->archivedPath;
        }
        if (DesktopOrganizer::Instance().RestoreEntryById(id, std::nullopt)) {
            bool cfgChanged = false;
            if (!archivedPath.empty()) {
                const size_t before = config_.items.size();
                config_.items.erase(std::remove_if(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
                    return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), archivedPath.c_str()) == 0;
                }), config_.items.end());
                cfgChanged = (config_.items.size() != before);
            }
            if (cfgChanged) {
                SaveNativeConfig();
            }
            ReloadConfig(config_);
            if (organizerPopup_ && organizerPopup_->IsVisible()) {
                organizerPopup_->RefreshEntries(true);
            }
        }
    };
    gCbs.onOpenOrganizer = [this](const std::string& gName) {
        ToggleOrganizerPopup(gName);
    };
    gCbs.onEntriesChanged = [this]() {
        ReloadConfig(config_);
        if (organizerPopup_ && organizerPopup_->IsVisible()) {
            organizerPopup_->RefreshEntries(true);
        }
    };

    if (folderStackPopup_ && folderStackPopup_->IsVisible()) {
        folderStackPopup_->Hide();
    }
    groupDrawerPopup_->ToggleOrShowGroup(hInstance_, surface_.Handle(), anchor, isDark_, slot.groupName, std::move(gCbs));
    forceRedraw_ = true;
    RenderFrame(true);
}

void DockWindow::ToggleOrganizerPopup(const std::string& initialGroup) {
    if (!surface_.Handle()) return;
    if (!organizerPopup_) {
        organizerPopup_ = std::make_unique<OrganizerPopup>(ctx_);
    }
    const RECT shelf = ComputeDockShelfScreenRect();
    POINT anchor{(shelf.left + shelf.right) / 2, shelf.top};
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const auto divs = DividerIndices();
    std::vector<double> curSizes;
    curSizes.reserve(slots_.size());
    for (const auto& s : slots_) curSizes.push_back(s.currentSize);
    const auto centers = magnify::CentersFromSizes(curSizes, winDipW * 0.5, divs);
    for (size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].isOrganizer) {
            POINT cp{static_cast<LONG>(std::round(centers[i] * scale)), 0};
            ClientToScreen(surface_.Handle(), &cp);
            anchor.x = cp.x;
            break;
        }
    }

    OrganizerPopupCallbacks cbs;
    cbs.onOrganizeAll = [this]() {
        if (DesktopOrganizer::Instance().OrganizeDesktopAll(config_.settings.organizeStorageDir) > 0) {
            PinSnapshotEntries();
            if (organizerPopup_ && organizerPopup_->IsVisible()) {
                organizerPopup_->RefreshEntries(true);
            }
            forceRedraw_ = true;
            RenderFrame(true);
        }
    };
    cbs.onRestoreAll = [this]() {
        const auto entries = DesktopOrganizer::Instance().Entries();
        if (DesktopOrganizer::Instance().RestoreAllToDesktop() > 0) {
            DesktopOrganizer::Instance().SetRestoreOrganizedOnStartup(false);
            if (PurgeOrganizedItems(entries)) {
                ReloadConfig(config_);
            } else {
                forceRedraw_ = true;
                RenderFrame(true);
            }
        }
    };
    cbs.onPinToDock = [this](const OrganizedEntry& e) {
        const bool exists = std::any_of(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
            return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), e.archivedPath.c_str()) == 0;
        });
        if (!exists) {
            DockItem item;
            item.id = "org_" + e.id;
            item.type = "app";
            item.name = AppLauncher::WideToUtf8(e.displayName);
            item.path = AppLauncher::WideToUtf8(e.archivedPath);
            config_.items.push_back(std::move(item));
            DesktopOrganizer::Instance().SetPinnedStateForPath(e.archivedPath, true);
            SaveNativeConfig();
            ReloadConfig(config_);
        }
    };
    cbs.onRestoreSingle = [this](const std::string& id, std::optional<POINT> dropPt) {
        std::wstring archivedPath;
        if (const auto* found = DesktopOrganizer::Instance().FindById(id)) {
            archivedPath = found->archivedPath;
        }
        if (DesktopOrganizer::Instance().RestoreEntryById(id, dropPt)) {
            bool cfgChanged = false;
            if (!archivedPath.empty()) {
                const size_t before = config_.items.size();
                config_.items.erase(std::remove_if(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
                    return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), archivedPath.c_str()) == 0;
                }), config_.items.end());
                cfgChanged = (config_.items.size() != before);
            }
            if (cfgChanged) {
                SaveNativeConfig();
                ReloadConfig(config_);
            } else {
                forceRedraw_ = true;
                RenderFrame(true);
            }
        }
    };
    cbs.onLaunchEntry = [](const OrganizedEntry& e) {
        ShellExecuteW(nullptr, L"open", e.archivedPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    };
    cbs.isScreenPointOnDock = [this](POINT sp) {
        return ClassifyDropZone(sp) == DockDropZone::AppZone;
    };
    cbs.onPinnedGroupsChanged = [this]() {
        ReloadConfig(config_);
        if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
            groupDrawerPopup_->RefreshIfVisible();
        }
    };
    cbs.onClosed = [this]() {
        forceRedraw_ = true;
        RenderFrame(true);
    };

    organizerPopup_->ToggleAt(hInstance_, surface_.Handle(), anchor, isDark_, std::move(cbs), initialGroup);
}

void DockWindow::HandleDroppedFilesOnTrash(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    if (AppLauncher::MoveFilesToRecycleBin(surface_.Handle(), paths)) {
        trashEmpty_ = IconLoader::IsRecycleBinEmpty();
        trashDropAnim_ = 1.0;
        if (!slots_.empty() && slots_.back().isTrash) {
            slots_.back().bounceVel = -7.5;
        }
        forceRedraw_ = true;
        animRunning_ = true;
        RenderFrame(true);
    }
}

void DockWindow::SetPreviewRunningStatesForRender(int activeIndex, int minimizedIndex) {
    runningMap_.clear();
    if (activeIndex >= 0 && activeIndex < static_cast<int>(slots_.size()) && !IsSystemSlot(slots_[activeIndex])) {
        runningMap_[slots_[activeIndex].id] = RunningEntry{RunningStatus::Running, nullptr, true};
    }
    if (minimizedIndex >= 0 && minimizedIndex < static_cast<int>(slots_.size()) && !IsSystemSlot(slots_[minimizedIndex])) {
        runningMap_[slots_[minimizedIndex].id] = RunningEntry{RunningStatus::Minimized, nullptr, false};
    }
}

bool DockWindow::RenderWithHoverIndex(int hoverSlotIndex, bool updateWindow) {
    const double winDipW = static_cast<double>(surface_.Width()) / surface_.Scale();
    const double centerX = winDipW * 0.5;
    const auto divs = DividerIndices();

    if (hoverSlotIndex >= 0 && hoverSlotIndex < static_cast<int>(slots_.size())) {
        const auto rest = magnify::LayoutSizes(
            static_cast<int>(slots_.size()),
            std::nullopt,
            centerX,
            divs,
            fittedBaseSize_,
            fittedMaxScale_,
            maxOuterSpan_);
        const auto centers = magnify::CentersFromSizes(rest, centerX, divs);
        mouseDipX_ = centers[static_cast<size_t>(hoverSlotIndex)];
        hoveredIndex_ = hoverSlotIndex;
    } else {
        mouseDipX_.reset();
        hoveredIndex_ = -1;
    }

    const auto targets = magnify::LayoutSizes(
        static_cast<int>(slots_.size()),
        mouseDipX_,
        centerX,
        divs,
        fittedBaseSize_,
        fittedMaxScale_,
        maxOuterSpan_);
    for (size_t i = 0; i < slots_.size() && i < targets.size(); ++i) {
        slots_[i].currentSize = targets[i];
        slots_[i].targetSize = targets[i];
    }
    return RenderFrame(updateWindow);
}

bool DockWindow::IsCursorInActiveDockRect(double& outDipX, double& outDipY) const {
    if (!surface_.Handle()) return false;
    POINT pt{};
    if (!GetCursorPos(&pt)) return false;
    ScreenToClient(surface_.Handle(), &pt);

    const float scale = surface_.Scale();
    const double dipX = static_cast<double>(pt.x) / scale;
    const double dipY = static_cast<double>(pt.y) / scale;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const double winDipH = static_cast<double>(surface_.Height()) / scale;

    const auto divs = DividerIndices();
    std::vector<double> curSizes;
    curSizes.reserve(slots_.size());
    for (const auto& s : slots_) curSizes.push_back(s.currentSize);
    const double outerSpan = magnify::DockOuterSpan(curSizes, divs);

    const double shelfLeft = winDipW * 0.5 - outerSpan * 0.5 - 14.0;
    const double shelfRight = winDipW * 0.5 + outerSpan * 0.5 + 14.0;
    const double shelfBottom = winDipH - dockBottomOffset_ - kShadowBottom;
    // Active hover band covers both the dock shelf and the magnified top edge (gap-proof!).
    const double activeTop = shelfBottom - kDotReserve - kShelfPadV - fittedBaseSize_ * fittedMaxScale_ - 14.0;

    outDipX = dipX;
    outDipY = dipY;
    return (dipX >= shelfLeft && dipX <= shelfRight && dipY >= activeTop && dipY <= shelfBottom + 8.0);
}

void DockWindow::UpdateTargetsAndStartAnim() {
    const double winDipW = static_cast<double>(surface_.Width()) / surface_.Scale();
    const double centerX = winDipW * 0.5;
    const auto divs = DividerIndices();

    const auto targets = magnify::LayoutSizes(
        static_cast<int>(slots_.size()),
        mouseDipX_,
        centerX,
        divs,
        fittedBaseSize_,
        fittedMaxScale_,
        maxOuterSpan_);

    for (size_t i = 0; i < slots_.size() && i < targets.size(); ++i) {
        slots_[i].targetSize = targets[i];
    }

    if (mouseDipX_.has_value()) {
        std::vector<double> curSizes;
        curSizes.reserve(slots_.size());
        for (const auto& s : slots_) curSizes.push_back(s.currentSize);
        hoveredIndex_ = magnify::NearestIndex(curSizes, *mouseDipX_, centerX, divs);
    } else {
        hoveredIndex_ = -1;
    }

    animRunning_ = true;
}

int DockWindow::ComputeBaseRefreshDivisor(double displayHz, double maxCapHz) {
    if (displayHz <= 0.0 || maxCapHz <= 0.0) return 1;
    if (displayHz <= maxCapHz + 0.5) return 1;
    return static_cast<int>(std::ceil(displayHz / maxCapHz));
}

double DockWindow::ComputeEffectiveHz(double displayHz, int divisor) {
    if (displayHz <= 0.0) return 60.0;
    return displayHz / static_cast<double>((std::max)(1, divisor));
}

void DockWindow::UpdateDisplayRefreshRate() {
    double detectedHz = 0.0;
    HMONITOR mon = MonitorFromWindow(surface_.Handle(), MONITOR_DEFAULTTOPRIMARY);
    if (mon) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) {
                detectedHz = static_cast<double>(dm.dmDisplayFrequency);
            }
        }
    }

    double composeHz = 0.0;
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateCompose.uiDenominator > 0) {
        composeHz = static_cast<double>(ti.rateCompose.uiNumerator) /
                    static_cast<double>(ti.rateCompose.uiDenominator);
        if (detectedHz <= 1.0 && ti.rateRefresh.uiDenominator > 0) {
            detectedHz = static_cast<double>(ti.rateRefresh.uiNumerator) /
                         static_cast<double>(ti.rateRefresh.uiDenominator);
        }
    }

    displayHz_ = (detectedHz >= 24.0 && detectedHz <= 1000.0) ? detectedHz : 60.0;
    dwmComposeHz_ = (composeHz >= 24.0 && composeHz <= 1000.0) ? composeHz : displayHz_;
    baseDivisor_ = ComputeBaseRefreshDivisor(displayHz_, kMaxTargetHz);
    dynamicDivisor_ = baseDivisor_;
    useDwmFlush_ = (composeHz >= 24.0 && std::abs(dwmComposeHz_ - displayHz_) <= 2.0);
    emaRenderMs_ = 0.0;
    overloadStreak_ = 0;
    recoverStreak_ = 0;
}

void DockWindow::ReportRenderDurationMs(double renderMs) {
    if (renderMs <= 0.0 || renderMs > 200.0) return;
    emaRenderMs_ = (emaRenderMs_ <= 0.0) ? renderMs : (emaRenderMs_ * 0.78 + renderMs * 0.22);

    const double effectiveHz = TargetRefreshHz();
    const double budgetMs = 1000.0 / (std::max)(1.0, effectiveHz);

    // If actual render consistently takes > 72% of current frame budget, step down cleanly (never below ~60 Hz).
    if (emaRenderMs_ > budgetMs * 0.72) {
        recoverStreak_ = 0;
        ++overloadStreak_;
        if (overloadStreak_ >= 6) {
            const double nextHz = ComputeEffectiveHz(displayHz_, dynamicDivisor_ + 1);
            if (nextHz >= 55.0) {
                ++dynamicDivisor_;
            }
            overloadStreak_ = 0;
        }
        return;
    }

    overloadStreak_ = 0;
    if (dynamicDivisor_ > baseDivisor_) {
        const double higherHz = ComputeEffectiveHz(displayHz_, dynamicDivisor_ - 1);
        const double higherBudgetMs = 1000.0 / (std::max)(1.0, higherHz);
        if (emaRenderMs_ < higherBudgetMs * 0.40) {
            ++recoverStreak_;
            if (recoverStreak_ >= 30) {
                --dynamicDivisor_;
                recoverStreak_ = 0;
            }
        } else {
            recoverStreak_ = 0;
        }
    } else {
        recoverStreak_ = 0;
    }
}

void DockWindow::SaveNativeConfig() {
    ConfigStore::SaveToPath(ConfigStore::DefaultNativeBackupConfigPath(), config_);
}

bool DockWindow::PurgeOrganizedItems(const std::vector<OrganizedEntry>& entries) {
    auto norm = [](std::wstring s) {
        for (auto& ch : s) {
            if (ch == L'/') ch = L'\\';
            ch = static_cast<wchar_t>(towlower(ch));
        }
        return s;
    };
    std::error_code ec;
    const size_t before = config_.items.size();
    config_.items.erase(std::remove_if(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
        const std::wstring ip = norm(AppLauncher::Utf8ToWide(it.path));
        for (const auto& e : entries) {
            if (it.id == "org_" + e.id) return true;
            if (!e.archivedPath.empty() && ip == norm(e.archivedPath)) return true;
        }
        if (it.id.rfind("org_", 0) == 0 && !ip.empty() && !std::filesystem::exists(ip, ec)) return true;
        return false;
    }), config_.items.end());
    const bool changed = config_.items.size() != before;
    if (changed) SaveNativeConfig();
    return changed;
}

void DockWindow::PinSnapshotEntries() {
    const auto ids = DesktopOrganizer::Instance().TakeSnapshotPinnedIds();
    bool changed = false;
    for (const auto& id : ids) {
        const auto* e = DesktopOrganizer::Instance().FindById(id);
        if (!e) continue;
        const bool exists = std::any_of(config_.items.begin(), config_.items.end(), [&](const DockItem& it) {
            return _wcsicmp(AppLauncher::Utf8ToWide(it.path).c_str(), e->archivedPath.c_str()) == 0;
        });
        if (exists) continue;
        DockItem item;
        item.id = "org_" + e->id;
        item.type = "app";
        item.name = AppLauncher::WideToUtf8(e->displayName);
        item.path = AppLauncher::WideToUtf8(e->archivedPath);
        config_.items.push_back(std::move(item));
        changed = true;
    }
    if (changed) {
        SaveNativeConfig();
        ReloadConfig(config_);
    }
}

void DockWindow::StepFrame(double dtSeconds) {
    if (!animRunning_ || slots_.empty()) return;
    const double dt = std::clamp(dtSeconds, 0.001, 0.05);

    // Always sample real cursor position so 1000Hz mice & gaps between magnified icons never glitch!
    if (hoverSuppressedUntilMove_) {
        POINT curPt{};
        if (GetCursorPos(&curPt)) {
            if (std::abs(curPt.x - hoverSuppressCursorPt_.x) + std::abs(curPt.y - hoverSuppressCursorPt_.y) >= 6) {
                hoverSuppressedUntilMove_ = false;
            }
        }
    }

    double dipX = 0.0;
    double dipY = 0.0;
    const bool inActive = !hiddenByFullscreen_ && showProgress_ > 0.35 && !draggingSlot_ && !hoverSuppressedUntilMove_ && IsCursorInActiveDockRect(dipX, dipY);

    const std::optional<double> prevMouse = mouseDipX_;
    const int prevHover = hoveredIndex_;

    if (draggingSlot_ || hiddenByFullscreen_) {
        mouseDipX_.reset();
    } else if (inActive) {
        mouseDipX_ = dipX;
    } else {
        mouseDipX_.reset();
    }

    const double winDipW = static_cast<double>(surface_.Width()) / surface_.Scale();
    const double centerX = winDipW * 0.5;
    const auto divs = DividerIndices();

    auto targets = magnify::LayoutSizes(
        static_cast<int>(slots_.size()),
        mouseDipX_,
        centerX,
        divs,
        fittedBaseSize_,
        fittedMaxScale_,
        hoverOuterSpan_);

    if (draggingSlot_ && dragSlotIndex_ >= 0 && dragSlotIndex_ < static_cast<int>(targets.size())) {
        for (size_t i = 0; i < targets.size(); ++i) {
            targets[i] = fittedBaseSize_;
        }
        targets[static_cast<size_t>(dragSlotIndex_)] = fittedBaseSize_ * fittedMaxScale_;
    } else if (trashDragHover_ && !slots_.empty() && slots_.back().isTrash) {
        targets.back() = fittedBaseSize_ * 1.45;
    }

    // Time-independent exponential smoothing: identical silky feel at 60/144/200 Hz!
    const double smoothAlpha = 1.0 - std::exp(-dt * 28.0);
    const double glideAlpha = 1.0 - std::exp(-dt * 22.0); // Medium magnetic glide
    const double springStep = dt * 60.0;

    bool sizesMoving = false;
    bool bounceMoving = false;
    bool glideMoving = false;
    bool showMoving = false;
    bool trashAnimMoving = false;
    bool visualChanged = forceRedraw_;
    forceRedraw_ = false;

    if (trashDragHover_) {
        trashHoverPhase_ += dt;
        visualChanged = true;
    } else {
        trashHoverPhase_ = 0.0;
    }

    if (trashDropAnim_ > 0.0) {
        trashDropAnim_ = (std::max)(0.0, trashDropAnim_ - dt / 0.78);
        trashAnimMoving = (trashDropAnim_ > 0.0);
        visualChanged = true;
    }

    // Smooth spring pop-up when showing / crisp slide-down when hiding.
    const double targetShow = hiddenByFullscreen_ ? 0.0 : 1.0;
    if (targetShow > 0.5) {
        const double sDiff = targetShow - showProgress_;
        if (std::abs(sDiff) < 0.004 && std::abs(showVel_) < 0.02) {
            if (showProgress_ != 1.0) {
                showProgress_ = 1.0;
                visualChanged = true;
            }
            showVel_ = 0.0;
        } else {
            const double accel = sDiff * 280.0 - showVel_ * 24.0;
            showVel_ += accel * dt;
            showProgress_ = std::clamp(showProgress_ + showVel_ * dt, 0.0, 1.08);
            showMoving = true;
            visualChanged = true;
        }
    } else {
        showVel_ = 0.0;
        if (showProgress_ <= 0.008) {
            if (showProgress_ != 0.0) {
                showProgress_ = 0.0;
                visualChanged = true;
            }
            if (hiddenByFullscreen_ && surfaceShown_) {
                RenderFrame(true);
                surface_.Hide();
                surfaceShown_ = false;
                visualChanged = false;
            }
        } else {
            const double hideAlpha = 1.0 - std::exp(-dt * 22.0);
            showProgress_ += (0.0 - showProgress_) * hideAlpha;
            showMoving = true;
            visualChanged = true;
        }
    }

    for (size_t i = 0; i < slots_.size() && i < targets.size(); ++i) {
        auto& s = slots_[i];
        s.targetSize = targets[i];
        const double diff = s.targetSize - s.currentSize;
        if (std::abs(diff) < 0.08) {
            if (s.currentSize != s.targetSize) {
                s.currentSize = s.targetSize;
                visualChanged = true;
            }
        } else {
            s.currentSize += diff * smoothAlpha;
            sizesMoving = true;
            visualChanged = true;
        }

        if (std::abs(s.bounceOffset) > 0.12 || std::abs(s.bounceVel) > 0.12) {
            const double damping = std::pow(0.72, springStep);
            const double springF = -s.bounceOffset * 0.32 * springStep;
            s.bounceVel = (s.bounceVel + springF) * damping;
            s.bounceOffset += s.bounceVel * springStep;
            bounceMoving = true;
            visualChanged = true;
        } else if (s.bounceOffset != 0.0 || s.bounceVel != 0.0) {
            s.bounceOffset = 0.0;
            s.bounceVel = 0.0;
            visualChanged = true;
        }

        if (std::abs(s.visualOffsetX) < 0.15) {
            if (s.visualOffsetX != 0.0) {
                s.visualOffsetX = 0.0;
                visualChanged = true;
            }
        } else {
            s.visualOffsetX += (0.0 - s.visualOffsetX) * glideAlpha;
            glideMoving = true;
            visualChanged = true;
        }

        const double targetLift = (draggingSlot_ && static_cast<int>(i) == dragSlotIndex_) ? -12.0 : 0.0;
        const double liftDiff = targetLift - s.liftOffset;
        if (std::abs(liftDiff) < 0.12) {
            if (s.liftOffset != targetLift) {
                s.liftOffset = targetLift;
                visualChanged = true;
            }
        } else {
            s.liftOffset += liftDiff * glideAlpha;
            glideMoving = true;
            visualChanged = true;
        }
    }

    if (draggingSlot_) {
        hoveredIndex_ = -1;
    } else if (mouseDipX_.has_value()) {
        std::vector<double> curSizes;
        curSizes.reserve(slots_.size());
        for (const auto& s : slots_) curSizes.push_back(s.currentSize);
        hoveredIndex_ = magnify::NearestIndex(curSizes, *mouseDipX_, centerX, divs);
    } else {
        hoveredIndex_ = -1;
    }

    if (hoveredIndex_ != prevHover || hoveredIndex_ != lastRenderedHover_ ||
        prevMouse.has_value() != mouseDipX_.has_value() || draggingSlot_) {
        visualChanged = true;
    }
    if (hoveredIndex_ != prevHover) {
        UpdateWindowSwitcherForHover();
    }

    if (visualChanged && surfaceShown_) {
        const auto rt0 = std::chrono::steady_clock::now();
        RenderFrame(true);
        const auto rt1 = std::chrono::steady_clock::now();
        const double renderMs = std::chrono::duration<double, std::milli>(rt1 - rt0).count();
        ReportRenderDurationMs(renderMs);
        lastRenderedHover_ = hoveredIndex_;
    }

    // Drop back to 0% CPU blocking GetMessageW once cursor left and all motion settled!
    if (!inActive && !draggingSlot_ && !trashDragHover_ && !sizesMoving && !bounceMoving && !glideMoving && !showMoving && !trashAnimMoving) {
        animRunning_ = false;
    }
}

RECT DockWindow::ComputeDockShelfScreenRect() const {
    if (!surface_.Handle() || slots_.empty()) return RECT{0, 0, 0, 0};
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const double winDipH = static_cast<double>(surface_.Height()) / scale;

    const auto divs = DividerIndices();
    const auto restSizes = magnify::LayoutSizes(
        static_cast<int>(slots_.size()),
        std::nullopt,
        winDipW * 0.5,
        divs,
        fittedBaseSize_,
        fittedMaxScale_,
        maxOuterSpan_);
    const double outerSpan = magnify::DockOuterSpan(restSizes, divs);

    const float shelfW = static_cast<float>(outerSpan);
    const float shelfLeft = static_cast<float>((winDipW - shelfW) * 0.5);
    const float shelfH = static_cast<float>(fittedBaseSize_) + kShelfPadV * 2.0f + kDotReserve;
    const float shelfBottom = static_cast<float>(winDipH) - static_cast<float>(dockBottomOffset_) - kShadowBottom;
    const float shelfTop = shelfBottom - shelfH;

    POINT tl{
        static_cast<LONG>(std::floor(shelfLeft * scale)),
        static_cast<LONG>(std::floor(shelfTop * scale))
    };
    POINT br{
        static_cast<LONG>(std::ceil((shelfLeft + shelfW) * scale)),
        static_cast<LONG>(std::ceil(shelfBottom * scale))
    };
    ClientToScreen(surface_.Handle(), &tl);
    ClientToScreen(surface_.Handle(), &br);
    return RECT{tl.x, tl.y, br.x, br.y};
}

void DockWindow::OnForegroundCheckTick() {
    if (!surface_.Handle() || draggingSlot_) return;
    const ForegroundHideMode mode = AppLauncher::QueryForegroundHideMode(surface_.Handle());
    if (!config_.settings.autoHide && mode == ForegroundHideMode::SelfWindow) {
        return; // Keep current state when DeskGrid's own popups/modals are active.
    }

    const ULONGLONG now = GetTickCount64();
    bool shouldHideDock = false;
    bool shouldHideMenuBar = menuBarHiddenByFs_;
    if (mode != ForegroundHideMode::SelfWindow) {
        shouldHideMenuBar = (mode == ForegroundHideMode::TrueFullscreen);
    }

    if (config_.settings.autoHide) {
        HMONITOR mon = MonitorFromWindow(surface_.Handle(), MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) {
            mi.rcMonitor = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        }
        const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
        const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

        POINT curPt{};
        GetCursorPos(&curPt);
        const bool lbtnDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        const int edgeBandPx = static_cast<int>(std::ceil((lbtnDown ? 8.0f : 3.0f) * scale));
        const bool inBottomEdge =
            (curPt.x >= mi.rcMonitor.left && curPt.x <= mi.rcMonitor.right &&
             curPt.y >= mi.rcMonitor.bottom - edgeBandPx);

        if (inBottomEdge) {
            if (autoHideEdgeSince_ == 0) autoHideEdgeSince_ = now;
        } else {
            autoHideEdgeSince_ = 0;
        }
        const ULONGLONG requiredDwellMs = lbtnDown ? 70ULL : 180ULL;
        const bool edgeDwellReady =
            inBottomEdge && (autoHideEdgeSince_ > 0) && (now - autoHideEdgeSince_ >= requiredDwellMs);

        double dx = 0.0, dy = 0.0;
        const RECT shelfRc = ComputeDockShelfScreenRect();
        const int padX = static_cast<int>(std::ceil(16.0f * scale));
        const int padTop = static_cast<int>(std::ceil(12.0f * scale));
        const bool inShelfCorridor =
            (curPt.x >= shelfRc.left - padX && curPt.x <= shelfRc.right + padX &&
             curPt.y >= shelfRc.top - padTop && curPt.y <= mi.rcMonitor.bottom);
        const bool onDockArea =
            !hiddenByFullscreen_ && (IsCursorInActiveDockRect(dx, dy) || inShelfCorridor);
        const bool dragHoverAny =
            trashDragHover_ || organizerDragHover_ || folderHubDragHover_ || dockZoneDragHover_;
        const bool hubVisible =
            (folderStackPopup_ && folderStackPopup_->IsVisible()) ||
            (groupDrawerPopup_ && groupDrawerPopup_->IsVisible());
        const bool busyUi =
            (windowSwitcher_ && windowSwitcher_->ContainsScreenPoint(curPt)) ||
            (organizerPopup_ && organizerPopup_->IsVisible()) ||
            hubVisible || trayMenuOpen_ || dragHoverAny;

        const bool adjustingSettings = (isAdjustingSettings_ && isAdjustingSettings_());

        if (edgeDwellReady || adjustingSettings || dragHoverAny || hubVisible) {
            autoHideRevealed_ = true;
            const ULONGLONG holdMs = adjustingSettings ? 1500ULL : (dragHoverAny ? 1200ULL : 700ULL);
            autoHideHoldUntil_ = (std::max)(autoHideHoldUntil_, now + holdMs);
        } else if (autoHideRevealed_ && (onDockArea || busyUi)) {
            autoHideHoldUntil_ = (std::max)(autoHideHoldUntil_, now + 450);
        } else if (autoHideRevealed_ && now >= autoHideHoldUntil_) {
            autoHideRevealed_ = false;
        }
        shouldHideDock = !autoHideRevealed_;
    } else {
        shouldHideDock =
            (mode == ForegroundHideMode::Maximized || mode == ForegroundHideMode::TrueFullscreen);
    }

    if (manualRevealActive_) {
        double dx = 0.0, dy = 0.0;
        POINT curPt{};
        GetCursorPos(&curPt);
        const bool onDock = IsCursorInActiveDockRect(dx, dy);
        const bool onSwitcher = (windowSwitcher_ && windowSwitcher_->ContainsScreenPoint(curPt));
        if (onDock || onSwitcher) {
            manualRevealUntil_ = (std::max)(manualRevealUntil_, now + 1500);
        }
        if (now < manualRevealUntil_) {
            shouldHideDock = false;
        } else {
            manualRevealActive_ = false;
            manualRevealUntil_ = 0;
        }
    }

    if (shouldHideDock != hiddenByFullscreen_) {
        hiddenByFullscreen_ = shouldHideDock;
        if (hiddenByFullscreen_) {
            HideWindowSwitcher();
            mouseDipX_.reset();
            hoveredIndex_ = -1;
            forceRedraw_ = true;
            animRunning_ = true;
        } else {
            if (!surfaceShown_) {
                surface_.Show(SW_SHOWNOACTIVATE);
                SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                surfaceShown_ = true;
            }
            if (showProgress_ < 0.05) {
                showVel_ = 1.8; // Crisp upward spring pop-in impulse!
            }
            forceRedraw_ = true;
            animRunning_ = true;
        }
    }

    if (shouldHideMenuBar != menuBarHiddenByFs_) {
        menuBarHiddenByFs_ = shouldHideMenuBar;
        if (onFullscreenChanged_) {
            onFullscreenChanged_(menuBarHiddenByFs_);
        }
    }

    if (!config_.settings.autoHide && !hiddenByFullscreen_ && showProgress_ > 0.5 && mode == ForegroundHideMode::Normal) {
        const RECT shelfRc = ComputeDockShelfScreenRect();
        AppLauncher::KeepForegroundWindowAboveDock(surface_.Handle(), shelfRc);
    }
}

void DockWindow::OnPollTick() {
    TaskbarShield::Instance().GuardTick();
    OnForegroundCheckTick();

    const bool newTrashEmpty = IconLoader::IsRecycleBinEmpty();
    auto nextMap = AppLauncher::RefreshRunningMap(items_, GetCurrentProcessId());

    // Merge tray-resident app instances (multi-account QQ, WeChat, QQMusic, etc.) so
    // social apps show every logged-in account whether visible, minimized, or hidden in tray.
    auto cleanFirstLine = [](const std::wstring& s) {
        std::wstring out;
        size_t start = 0;
        while (start < s.size()) {
            const size_t end = s.find_first_of(L"\r\n", start);
            std::wstring seg = (end == std::wstring::npos) ? s.substr(start) : s.substr(start, end - start);
            for (auto& ch : seg) {
                if (ch == L'\t') ch = L' ';
            }
            std::wstring compact;
            compact.reserve(seg.size());
            for (wchar_t ch : seg) {
                if (ch == L' ' && (compact.empty() || compact.back() == L' ')) continue;
                compact.push_back(ch);
            }
            while (!compact.empty() && compact.back() == L' ') compact.pop_back();
            if (!compact.empty()) {
                out = std::move(compact);
                break;
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return out;
    };
    const auto trayList = SystemStatus::Instance().ListTrayIcons(false, false);
    for (const auto& t : items_) {
        if (t.id == "explorer" || t.id == "__trash__") continue;
        std::wstring friendlyName = t.exeBaseNameLower;
        for (const auto& sl : slots_) {
            if (sl.id == t.id && !sl.displayName.empty()) {
                friendlyName = sl.displayName;
                break;
            }
        }
        const auto trayMatches = SystemStatus::Instance().FindAllTrayIconsForExe(
            trayList, t.resolvedExePath, t.exeBaseNameLower);
        for (const auto& tm : trayMatches) {
            std::wstring tip = cleanFirstLine(!tm.tooltip.empty() ? tm.tooltip : tm.label);
            if (tip.empty() && tm.ownerHwnd && IsWindow(tm.ownerHwnd)) {
                wchar_t ownerTitle[256]{};
                const int oLen = GetWindowTextW(tm.ownerHwnd, ownerTitle, static_cast<int>(std::size(ownerTitle)));
                if (oLen > 0) {
                    tip = cleanFirstLine(std::wstring(ownerTitle, static_cast<size_t>(oLen)));
                }
            }
            auto itMap = nextMap.find(t.id);
            bool matchedVisiblePid = false;
            if (itMap != nextMap.end()) {
                for (auto& w : itMap->second.windows) {
                    if (!w.isTrayOnly && w.pid != 0 && w.pid == tm.ownerPid) {
                        matchedVisiblePid = true;
                        if (tm.hIcon) {
                            w.hIcon = tm.hIcon; // Prefer live tray icon (shows unread changes!).
                        }
                        const bool genericTitle =
                            (w.title.size() <= 4 ||
                             _wcsicmp(w.title.c_str(), t.exeBaseNameLower.c_str()) == 0 ||
                             _wcsicmp(w.title.c_str(), L"QQ") == 0 ||
                             _wcsicmp(w.title.c_str(), L"微信") == 0);
                        if (genericTitle && !tip.empty() && tip.size() > w.title.size()) {
                            w.title = tip;
                        }
                        break;
                    }
                }
            }
            if (!matchedVisiblePid) {
                if (itMap == nextMap.end()) {
                    itMap = nextMap.emplace(t.id, RunningEntry{RunningStatus::Minimized, nullptr, false}).first;
                }
                AppWindowInfo info;
                info.hwnd = nullptr;
                info.pid = tm.ownerPid;
                info.title = !tip.empty() ? tip : friendlyName;
                info.minimized = true;
                info.isForeground = false;
                info.isTrayOnly = true;
                info.trayOwnerHwnd = tm.ownerHwnd;
                info.trayUid = tm.uID;
                info.trayCallbackMsg = tm.uCallbackMessage;
                info.trayVersion = tm.uVersion;
                info.hIcon = tm.hIcon;
                itMap->second.windows.push_back(std::move(info));
            }
        }

        // Disambiguate duplicate titles (e.g. two "QQ" or "微信" accounts where OS tooltip is empty/generic).
        auto itMap = nextMap.find(t.id);
        if (itMap != nextMap.end() && itMap->second.windows.size() >= 2) {
            std::unordered_map<std::wstring, int> totalCount;
            for (const auto& w : itMap->second.windows) totalCount[w.title]++;
            std::unordered_map<std::wstring, int> seen;
            for (auto& w : itMap->second.windows) {
                if (totalCount[w.title] >= 2) {
                    const int idxNum = ++seen[w.title];
                    w.title += (w.isTrayOnly ? L" · 账号 " : L" · 窗口 ") + std::to_wstring(idxNum);
                }
            }
        }

        // Assign stable order indices and resolve custom account aliases (session PID first, then persisted JSON).
        if (itMap != nextMap.end()) {
            const nlohmann::json* savedAliases = nullptr;
            for (const auto& ci : config_.items) {
                if (ci.id == t.id && ci.extra.contains("accountAliases") && ci.extra["accountAliases"].is_array()) {
                    savedAliases = &ci.extra["accountAliases"];
                    break;
                }
            }
            auto sesAppIt = sessionPidAliases_.find(t.id);
            for (size_t wi = 0; wi < itMap->second.windows.size(); ++wi) {
                auto& w = itMap->second.windows[wi];
                w.slotOrderIndex = static_cast<int>(wi);
                if (sesAppIt != sessionPidAliases_.end() && w.pid != 0) {
                    auto pidIt = sesAppIt->second.find(w.pid);
                    if (pidIt != sesAppIt->second.end()) {
                        w.customAlias = pidIt->second;
                        continue;
                    }
                }
                if (savedAliases && wi < savedAliases->size() && (*savedAliases)[wi].is_string()) {
                    w.customAlias = AppLauncher::Utf8ToWide((*savedAliases)[wi].get<std::string>());
                }
            }
        }
    }

    bool dirty = (newTrashEmpty != trashEmpty_);
    trashEmpty_ = newTrashEmpty;

    if (!dirty && nextMap.size() != runningMap_.size()) {
        dirty = true;
    } else if (!dirty) {
        for (const auto& [id, entry] : nextMap) {
            auto it = runningMap_.find(id);
            if (it == runningMap_.end() ||
                it->second.status != entry.status ||
                it->second.isForeground != entry.isForeground ||
                it->second.windows.size() != entry.windows.size()) {
                dirty = true;
                break;
            }
            for (size_t wi = 0; wi < entry.windows.size(); ++wi) {
                if (it->second.windows[wi].hwnd != entry.windows[wi].hwnd ||
                    it->second.windows[wi].pid != entry.windows[wi].pid ||
                    it->second.windows[wi].trayUid != entry.windows[wi].trayUid ||
                    it->second.windows[wi].isTrayOnly != entry.windows[wi].isTrayOnly ||
                    it->second.windows[wi].hIcon != entry.windows[wi].hIcon ||
                    it->second.windows[wi].customAlias != entry.windows[wi].customAlias ||
                    it->second.windows[wi].title != entry.windows[wi].title ||
                    it->second.windows[wi].minimized != entry.windows[wi].minimized ||
                    it->second.windows[wi].isForeground != entry.windows[wi].isForeground) {
                    dirty = true;
                    break;
                }
            }
            if (dirty) break;
        }
    }
    runningMap_ = std::move(nextMap);

    if (windowSwitcher_ && windowSwitcher_->visible &&
        switcherSlotIndex_ >= 0 && switcherSlotIndex_ < static_cast<int>(slots_.size())) {
        const auto& sl = slots_[static_cast<size_t>(switcherSlotIndex_)];
        auto it = runningMap_.find(sl.id);
        if (it == runningMap_.end() || it->second.windows.size() < 2) {
            HideWindowSwitcher();
        } else if (dirty) {
            UpdateWindowSwitcherForHover();
        }
    }

    // Strictly forbid any desktop file/icon from overlapping the Dock shelf zone.
    if (!hiddenByFullscreen_) {
        const RECT shelfRc = ComputeDockShelfScreenRect();
        AppLauncher::PushDesktopIconsOutOfRect(shelfRc);
    }

    if (dirty && !hiddenByFullscreen_) {
        RenderFrame(true);
    }
}

int DockWindow::HitTestSlot(double dipX, double dipY) const {
    const double winDipW = static_cast<double>(surface_.Width()) / surface_.Scale();
    const double winDipH = static_cast<double>(surface_.Height()) / surface_.Scale();
    const double shelfBottom = winDipH - dockBottomOffset_ - kShadowBottom;
    const double shelfTop = shelfBottom - (fittedBaseSize_ + kShelfPadV * 2.0 + kDotReserve);

    const double maxIconTop = shelfBottom - kDotReserve - kShelfPadV - fittedBaseSize_ * fittedMaxScale_ - 8.0;
    if (dipY < maxIconTop || dipY > shelfBottom + 4.0) {
        return -1;
    }

    const auto divs = DividerIndices();
    std::vector<double> curSizes;
    curSizes.reserve(slots_.size());
    for (const auto& s : slots_) curSizes.push_back(s.currentSize);

    const double outerSpan = magnify::DockOuterSpan(curSizes, divs);
    const double left = winDipW * 0.5 - outerSpan * 0.5;
    const double right = winDipW * 0.5 + outerSpan * 0.5;
    if (dipX < left - 6.0 || dipX > right + 6.0) {
        return -1;
    }
    (void)shelfTop;
    return magnify::NearestIndex(curSizes, dipX, winDipW * 0.5, divs);
}

void DockWindow::OnMouseMove(int px, int py) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double curDipX = static_cast<double>(px) / scale;
    const double curDipY = static_cast<double>(py) / scale;

    if (config_.settings.dragReorderEnabled &&
        (IsUserAppSlot(pressSlotIndex_) || IsLeftToolSlot(pressSlotIndex_) || IsRightStackSlot(pressSlotIndex_))) {
        if (!draggingSlot_ && std::abs(curDipX - pressDipX_) > 6.0) {
            HideWindowSwitcher();
            if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
                groupDrawerPopup_->Hide();
            }
            if (folderStackPopup_ && folderStackPopup_->IsVisible()) {
                folderStackPopup_->Hide();
            }
            draggingSlot_ = true;
            dragOutToDesktop_ = false;
            dragSlotIndex_ = pressSlotIndex_;
            dragCursorDipX_ = curDipX - grabOffsetDipX_;
            hoveredIndex_ = -1;
            mouseDipX_.reset();
            forceRedraw_ = true;
            animRunning_ = true;
        }
        if (draggingSlot_) {
            const double winDipH = static_cast<double>(surface_.Height()) / scale;
            const double shelfBottom = winDipH - dockBottomOffset_ - kShadowBottom;
            const double shelfTop = shelfBottom - (fittedBaseSize_ + kShelfPadV * 2.0 + kDotReserve);
            const bool canRestoreOut = (IsUserAppSlot(dragSlotIndex_) &&
                                        dragSlotIndex_ < static_cast<int>(slots_.size()) &&
                                        slots_[static_cast<size_t>(dragSlotIndex_)].id != "explorer");
            const bool wantRestore = (canRestoreOut && curDipY < shelfTop - 44.0);
            if (wantRestore) {
                const int dragIdx = dragSlotIndex_;
                const std::wstring itemPath = slots_[static_cast<size_t>(dragIdx)].target.launchPath;
                const std::wstring itemName = slots_[static_cast<size_t>(dragIdx)].displayName;
                bool isTempFile = false;
                const std::wstring dragFile = DesktopOrganizer::Instance().PrepareFileForOleDragOut(
                    itemPath, itemName, isTempFile);
                if (!dragFile.empty()) {
                    pressSlotIndex_ = -1;
                    draggingSlot_ = false;
                    dragOutToDesktop_ = false;
                    dragSlotIndex_ = -1;
                    dragOrderChanged_ = false;
                    if (dragGhost_) dragGhost_->Hide();
                    if (GetCapture() == surface_.Handle()) ReleaseCapture();

                    inSelfOleDrag_ = true;
                    forceRedraw_ = true;
                    RenderFrame(true);

                    DWORD effect = DROPEFFECT_NONE;
                    const bool dropped = DesktopOrganizer::Instance().RunOleDragMoveToShell(
                        surface_.Handle(), dragFile, &effect);
                    inSelfOleDrag_ = false;

                    std::error_code ec;
                    const bool srcMoved = !std::filesystem::exists(dragFile, ec);
                    if (dropped || srcMoved) {
                        if (!srcMoved) {
                            std::filesystem::remove_all(dragFile, ec);
                        }
                        DesktopOrganizer::Instance().RemoveEntryByArchivedPath(itemPath);
                        const int appIdx = UserAppIndex(dragIdx);
                        if (appIdx >= 0 && appIdx < static_cast<int>(config_.items.size())) {
                            config_.items.erase(config_.items.begin() + appIdx);
                            SaveNativeConfig();
                            ReloadConfig(config_);
                        }
                        if (organizerPopup_ && organizerPopup_->IsVisible()) {
                            organizerPopup_->RefreshEntries(true);
                        }
                    } else {
                        if (isTempFile) {
                            std::filesystem::remove(dragFile, ec);
                        }
                        forceRedraw_ = true;
                        animRunning_ = true;
                        RenderFrame(true);
                    }
                    return;
                }
            }
        }
        const bool draggingLeft = IsLeftToolSlot(dragSlotIndex_);
        const bool draggingRightStack = IsRightStackSlot(dragSlotIndex_);
        const int zoneStart = draggingLeft ? 0 : (draggingRightStack ? groupStackStartIndex_ : appStartIndex_);
        const int zoneEnd = draggingLeft ? appStartIndex_ : (draggingRightStack ? rightStackEndIndex_ : appEndIndex_);
        if (draggingSlot_ && (zoneEnd - zoneStart) > 1) {
            const double winDipW = static_cast<double>(surface_.Width()) / scale;
            const double centerX = winDipW * 0.5;
            const auto divs = DividerIndices();
            const auto restSizes = magnify::LayoutSizes(
                static_cast<int>(slots_.size()),
                std::nullopt,
                centerX,
                divs,
                fittedBaseSize_,
                fittedMaxScale_,
                maxOuterSpan_);
            const auto restCenters = magnify::CentersFromSizes(restSizes, centerX, divs);

            const double minX = restCenters[static_cast<size_t>(zoneStart)] - 12.0;
            const double maxX = restCenters[static_cast<size_t>(zoneEnd - 1)] + 12.0;
            dragCursorDipX_ = std::clamp(curDipX - grabOffsetDipX_, minX, maxX);

            int targetIdx = magnify::NearestIndex(restSizes, dragCursorDipX_, centerX, divs);
            targetIdx = std::clamp(targetIdx, zoneStart, zoneEnd - 1);
            if (targetIdx != dragSlotIndex_) {
                const int from = dragSlotIndex_;
                const int to = targetIdx;
                // Preserve shifted neighbors' old screen X so they glide smoothly into their new slots.
                auto moveElem = [](auto& vec, int f, int t) {
                    if (f < t) {
                        std::rotate(vec.begin() + f, vec.begin() + f + 1, vec.begin() + t + 1);
                    } else if (f > t) {
                        std::rotate(vec.begin() + t, vec.begin() + f, vec.begin() + f + 1);
                    }
                };
                const int lo = (std::min)(from, to);
                const int hi = (std::max)(from, to);
                std::vector<double> oldVisualX(static_cast<size_t>(hi - lo + 1), 0.0);
                for (int k = lo; k <= hi; ++k) {
                    oldVisualX[static_cast<size_t>(k - lo)] = restCenters[static_cast<size_t>(k)] + slots_[static_cast<size_t>(k)].visualOffsetX;
                }
                moveElem(slots_, from, to);
                if (draggingLeft) {
                    if (from >= 0 && to >= 0 &&
                        from < static_cast<int>(config_.settings.leftToolOrder.size()) &&
                        to < static_cast<int>(config_.settings.leftToolOrder.size())) {
                        moveElem(config_.settings.leftToolOrder, from, to);
                    }
                } else if (draggingRightStack) {
                    std::vector<std::string> nextRight;
                    nextRight.reserve(static_cast<size_t>((std::max)(0, rightStackEndIndex_ - groupStackStartIndex_)));
                    for (int k = groupStackStartIndex_; k < rightStackEndIndex_; ++k) {
                        const auto& s = slots_[static_cast<size_t>(k)];
                        if (s.isFolderHub) {
                            folderHubIndex_ = k;
                            nextRight.push_back("__folder_hub__");
                        } else if (s.isGroupStack && !s.groupName.empty()) {
                            nextRight.push_back("group:" + s.groupName);
                        }
                    }
                    config_.settings.rightStackOrder = std::move(nextRight);
                } else {
                    moveElem(items_, UserAppIndex(from), UserAppIndex(to));
                    // Rebuild config_.items preserving hub folder/file records!
                    std::vector<DockItem> reordered;
                    reordered.reserve(config_.items.size());
                    for (int sIdx = appStartIndex_; sIdx < appEndIndex_; ++sIdx) {
                        const int cIdx = slots_[static_cast<size_t>(sIdx)].configItemIdx;
                        if (cIdx >= 0 && static_cast<size_t>(cIdx) < config_.items.size()) {
                            reordered.push_back(config_.items[static_cast<size_t>(cIdx)]);
                        }
                    }
                    for (const auto& ci : config_.items) {
                        if (ci.type == "folder" || ci.type == "file" ||
                            (ci.id != "explorer" && !ResolveFolderTargetPath(AppLauncher::Utf8ToWide(ci.path)).empty())) {
                            reordered.push_back(ci);
                        }
                    }
                    config_.items = std::move(reordered);
                    int nextCi = 0;
                    for (int sIdx = appStartIndex_; sIdx < appEndIndex_; ++sIdx) {
                        slots_[static_cast<size_t>(sIdx)].configItemIdx = nextCi++;
                    }
                }

                // Map each displaced neighbor back to its pre-move visual position.
                for (int k = lo; k <= hi; ++k) {
                    if (k == to) continue;
                    int prevIdx = k;
                    if (from < to && k >= from && k < to) prevIdx = k + 1;
                    else if (from > to && k > to && k <= from) prevIdx = k - 1;
                    slots_[static_cast<size_t>(k)].visualOffsetX =
                        oldVisualX[static_cast<size_t>(prevIdx - lo)] - restCenters[static_cast<size_t>(k)];
                }
                dragSlotIndex_ = to;
                dragOrderChanged_ = true;
            }
            forceRedraw_ = true;
            animRunning_ = true;
            return;
        }
    }

    if (hoverSuppressedUntilMove_) {
        POINT curPt{};
        if (GetCursorPos(&curPt)) {
            if (std::abs(curPt.x - hoverSuppressCursorPt_.x) + std::abs(curPt.y - hoverSuppressCursorPt_.y) < 6) {
                return;
            }
            hoverSuppressedUntilMove_ = false;
        }
    }

    if (!trackingLeave_ && surface_.Handle()) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = surface_.Handle();
        TrackMouseEvent(&tme);
        trackingLeave_ = true;
    }

    double dipX = 0.0;
    double dipY = 0.0;
    if (IsCursorInActiveDockRect(dipX, dipY)) {
        mouseDipX_ = dipX;
        animRunning_ = true;
    } else if (mouseDipX_.has_value()) {
        mouseDipX_.reset();
        animRunning_ = true;
    }
}

void DockWindow::OnMouseLeave() {
    trackingLeave_ = false;
    if (draggingSlot_) return;
    // Ignore spurious WM_MOUSELEAVE when cursor passes through transparent gaps between magnified icon tops!
    double dipX = 0.0;
    double dipY = 0.0;
    if (IsCursorInActiveDockRect(dipX, dipY)) {
        mouseDipX_ = dipX;
        animRunning_ = true;
        return;
    }
    mouseDipX_.reset();
    hoveredIndex_ = -1;
    animRunning_ = true;
    if (windowSwitcher_ && windowSwitcher_->visible && surface_.Handle()) {
        switcherHideDeadline_ = GetTickCount64() + 180;
        SetTimer(surface_.Handle(), kTimerSwitcher, 40, nullptr);
    }
}

void DockWindow::HideWindowSwitcher() {
    if (surface_.Handle()) KillTimer(surface_.Handle(), kTimerSwitcher);
    switcherHideDeadline_ = 0;
    switcherSlotIndex_ = -1;
    if (windowSwitcher_) windowSwitcher_->Hide();
}

void DockWindow::UpdateWindowSwitcherForHover() {
    if (!config_.settings.hoverSwitcherEnabled || draggingSlot_ || hiddenByFullscreen_ || !surface_.Handle()) {
        HideWindowSwitcher();
        return;
    }
    if (hoveredIndex_ < 0 || hoveredIndex_ >= static_cast<int>(slots_.size())) {
        if (windowSwitcher_ && windowSwitcher_->visible) {
            switcherHideDeadline_ = GetTickCount64() + 180;
            SetTimer(surface_.Handle(), kTimerSwitcher, 40, nullptr);
        }
        return;
    }

    const auto& slot = slots_[static_cast<size_t>(hoveredIndex_)];
    if (IsSystemSlot(slot)) {
        HideWindowSwitcher();
        return;
    }
    auto it = runningMap_.find(slot.id);
    if (it == runningMap_.end() || it->second.windows.size() < 2) {
        HideWindowSwitcher();
        return;
    }

    if (!windowSwitcher_) {
        windowSwitcher_ = std::make_unique<WindowSwitcherPopup>();
        windowSwitcher_->onMouseEnter = [this]() {
            switcherHideDeadline_ = 0;
            if (surface_.Handle()) KillTimer(surface_.Handle(), kTimerSwitcher);
        };
        windowSwitcher_->onMouseLeave = [this]() {
            switcherHideDeadline_ = GetTickCount64() + 180;
            if (surface_.Handle()) SetTimer(surface_.Handle(), kTimerSwitcher, 40, nullptr);
        };
        windowSwitcher_->onDismiss = [this]() {
            switcherHideDeadline_ = 0;
            switcherSlotIndex_ = -1;
            if (surface_.Handle()) KillTimer(surface_.Handle(), kTimerSwitcher);
        };
    }

    const int targetSlot = hoveredIndex_;
    const std::string slotIdCopy = slot.id;
    const DockItemTarget targetCopy = slot.target;
    const std::wstring displayNameCopy = slot.displayName;
    const auto winsSnapshot = it->second.windows;
    std::vector<AccountBadgeInfo> rowBadges;
    rowBadges.reserve(winsSnapshot.size());
    for (const auto& w : winsSnapshot) {
        const std::wstring& labelOrAlias = !w.customAlias.empty() ? w.customAlias : w.title;
        rowBadges.push_back(NotificationCenter::Instance().BadgeForAccount(
            slot.target.exeBaseNameLower,
            slot.target.resolvedExePath,
            slot.target.launchPath,
            slot.displayName,
            w.pid,
            labelOrAlias));
    }
    windowSwitcher_->onNewWindow = [targetCopy]() {
        AppLauncher::LaunchNewInstance(targetCopy);
    };
    windowSwitcher_->onRowActivated = [targetCopy, displayNameCopy](const AppWindowInfo& chosen) {
        NotificationCenter::Instance().ClearBadgeForAccount(
            targetCopy.exeBaseNameLower,
            targetCopy.resolvedExePath,
            targetCopy.launchPath,
            displayNameCopy,
            chosen.pid);
    };
    windowSwitcher_->onRequestRenameRow = [this, slotIdCopy, winsSnapshot](size_t rowIdx) {
        if (rowIdx >= winsSnapshot.size()) return;
        const AppWindowInfo rowInfo = winsSnapshot[rowIdx];
        HideWindowSwitcher();
        pressSlotIndex_ = -1;
        std::wstring newAlias;
        if (ShowAccountAliasModal(ctx_, hInstance_, isDark_, rowInfo.title, rowInfo.customAlias, newAlias)) {
            while (!newAlias.empty() && newAlias.front() == L' ') newAlias.erase(newAlias.begin());
            while (!newAlias.empty() && newAlias.back() == L' ') newAlias.pop_back();
            SetAccountAlias(slotIdCopy, rowInfo.pid, rowInfo.slotOrderIndex, newAlias);
        }
        pressSlotIndex_ = -1;
    };

    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double winDipW = static_cast<double>(surface_.Width()) / scale;
    const double winDipH = static_cast<double>(surface_.Height()) / scale;
    const auto divs = DividerIndices();
    std::vector<double> sizes;
    sizes.reserve(slots_.size());
    for (const auto& s : slots_) sizes.push_back(s.currentSize);
    const auto centers = magnify::CentersFromSizes(sizes, winDipW * 0.5, divs);

    const double slotCxDip = centers[static_cast<size_t>(targetSlot)];
    const double shelfBottomDip = winDipH - dockBottomOffset_ - kShadowBottom;
    const double iconBaselineDip = shelfBottomDip - kShelfPadV - kDotReserve;
    const double maxIconTopDip = iconBaselineDip - fittedBaseSize_ * fittedMaxScale_;
    const double anchorDipY = maxIconTopDip - 12.0;

    POINT anchorPt{
        static_cast<LONG>(std::round(slotCxDip * scale)),
        static_cast<LONG>(std::round(anchorDipY * scale))
    };
    ClientToScreen(surface_.Handle(), &anchorPt);

    switcherHideDeadline_ = 0;
    KillTimer(surface_.Handle(), kTimerSwitcher);
    switcherSlotIndex_ = targetSlot;
    windowSwitcher_->ShowAt(ctx_, hInstance_, surface_.Handle(), isDark_,
                            slot.id, slot.target.launchPath, slot.displayName,
                            it->second.windows, rowBadges, anchorPt);
}

void DockWindow::SetAccountAlias(const std::string& slotId, DWORD pid, int orderIdx, const std::wstring& alias) {
    if (pid != 0) {
        if (alias.empty()) {
            auto appIt = sessionPidAliases_.find(slotId);
            if (appIt != sessionPidAliases_.end()) appIt->second.erase(pid);
        } else {
            sessionPidAliases_[slotId][pid] = alias;
        }
    }

    for (auto& ci : config_.items) {
        if (ci.id != slotId) continue;
        if (!ci.extra.contains("accountAliases") || !ci.extra["accountAliases"].is_array()) {
            ci.extra["accountAliases"] = nlohmann::json::array();
        }
        auto& arr = ci.extra["accountAliases"];
        while (static_cast<int>(arr.size()) <= orderIdx) {
            arr.push_back("");
        }
        if (orderIdx >= 0) {
            arr[static_cast<size_t>(orderIdx)] = AppLauncher::WideToUtf8(alias);
        }
        SaveNativeConfig();
        break;
    }

    auto rmIt = runningMap_.find(slotId);
    if (rmIt != runningMap_.end()) {
        for (auto& w : rmIt->second.windows) {
            if ((pid != 0 && w.pid == pid) || w.slotOrderIndex == orderIdx) {
                w.customAlias = alias;
            }
        }
    }
}

void DockWindow::OnMiddleButtonUp(int px, int py) {
    HideWindowSwitcher();
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double dipX = static_cast<double>(px) / scale;
    const double dipY = static_cast<double>(py) / scale;
    const int idx = HitTestSlot(dipX, dipY);
    if (idx < 0 || idx >= static_cast<int>(slots_.size())) return;
    auto& slot = slots_[static_cast<size_t>(idx)];
    if (IsSystemSlot(slot)) return;
    const std::string& trigger = config_.settings.newWindowTrigger;
    if (trigger != "middle-or-shift" && trigger != "middle") return;
    slot.bounceVel = -7.5;
    animRunning_ = true;
    forceRedraw_ = true;
    AppLauncher::LaunchNewInstance(slot.target);
}

void DockWindow::OnLeftButtonDown(int px, int py) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const double dipX = static_cast<double>(px) / scale;
    const double dipY = static_cast<double>(py) / scale;
    const int idx = HitTestSlot(dipX, dipY);
    if (idx >= 0 && idx < static_cast<int>(slots_.size())) {
        if (!slots_[static_cast<size_t>(idx)].isGroupStack &&
            groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
            groupDrawerPopup_->Hide();
            forceRedraw_ = true;
            RenderFrame(true);
        }
        pressSlotIndex_ = idx;
        pressDipX_ = dipX;
        draggingSlot_ = false;
        dragSlotIndex_ = -1;
        dragOrderChanged_ = false;

        if (config_.settings.dragReorderEnabled &&
            (IsUserAppSlot(idx) || IsLeftToolSlot(idx) || IsRightStackSlot(idx))) {
            const double winDipW = static_cast<double>(surface_.Width()) / scale;
            const auto divs = DividerIndices();
            std::vector<double> curSizes;
            curSizes.reserve(slots_.size());
            for (const auto& s : slots_) curSizes.push_back(s.currentSize);
            const auto centers = magnify::CentersFromSizes(curSizes, winDipW * 0.5, divs);

            grabOffsetDipX_ = dipX - centers[static_cast<size_t>(idx)];
            if (surface_.Handle()) {
                SetCapture(surface_.Handle());
            }
        }
    } else {
        if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
            groupDrawerPopup_->Hide();
            forceRedraw_ = true;
            RenderFrame(true);
        }
        pressSlotIndex_ = -1;
    }
}

void DockWindow::OnLeftButtonUp(int px, int py) {
    // Capture drag/press state BEFORE ReleaseCapture() because Win32 synchronously dispatches WM_CAPTURECHANGED,
    // which clears draggingSlot_ / dragOrderChanged_ immediately!
    const int pressedIdx = pressSlotIndex_;
    const bool wasDragging = draggingSlot_;
    const bool wasDragOut = dragOutToDesktop_;
    const int finalDragIdx = dragSlotIndex_;
    const bool orderChanged = dragOrderChanged_;
    const double releaseCursorX = dragCursorDipX_;

    pressSlotIndex_ = -1;
    draggingSlot_ = false;
    dragOutToDesktop_ = false;
    dragSlotIndex_ = -1;
    dragOrderChanged_ = false;
    if (dragGhost_) dragGhost_->Hide();

    if (GetCapture() == surface_.Handle()) {
        ReleaseCapture();
    }

    if (wasDragging && wasDragOut && IsUserAppSlot(finalDragIdx) &&
        UserAppIndex(finalDragIdx) < static_cast<int>(config_.items.size())) {
        POINT dropScreenPt{};
        GetCursorPos(&dropScreenPt);
        const std::wstring itemPath = slots_[static_cast<size_t>(finalDragIdx)].target.launchPath;
        const std::wstring itemName = slots_[static_cast<size_t>(finalDragIdx)].displayName;
        const std::string itemId = slots_[static_cast<size_t>(finalDragIdx)].id;
        if (itemId != "explorer") {
            config_.items.erase(config_.items.begin() + UserAppIndex(finalDragIdx));
            SaveNativeConfig();
            DesktopOrganizer::Instance().RestoreDockItemToDesktop(itemPath, itemName, dropScreenPt);
            ReloadConfig(config_);
            if (organizerPopup_ && organizerPopup_->IsVisible()) {
                organizerPopup_->RefreshEntries(true);
            }
            return;
        }
    }

    if (wasDragging) {
        const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
        const double winDipW = static_cast<double>(surface_.Width()) / scale;
        const auto divs = DividerIndices();
        const auto restSizes = magnify::LayoutSizes(
            static_cast<int>(slots_.size()),
            std::nullopt,
            winDipW * 0.5,
            divs,
            fittedBaseSize_,
            fittedMaxScale_,
            maxOuterSpan_);
        const auto restCenters = magnify::CentersFromSizes(restSizes, winDipW * 0.5, divs);

        if (finalDragIdx >= 0 && finalDragIdx < static_cast<int>(slots_.size())) {
            auto& dropped = slots_[static_cast<size_t>(finalDragIdx)];
            dropped.visualOffsetX = releaseCursorX - restCenters[static_cast<size_t>(finalDragIdx)];
            dropped.liftOffset = -12.0;
        }
        if (orderChanged) {
            SaveNativeConfig();
        }
        forceRedraw_ = true;
        animRunning_ = true;
        return;
    }

    // Ignore orphan WM_LBUTTONUP (e.g. mouse button released right after closing/removing from popup menu).
    if (pressedIdx < 0) return;

    const double dipX = static_cast<double>(px) / surface_.Scale();
    const double dipY = static_cast<double>(py) / surface_.Scale();
    const int idx = HitTestSlot(dipX, dipY);
    if (idx < 0 || idx >= static_cast<int>(slots_.size()) || idx != pressedIdx) return;

    auto& slot = slots_[static_cast<size_t>(idx)];
    HideWindowSwitcher();
    // Clicking an icon completes any temporary hotkey reveal so fullscreen auto-hide resumes cleanly.
    manualRevealActive_ = false;
    manualRevealUntil_ = 0;
    if (!IsSystemSlot(slot)) {
        auto rmIt = runningMap_.find(slot.id);
        if (rmIt != runningMap_.end() && rmIt->second.windows.size() >= 2 &&
            rmIt->second.windows.front().pid != 0) {
            NotificationCenter::Instance().ClearBadgeForAccount(
                slot.target.exeBaseNameLower, slot.target.resolvedExePath,
                slot.target.launchPath, slot.displayName,
                rmIt->second.windows.front().pid);
        } else {
            NotificationCenter::Instance().ClearBadgeForAppCandidates(
                slot.target.exeBaseNameLower, slot.target.resolvedExePath,
                slot.target.launchPath, slot.displayName);
        }
    }
    // Subtle launch bounce feedback.
    slot.bounceVel = -7.5;
    animRunning_ = true;
    forceRedraw_ = true;

    if (slot.isSpotlight) {
        if (onOpenSpotlight_) onOpenSpotlight_();
        return;
    }

    if (slot.isOrganizer) {
        ToggleOrganizerPopup();
        return;
    }

    if (slot.isSettings) {
        if (onOpenSettings_) onOpenSettings_();
        return;
    }

    if (slot.isTrash) {
        AppLauncher::OpenRecycleBin();
        return;
    }

    if (slot.isGroupStack) {
        OpenGroupDrawerPopup(idx);
        return;
    }

    if (slot.isFolderHub) {
        OpenFolderHubPopup(/*toggleIfVisible=*/true);
        return;
    }

    const std::string& trigger = config_.settings.newWindowTrigger;
    const bool shiftNewWin = ((trigger == "middle-or-shift" || trigger == "shift") &&
                              (GetKeyState(VK_SHIFT) & 0x8000) != 0);
    const bool ctrlNewWin = (trigger == "ctrl" && (GetKeyState(VK_CONTROL) & 0x8000) != 0);
    if (shiftNewWin || ctrlNewWin) {
        AppLauncher::LaunchNewInstance(slot.target);
        return;
    }

    const RunningEntry* running = nullptr;
    auto it = runningMap_.find(slot.id);
    if (it != runningMap_.end()) {
        running = &it->second;
    }
    if (running && running->windows.size() >= 2) {
        size_t nextIdx = 0;
        for (size_t i = 0; i < running->windows.size(); ++i) {
            if (running->windows[i].isForeground && !running->windows[i].minimized) {
                nextIdx = (i + 1) % running->windows.size();
                break;
            }
        }
        const auto& chosen = running->windows[nextIdx];
        if (chosen.isTrayOnly) {
            SystemStatus::Instance().WakeTrayEntry(
                chosen.trayOwnerHwnd, chosen.pid, chosen.trayUid,
                chosen.trayCallbackMsg, chosen.trayVersion);
        } else {
            AppLauncher::FocusWindow(chosen.hwnd);
        }
        return;
    }
    // If app is closed to tray (no visible window), wake directly from tray icon first!
    if (running && running->hwnd == nullptr && running->status == RunningStatus::Minimized) {
        if (SystemStatus::Instance().WakeTrayResidentApp(slot.target.resolvedExePath, slot.displayName)) {
            return;
        }
    }
    AppLauncher::ActivateOrLaunchItem(slot.target, running);
}

void DockWindow::OnDropFiles(HDROP hDrop) {
    if (!hDrop) return;
    POINT dropPt{};
    DragQueryPoint(hDrop, &dropPt);
    const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    std::vector<std::wstring> paths;
    paths.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
        if (len == 0) continue;
        std::wstring buf(len + 1, L'\0');
        DragQueryFileW(hDrop, i, buf.data(), len + 1);
        buf.resize(len);
        paths.push_back(std::move(buf));
    }
    DragFinish(hDrop);
    if (paths.empty()) return;

    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const int hitIdx = HitTestSlot(static_cast<double>(dropPt.x) / scale, static_cast<double>(dropPt.y) / scale);
    // Only allow dropping files directly onto the Recycle Bin slot (no arbitrary file overlap on Dock).
    if (hitIdx >= 0 && hitIdx < static_cast<int>(slots_.size()) && slots_[static_cast<size_t>(hitIdx)].isTrash) {
        if (AppLauncher::MoveFilesToRecycleBin(surface_.Handle(), paths)) {
            trashEmpty_ = IconLoader::IsRecycleBinEmpty();
            RenderFrame(true);
        }
    }
}

void DockWindow::OnRightButtonUp(int px, int py) {
    const double dipX = static_cast<double>(px) / surface_.Scale();
    const double dipY = static_cast<double>(py) / surface_.Scale();
    const int idx = HitTestSlot(dipX, dipY);
    if (idx < 0 || idx >= static_cast<int>(slots_.size())) {
        return;
    }

    if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
        groupDrawerPopup_->Hide();
        forceRedraw_ = true;
        RenderFrame(true);
    }

    if (slots_[static_cast<size_t>(idx)].isGroupStack) {
        pressSlotIndex_ = -1;
        HideWindowSwitcher();
        const std::string gName = slots_[static_cast<size_t>(idx)].groupName;
        POINT screenPt{px, py};
        ClientToScreen(surface_.Handle(), &screenPt);
        const int act = ShowGroupStackGlassMenu(ctx_, hInstance_, surface_.Handle(), screenPt, isDark_);
        pressSlotIndex_ = -1;
        if (act == kGroupActOpen) {
            OpenGroupDrawerPopup(idx);
        } else if (act == kGroupActManage) {
            ToggleOrganizerPopup(gName);
        } else if (act == kGroupActUnpin) {
            if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible() && groupDrawerPopup_->ActiveGroup() == gName) {
                groupDrawerPopup_->Hide();
            }
            DesktopOrganizer::Instance().SetGroupPinnedToDock(gName, false);
            ReloadConfig(config_);
            if (organizerPopup_ && organizerPopup_->IsVisible()) {
                organizerPopup_->RefreshEntries(true);
            }
        }
        return;
    }

    if (slots_[static_cast<size_t>(idx)].isSpotlight ||
        slots_[static_cast<size_t>(idx)].isOrganizer ||
        slots_[static_cast<size_t>(idx)].isSettings ||
        slots_[static_cast<size_t>(idx)].isFolderHub) {
        pressSlotIndex_ = -1;
        return;
    }

    if (slots_[static_cast<size_t>(idx)].isTrash) {
        pressSlotIndex_ = -1;
        trashEmpty_ = IconLoader::IsRecycleBinEmpty();
        const bool confirmed = ShowTrashConfirmModal(ctx_, hInstance_, isDark_, trashEmpty_);
        pressSlotIndex_ = -1;
        if (!trashEmpty_ && confirmed) {
            AppLauncher::EmptyRecycleBinSilent(surface_.Handle());
            trashEmpty_ = IconLoader::IsRecycleBinEmpty();
            RenderFrame(true);
        }
        return;
    }

    HideWindowSwitcher();
    const std::string slotId = slots_[static_cast<size_t>(idx)].id;
    const std::wstring slotName = slots_[static_cast<size_t>(idx)].displayName;
    const DockItemTarget slotTarget = slots_[static_cast<size_t>(idx)].target;
    const bool isExplorer = (slotId == "explorer");
    const bool canNewWindow = (!isExplorer && runningMap_.find(slotId) != runningMap_.end());

    POINT screenPt{px, py};
    ClientToScreen(surface_.Handle(), &screenPt);

    pressSlotIndex_ = -1;
    const int act = ShowDockItemGlassMenu(
        ctx_, hInstance_, surface_.Handle(), screenPt, isDark_,
        canNewWindow,
        /*canOpenLocation=*/!isExplorer,
        /*canRemove=*/!isExplorer);
    pressSlotIndex_ = -1;

    if (act == kDockActNewWin) {
        AppLauncher::LaunchNewInstance(slotTarget);
    } else if (act == kDockActOpenLoc) {
        AppLauncher::OpenFileLocation(slotTarget);
    } else if (act == kDockActRename) {
        std::wstring newName;
        if (ShowDockRenameModal(ctx_, hInstance_, isDark_, slotName, newName)) {
            while (!newName.empty() && newName.front() == L' ') newName.erase(newName.begin());
            while (!newName.empty() && newName.back() == L' ') newName.pop_back();
            const int cfgIdx = slots_[static_cast<size_t>(idx)].configItemIdx;
            if (!newName.empty() && IsUserAppSlot(idx) && cfgIdx >= 0 && static_cast<size_t>(cfgIdx) < config_.items.size()) {
                slots_[static_cast<size_t>(idx)].displayName = newName;
                config_.items[static_cast<size_t>(cfgIdx)].name = AppLauncher::WideToUtf8(newName);
                SaveNativeConfig();
                RenderFrame(true);
            }
        }
    } else if (act == kDockActRemove) {
        const int cfgIdx = slots_[static_cast<size_t>(idx)].configItemIdx;
        if (!isExplorer && IsUserAppSlot(idx) && cfgIdx >= 0 && static_cast<size_t>(cfgIdx) < config_.items.size()) {
            const std::wstring removedPath = slotTarget.launchPath;
            DesktopOrganizer::Instance().SetPinnedStateForPath(removedPath, false);
            config_.items.erase(config_.items.begin() + cfgIdx);
            SaveNativeConfig();
            ReloadConfig(config_);
            if (organizerPopup_ && organizerPopup_->IsVisible()) {
                organizerPopup_->RefreshEntries(true);
            }
            if (groupDrawerPopup_ && groupDrawerPopup_->IsVisible()) {
                groupDrawerPopup_->RefreshIfVisible();
            }
            GetCursorPos(&hoverSuppressCursorPt_);
            hoverSuppressedUntilMove_ = true;
            mouseDipX_.reset();
            hoveredIndex_ = -1;
            animRunning_ = false;
            RenderFrame(true);
        }
    }
}

void DockWindow::ShowSlotContextMenu(int slotIndex, POINT screenPt) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool validSlot = (slotIndex >= 0 && slotIndex < static_cast<int>(slots_.size()));
    const bool isTrash = validSlot && slots_[static_cast<size_t>(slotIndex)].isTrash;

    if (validSlot && !isTrash) {
        const auto& s = slots_[static_cast<size_t>(slotIndex)];
        const bool isRunning = (runningMap_.find(s.id) != runningMap_.end());
        AppendMenuW(menu, MF_STRING, kCmdOpen, isRunning ? L"切换 / 打开应用" : L"打开应用");
        if (s.id != "explorer") {
            AppendMenuW(menu, MF_STRING, kCmdOpenLocation, L"打开文件所在位置");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    } else if (isTrash) {
        AppendMenuW(menu, MF_STRING, kCmdOpen, L"打开回收站");
        AppendMenuW(menu, MF_STRING | (trashEmpty_ ? MF_GRAYED : 0), kCmdEmptyTrash, L"清空回收站");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }

    AppendMenuW(menu, MF_STRING, kCmdToggleTheme, isDark_ ? L"切换为浅色毛玻璃" : L"切换为深色毛玻璃");
    AppendMenuW(menu, MF_STRING, kCmdReloadConfig, L"重新加载配置");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdQuit, L"退出 DeskGrid");

    // Ensure menu dismisses reliably when clicking outside.
    SetForegroundWindow(surface_.Handle());
    const UINT cmd = TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
        screenPt.x,
        screenPt.y,
        surface_.Handle(),
        nullptr);
    PostMessageW(surface_.Handle(), WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case kCmdOpen:
            if (isTrash) {
                AppLauncher::OpenRecycleBin();
            } else if (validSlot) {
                const auto& s = slots_[static_cast<size_t>(slotIndex)];
                auto it = runningMap_.find(s.id);
                AppLauncher::ActivateOrLaunchItem(s.target, it != runningMap_.end() ? &it->second : nullptr);
            }
            break;
        case kCmdOpenLocation:
            if (validSlot && !isTrash) {
                AppLauncher::OpenFileLocation(slots_[static_cast<size_t>(slotIndex)].target);
            }
            break;
        case kCmdEmptyTrash:
            AppLauncher::EmptyRecycleBin(surface_.Handle());
            trashEmpty_ = IconLoader::IsRecycleBinEmpty();
            RenderFrame(true);
            break;
        case kCmdToggleTheme:
            themeOverrideSet_ = true;
            themeOverrideDark_ = !isDark_;
            DetectTheme();
            if (onThemeChanged_) onThemeChanged_(isDark_);
            RenderFrame(true);
            break;
        case kCmdReloadConfig: {
            if (onReloadCallback_) {
                onReloadCallback_();
            } else {
                AppConfig cfg;
                if (ConfigStore::LoadReadOnly(ConfigStore::ResolveReadableConfigPath(), cfg)) {
                    themeOverrideSet_ = false;
                    ReloadConfig(cfg);
                }
            }
            break;
        }
        case kCmdQuit:
            PostQuitMessage(0);
            break;
        default:
            break;
    }
}

void DockWindow::ShowTrayContextMenu(const POINT* anchorPt) {
    if (trayMenuOpen_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    trayMenuOpen_ = true;
    AppendMenuW(menu, MF_STRING, kCmdOpenSettings, L"打开设置…");
    AppendMenuW(menu, MF_STRING, kCmdRestoreTaskbar, L"一键恢复系统任务栏");
    AppendMenuW(menu, MF_STRING, kCmdCleanUninstall, L"彻底清理并卸载…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdQuit, L"退出 DeskGrid");

    POINT pt{};
    UINT flags = TPM_RETURNCMD | TPM_RIGHTBUTTON;
    if (anchorPt) {
        pt = *anchorPt;
        flags |= TPM_TOPALIGN | TPM_LEFTALIGN;
    } else {
        GetCursorPos(&pt);
    }

    SetForegroundWindow(surface_.Handle());
    const UINT cmd = TrackPopupMenuEx(
        menu,
        flags,
        pt.x,
        pt.y,
        surface_.Handle(),
        nullptr);
    PostMessageW(surface_.Handle(), WM_NULL, 0, 0);
    DestroyMenu(menu);
    trayMenuOpen_ = false;

    if (cmd == kCmdOpenSettings) {
        if (onOpenSettings_) onOpenSettings_();
    } else if (cmd == kCmdRestoreTaskbar) {
        if (onRestoreTaskbar_) {
            onRestoreTaskbar_();
        } else {
            TaskbarShield::Instance().ForceRestoreIfCloaked();
        }
    } else if (cmd == kCmdCleanUninstall) {
        GlassConfirmOptions opts;
        opts.title = L"确定要彻底清理并卸载 DeskGrid 吗？";
        opts.message =
            L"将自动执行以下操作：\n"
            L"1. 恢复系统任务栏与顶部工作区\n"
            L"2. 将所有已收纳的桌面图标还原回桌面\n"
            L"3. 移除开机自启项、快捷方式与卸载注册表项\n"
            L"4. 删除本机配置数据及空的收纳目录\n"
            L"5. 退出程序并自动删除当前可执行文件\n\n"
            L"注：仅删除空的收纳目录，不会删除您原有的桌面文件。";
        opts.confirmLabel = L"彻底卸载";
        opts.icon = GlassConfirmIcon::Warning;
        opts.dangerConfirm = true;
        if (ShowGlassConfirmDialog(ctx_, hInstance_, isDark_, surface_.Dpi(), opts) && onCleanUninstall_) {
            onCleanUninstall_();
        }
    } else if (cmd == kCmdQuit) {
        PostQuitMessage(0);
    }
}

void DockWindow::AddSystemTrayIcon() {
    if (trayAdded_ || !surface_.Handle()) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = surface_.Handle();
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = kTrayCallbackMsg;
    if (!trayIcon_) {
        trayIcon_ = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(IDI_APPICON),
            IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR));
    }
    nid.hIcon = trayIcon_ ? trayIcon_ : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"DeskGrid v1.0.1");
    trayAdded_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    if (trayAdded_) {
        SystemStatus::Instance().SetSelfTrayIcon(surface_.Handle(), kTrayIconId, kTrayCallbackMsg, L"DeskGrid v1.0.1");
    }
}

void DockWindow::RemoveSystemTrayIcon() {
    SystemStatus::Instance().ClearSelfTrayIcon();
    if (!trayAdded_ || !surface_.Handle()) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = surface_.Handle();
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

LRESULT DockWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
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
        case WM_CAPTURECHANGED:
            pressSlotIndex_ = -1;
            dragOutToDesktop_ = false;
            if (dragGhost_) dragGhost_->Hide();
            if (draggingSlot_) {
                draggingSlot_ = false;
                dragSlotIndex_ = -1;
                dragOrderChanged_ = false;
                forceRedraw_ = true;
                animRunning_ = true;
            }
            return 0;
        case WM_DROPFILES:
            OnDropFiles(reinterpret_cast<HDROP>(wParam));
            return 0;
        case WM_MBUTTONUP:
            OnMiddleButtonUp(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_RBUTTONUP:
            OnRightButtonUp(static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)));
            return 0;
        case WM_TIMER:
            if (wParam == kTimerPoll) {
                OnPollTick();
            } else if (wParam == kTimerFgCheck) {
                OnForegroundCheckTick();
            } else if (wParam == kTimerSwitcher) {
                if (switcherHideDeadline_ > 0 && GetTickCount64() >= switcherHideDeadline_) {
                    POINT curPt{};
                    GetCursorPos(&curPt);
                    double dipX = 0.0;
                    double dipY = 0.0;
                    const bool onSwitcher = (windowSwitcher_ && windowSwitcher_->ContainsScreenPoint(curPt));
                    const bool onDock = IsCursorInActiveDockRect(dipX, dipY);
                    if (!onSwitcher && !onDock) {
                        HideWindowSwitcher();
                    } else if (onSwitcher) {
                        switcherHideDeadline_ = 0;
                        KillTimer(hwnd, kTimerSwitcher);
                    }
                }
            } else if (wParam == kTimerSpringFolder) {
                KillTimer(hwnd, kTimerSpringFolder);
                if (folderHubDragHover_ && (!folderStackPopup_ || !folderStackPopup_->IsVisible())) {
                    OpenFolderHubPopup(/*toggleIfVisible=*/false);
                }
            }
            return 0;
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            RecomputeWindowBounds();
            UpdateDisplayRefreshRate();
            RenderFrame(!hiddenByFullscreen_);
            if (onDisplayEnvironmentChanged_) onDisplayEnvironmentChanged_();
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                RecomputeWindowBounds();
                UpdateDisplayRefreshRate();
                RenderFrame(!hiddenByFullscreen_);
                if (onDisplayEnvironmentChanged_) onDisplayEnvironmentChanged_();
            }
            return TRUE;
        case WM_SETTINGCHANGE:
            DetectTheme();
            RenderFrame(!hiddenByFullscreen_);
            return 0;
        case kTrayCallbackMsg:
            if (lParam == WM_RBUTTONUP) {
                ShowTrayContextMenu();
            } else if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                if (onOpenSettings_) onOpenSettings_();
                else ShowAndRaise();
            }
            return 0;
        case WM_CLOSE:
            PostQuitMessage(0);
            return 0;
        case WM_ENDSESSION:
            if (wParam) {
                TaskbarShield::Instance().Restore();
                if (!DesktopOrganizer::Instance().Entries().empty() ||
                    DesktopOrganizer::Instance().HasHiddenSystemIcons()) {
                    const int restored = DesktopOrganizer::Instance().RestoreAllToDesktop(/*allowElevation=*/false);
                    if (restored > 0) {
                        DesktopOrganizer::Instance().SetRestoreOrganizedOnStartup(true);
                    }
                }
            }
            return 0;
        case WM_DESTROY:
            animRunning_ = false;
            HideWindowSwitcher();
            KillTimer(hwnd, kTimerPoll);
            KillTimer(hwnd, kTimerFgCheck);
            KillTimer(hwnd, kTimerSwitcher);
            KillTimer(hwnd, kTimerSpringFolder);
            if (dropTarget_) {
                RevokeDragDrop(hwnd);
                static_cast<DockDropTarget*>(dropTarget_)->Detach();
                dropTarget_->Release();
                dropTarget_ = nullptr;
            }
            surfaceShown_ = false;
            RemoveSystemTrayIcon();
    if (trayIcon_) {
        DestroyIcon(trayIcon_);
        trayIcon_ = nullptr;
    }
            return 0;
        default:
            if (wmTaskbarCreated_ != 0 && msg == wmTaskbarCreated_) {
                if (trayAdded_) {
                    trayAdded_ = false;
                    AddSystemTrayIcon();
                }
                if (TaskbarShield::Instance().IsHidden()) {
                    TaskbarShield::Instance().Hide();
                }
                RecomputeWindowBounds();
                UpdateDisplayRefreshRate();
                RenderFrame(!hiddenByFullscreen_);
                if (onDisplayEnvironmentChanged_) onDisplayEnvironmentChanged_();
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DockWindow::DrawDockShelf(ID2D1DCRenderTarget* rt, float shelfLeft, float shelfTop, float shelfW, float shelfH) {
    // 1. Soft multi-pass ambient drop shadow (8 silky layers, zero visible banding).
    struct ShadowLayer { float expandX; float expandY; float offsetY; float alpha; };
    const ShadowLayer shadows[] = {
        {16.0f, 11.0f, 9.0f,  isDark_ ? 0.025f : 0.012f},
        {13.0f, 9.0f,  8.0f,  isDark_ ? 0.032f : 0.016f},
        {10.5f, 7.5f,  7.0f,  isDark_ ? 0.038f : 0.019f},
        {8.0f,  6.0f,  6.0f,  isDark_ ? 0.045f : 0.022f},
        {6.0f,  4.5f,  5.0f,  isDark_ ? 0.052f : 0.026f},
        {4.0f,  3.0f,  4.0f,  isDark_ ? 0.060f : 0.030f},
        {2.2f,  1.8f,  2.8f,  isDark_ ? 0.068f : 0.034f},
        {0.8f,  0.8f,  1.4f,  isDark_ ? 0.075f : 0.036f},
    };
    for (const auto& sh : shadows) {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(
                shelfLeft - sh.expandX,
                shelfTop + sh.offsetY - sh.expandY * 0.45f,
                shelfLeft + shelfW + sh.expandX,
                shelfTop + shelfH + sh.offsetY + sh.expandY * 0.55f),
            kShelfRadius + sh.expandX * 0.4f,
            kShelfRadius + sh.expandY * 0.4f);
        solidBrush_->SetColor(D2D1::ColorF(0.04f, 0.07f, 0.14f, sh.alpha));
        rt->FillRoundedRectangle(rr, solidBrush_.Get());
    }

    // 2. Vertical frosted glass gradient body.
    const D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
        D2D1::RectF(shelfLeft, shelfTop, shelfLeft + shelfW, shelfTop + shelfH),
        kShelfRadius,
        kShelfRadius);

    EnsureShelfGradients();
    ID2D1GradientStopCollection* stopCol = isDark_ ? shelfStopsDark_.Get() : shelfStopsLight_.Get();
    if (stopCol) {
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(shelfLeft, shelfTop),
                    D2D1::Point2F(shelfLeft, shelfTop + shelfH)),
                stopCol,
                &grad))) {
            rt->FillRoundedRectangle(body, grad.Get());
        }
    }

    // 3. Crisp inner top specular highlight.
    const D2D1_ROUNDED_RECT inner = D2D1::RoundedRect(
        D2D1::RectF(shelfLeft + 1.0f, shelfTop + 1.0f, shelfLeft + shelfW - 1.0f, shelfTop + shelfH - 1.0f),
        kShelfRadius - 1.0f,
        kShelfRadius - 1.0f);
    solidBrush_->SetColor(isDark_
        ? ColorFromRgba(255, 255, 255, 0.14f)
        : ColorFromRgba(255, 255, 255, 0.90f));
    rt->DrawRoundedRectangle(inner, solidBrush_.Get(), 1.0f);

    // 4. Outer glass border.
    solidBrush_->SetColor(isDark_
        ? ColorFromRgba(255, 255, 255, 0.20f)
        : ColorFromRgba(15, 23, 42, 0.10f));
    rt->DrawRoundedRectangle(body, solidBrush_.Get(), 1.0f);
}

void DockWindow::DrawFolderStackVector(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, const std::wstring& name, bool isOpen) {
    (void)name;
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;

    if (folderHubDragHover_) {
        solidBrush_->SetColor(ColorFromRgba(0, 122, 255, isDark_ ? 0.34f : 0.22f));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), w * 0.68f, h * 0.68f), solidBrush_.Get());
        solidBrush_->SetColor(ColorFromRgba(56, 189, 248, 0.92f));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), w * 0.62f, h * 0.62f), solidBrush_.Get(), 2.1f);
    }

    // Soft drop shadow beneath classic macOS folder silhouette
    solidBrush_->SetColor(ColorFromRgba(15, 23, 42, isDark_ ? 0.34f : 0.15f));
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(rect.left + w * 0.08f, rect.bottom - h * 0.14f,
                        rect.right - w * 0.08f, rect.bottom - h * 0.04f),
            h * 0.05f, h * 0.05f),
        solidBrush_.Get());

    // Classic normal macOS soft sky-to-azure blue (NO purple / electric tint!)
    const D2D1_RECT_F tab = D2D1::RectF(
        rect.left + w * 0.05f, rect.top + h * 0.14f,
        rect.left + w * 0.44f, rect.top + h * 0.36f);
    solidBrush_->SetColor(ColorFromRgba(24, 132, 224, 0.98f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(tab, h * 0.09f, h * 0.09f), solidBrush_.Get());

    const D2D1_RECT_F back = D2D1::RectF(
        rect.left + w * 0.05f, rect.top + h * 0.23f,
        rect.right - w * 0.05f, rect.bottom - h * 0.10f);
    D2D1_GRADIENT_STOP bkStops[2] = {
        {0.0f, ColorFromRgba(74, 178, 250, 1.0f)},
        {1.0f, ColorFromRgba(24, 132, 224, 1.0f)},
    };
    ComPtr<ID2D1GradientStopCollection> bkSc;
    if (SUCCEEDED(rt->CreateGradientStopCollection(bkStops, 2, &bkSc)) && bkSc) {
        ComPtr<ID2D1LinearGradientBrush> bkGb;
        if (SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(cx, back.top), D2D1::Point2F(cx, back.bottom)),
                bkSc.Get(), &bkGb)) && bkGb) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(back, h * 0.13f, h * 0.13f), bkGb.Get());
        }
    }

    // Subtle peeking white paper edge
    const D2D1_RECT_F paper = D2D1::RectF(
        rect.left + w * 0.14f, rect.top + h * 0.27f,
        rect.right - w * 0.14f, rect.top + h * 0.40f);
    solidBrush_->SetColor(ColorFromRgba(255, 255, 255, isOpen ? 0.95f : 0.78f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(paper, h * 0.05f, h * 0.05f), solidBrush_.Get());

    // Front frosted sky-blue pocket
    const float frontTopRatio = isOpen ? 0.37f : 0.33f;
    const D2D1_RECT_F front = D2D1::RectF(
        rect.left + w * 0.05f, rect.top + h * frontTopRatio,
        rect.right - w * 0.05f, rect.bottom - h * 0.10f);
    D2D1_GRADIENT_STOP frStops[2] = {
        {0.0f, ColorFromRgba(124, 206, 255, 0.98f)},
        {1.0f, ColorFromRgba(46, 152, 240, 0.99f)},
    };
    ComPtr<ID2D1GradientStopCollection> frSc;
    if (SUCCEEDED(rt->CreateGradientStopCollection(frStops, 2, &frSc)) && frSc) {
        ComPtr<ID2D1LinearGradientBrush> frGb;
        if (SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(cx, front.top), D2D1::Point2F(cx, front.bottom)),
                frSc.Get(), &frGb)) && frGb) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(front, h * 0.12f, h * 0.12f), frGb.Get());
        }
    }

    // Crisp top specular highlight
    solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.56f));
    rt->DrawLine(
        D2D1::Point2F(front.left + w * 0.09f, front.top + 1.0f),
        D2D1::Point2F(front.right - w * 0.09f, front.top + 1.0f),
        solidBrush_.Get(), 1.1f);

    // Subtle embossed stacked-lines emblem inside the single Folder Hub
    const float gcy = (front.top + front.bottom) * 0.5f + h * 0.01f;
    solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.86f));
    const float st = (std::max)(1.6f, w * 0.044f);
    rt->DrawLine(D2D1::Point2F(cx - w * 0.14f, gcy - h * 0.04f), D2D1::Point2F(cx + w * 0.14f, gcy - h * 0.04f), solidBrush_.Get(), st);
    rt->DrawLine(D2D1::Point2F(cx - w * 0.10f, gcy + h * 0.04f), D2D1::Point2F(cx + w * 0.10f, gcy + h * 0.04f), solidBrush_.Get(), st);
}

void DockWindow::DrawRecycleBinVector(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, bool isEmpty) {
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float sx = w / 48.0f;
    const float sy = h / 48.0f;
    auto P = [&](float x, float y) { return D2D1::Point2F(rect.left + x * sx, rect.top + y * sy); };

    // Subtle soft shadow base
    solidBrush_->SetColor(ColorFromRgba(15, 23, 42, isDark_ ? 0.32f : 0.14f));
    rt->FillEllipse(D2D1::Ellipse(P(24.0f, 43.0f), 14.0f * sx, 2.5f * sy), solidBrush_.Get());

    // Trapezoid basket geometry
    ComPtr<ID2D1PathGeometry> bodyGeo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&bodyGeo))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(bodyGeo->Open(&sink))) {
            sink->BeginFigure(P(11.0f, 12.0f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(P(37.0f, 12.0f));
            sink->AddLine(P(34.0f, 42.0f));
            sink->AddLine(P(14.0f, 42.0f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }

        EnsureShelfGradients();
        if (trashStops_) {
            ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(P(10.0f, 12.0f), P(38.0f, 42.0f)),
                    trashStops_.Get(),
                    &grad))) {
                rt->FillGeometry(bodyGeo.Get(), grad.Get());
            }
        }

        solidBrush_->SetColor(ColorFromRgba(100, 116, 139, 0.42f));
        rt->DrawGeometry(bodyGeo.Get(), solidBrush_.Get(), (std::max)(1.0f, 1.0f * sx));
    }

    // Fine vertical Sonoma mesh ribs
    solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.58f));
    const float ribs[] = {16.5f, 21.5f, 26.5f, 31.5f};
    for (float rx : ribs) {
        const float bottomX = 24.0f + (rx - 24.0f) * 0.78f;
        rt->DrawLine(P(rx, 15.0f), P(bottomX, 40.0f), solidBrush_.Get(), (std::max)(1.0f, 1.15f * sx));
    }

    // Crumpled paper balls when non-empty
    if (!isEmpty) {
        solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.96f));
        rt->FillEllipse(D2D1::Ellipse(P(19.0f, 10.5f), 5.2f * sx, 3.8f * sy), solidBrush_.Get());
        rt->FillEllipse(D2D1::Ellipse(P(28.0f, 10.0f), 5.8f * sx, 4.2f * sy), solidBrush_.Get());
        solidBrush_->SetColor(ColorFromRgba(226, 232, 240, 0.96f));
        rt->FillEllipse(D2D1::Ellipse(P(23.5f, 11.2f), 4.6f * sx, 3.2f * sy), solidBrush_.Get());
    }

    // Top metallic rim ellipse
    solidBrush_->SetColor(ColorFromRgba(226, 232, 240, 0.95f));
    rt->FillEllipse(D2D1::Ellipse(P(24.0f, 12.0f), 13.5f * sx, 3.4f * sy), solidBrush_.Get());
    solidBrush_->SetColor(ColorFromRgba(148, 163, 184, 0.55f));
    rt->DrawEllipse(D2D1::Ellipse(P(24.0f, 12.0f), 13.5f * sx, 3.4f * sy), solidBrush_.Get(), (std::max)(0.9f, 1.0f * sx));
    solidBrush_->SetColor(ColorFromRgba(71, 85, 105, 0.25f));
    rt->FillEllipse(D2D1::Ellipse(P(24.0f, 12.2f), 10.2f * sx, 1.9f * sy), solidBrush_.Get());
}

void DockWindow::DrawFallbackIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, const std::wstring& label) {
    const float w = rect.right - rect.left;
    const float r = w * 0.22f;
    solidBrush_->SetColor(HashAccentColor(label));
    rt->FillRoundedRectangle(D2D1::RoundedRect(rect, r, r), solidBrush_.Get());
    if (fallbackFont_ && !label.empty()) {
        solidBrush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
        const wchar_t ch = label[0];
        rt->DrawTextW(&ch, 1, fallbackFont_.Get(), rect, solidBrush_.Get());
    }
}

void DockWindow::DrawTooltip(
    ID2D1DCRenderTarget* rt,
    const std::wstring& text,
    float centerX,
    float anchorTopY,
    float winW) {
    if (text.empty() || !tooltipFont_) return;

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(ctx_.DWriteFactory()->CreateTextLayout(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            tooltipFont_.Get(),
            360.0f,
            26.0f,
            &layout)) || !layout) {
        return;
    }

    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    const float pillW = (std::min)(340.0f, (std::max)(44.0f, tm.widthIncludingTrailingWhitespace + 22.0f));
    const float pillH = 26.0f;
    const float arrowH = 5.0f;
    const float pillBottom = anchorTopY - 12.0f;
    const float pillTop = (std::max)(2.0f, pillBottom - pillH);

    float pillLeft = centerX - pillW * 0.5f;
    pillLeft = std::clamp(pillLeft, 6.0f, (std::max)(6.0f, winW - pillW - 6.0f));
    const float arrowX = std::clamp(centerX, pillLeft + 10.0f, pillLeft + pillW - 10.0f);

    // Subtle shadow
    solidBrush_->SetColor(ColorFromRgba(15, 23, 42, isDark_ ? 0.36f : 0.16f));
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(pillLeft - 1.0f, pillTop + 2.0f, pillLeft + pillW + 1.0f, pillTop + pillH + 3.0f),
            8.5f,
            8.5f),
        solidBrush_.Get());

    const D2D1_COLOR_F bgCol = isDark_
        ? ColorFromRgba(248, 250, 252, 0.94f)
        : ColorFromRgba(30, 41, 59, 0.90f);
    const D2D1_COLOR_F fgCol = isDark_
        ? ColorFromRgba(15, 23, 42, 0.98f)
        : ColorFromRgba(248, 250, 252, 0.98f);

    solidBrush_->SetColor(bgCol);
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(pillLeft, pillTop, pillLeft + pillW, pillTop + pillH), 8.0f, 8.0f),
        solidBrush_.Get());

    // Downward triangle arrow
    ComPtr<ID2D1PathGeometry> tri;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&tri))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(tri->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(arrowX - 5.0f, pillTop + pillH - 0.5f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(arrowX + 5.0f, pillTop + pillH - 0.5f));
            sink->AddLine(D2D1::Point2F(arrowX, pillTop + pillH + arrowH));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }
        rt->FillGeometry(tri.Get(), solidBrush_.Get());
    }

    solidBrush_->SetColor(fgCol);
    rt->DrawTextW(
        text.c_str(),
        static_cast<UINT32>(text.size()),
        tooltipFont_.Get(),
        D2D1::RectF(pillLeft + 8.0f, pillTop, pillLeft + pillW - 8.0f, pillTop + pillH),
        solidBrush_.Get(),
        D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

bool DockWindow::RenderFrame(bool updateWindow) {
    if (!surface_.RenderTarget() || slots_.empty()) return false;
    EnsureResources();

    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) return false;

    const float winW = static_cast<float>(surface_.Width()) / surface_.Scale();
    const float winH = static_cast<float>(surface_.Height()) / surface_.Scale();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const auto divs = DividerIndices();
    std::vector<double> sizes;
    sizes.reserve(slots_.size());
    for (const auto& s : slots_) sizes.push_back(s.currentSize);

    const double outerSpan = magnify::DockOuterSpan(sizes, divs);
    auto centers = magnify::CentersFromSizes(sizes, static_cast<double>(winW) * 0.5, divs);

    // Live neighbor parting + insertion gap when dragging an external file over the Dock AppZone.
    const int appCount = (std::max)(0, appEndIndex_ - appStartIndex_);
    const bool showInsertGap = (dockZoneDragHover_ && externalDragInsertIdx_ >= 0 && externalDragInsertIdx_ <= appCount);
    const float insertGapW = showInsertGap ? static_cast<float>(fittedBaseSize_ * 0.88) : 0.0f;
    float insertGapCenterX = 0.0f;
    if (showInsertGap) {
        const int absIns = appStartIndex_ + externalDragInsertIdx_;
        const double halfGap = static_cast<double>(insertGapW) * 0.5;
        for (size_t i = 0; i < centers.size(); ++i) {
            if (static_cast<int>(i) < absIns) centers[i] -= halfGap;
            else centers[i] += halfGap;
        }
        if (absIns > 0 && absIns < static_cast<int>(centers.size())) {
            const size_t prev = static_cast<size_t>(absIns - 1);
            const size_t next = static_cast<size_t>(absIns);
            insertGapCenterX = static_cast<float>((centers[prev] + sizes[prev] * 0.5 + centers[next] - sizes[next] * 0.5) * 0.5);
        }
    }

    const float shelfW = static_cast<float>(outerSpan) + insertGapW;
    const float shelfLeft = (winW - shelfW) * 0.5f;
    const float shelfH = static_cast<float>(fittedBaseSize_) + kShelfPadV * 2.0f + kDotReserve;
    if (showProgress_ <= 0.005) {
        return SUCCEEDED(surface_.EndDrawAndPresent(updateWindow));
    }
    const float slideSpan = shelfH + static_cast<float>(dockBottomOffset_) + kShadowBottom + 16.0f;
    const float hideSlideY = static_cast<float>((1.0 - showProgress_) * slideSpan);
    const float shelfBottom = winH - static_cast<float>(dockBottomOffset_) - kShadowBottom + hideSlideY;
    const float shelfTop = shelfBottom - shelfH;
    const float iconBaselineY = shelfBottom - kShelfPadV - kDotReserve;

    // Invisible 1/255 alpha hit-guard around the entire Dock zone so OLE IDropTarget catches
    // drag-over even on the outer translucent edge and immediately shows prohibited cursor (no drop!).
    solidBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.004f));
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(shelfLeft - 12.0f, shelfTop - 10.0f, shelfLeft + shelfW + 12.0f, shelfBottom + 10.0f),
            kShelfRadius + 8.0f, kShelfRadius + 8.0f),
        solidBrush_.Get());

    DrawDockShelf(rt, shelfLeft, shelfTop, shelfW, shelfH);

    if (showInsertGap) {
        // Luminous blue insertion indicator right inside the parted gap.
        const D2D1_RECT_F glow = D2D1::RectF(insertGapCenterX - 10.0f, shelfTop + 9.0f, insertGapCenterX + 10.0f, shelfBottom - 11.0f);
        solidBrush_->SetColor(ColorFromRgba(0, 122, 255, isDark_ ? 0.16f : 0.10f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(glow, 10.0f, 10.0f), solidBrush_.Get());
        const D2D1_RECT_F bar = D2D1::RectF(insertGapCenterX - 2.0f, shelfTop + 13.0f, insertGapCenterX + 2.0f, shelfBottom - 15.0f);
        solidBrush_->SetColor(ColorFromRgba(0, 122, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(bar, 2.0f, 2.0f), solidBrush_.Get());
    }

    // Draw subtle vertical dividers separating [搜索 收纳 设置] | [应用...] | [回收站].
    for (int divIdx : divs) {
        if (divIdx <= 0 || divIdx >= static_cast<int>(slots_.size())) continue;
        const size_t idx = static_cast<size_t>(divIdx);
        const double divX = (centers[idx - 1] + sizes[idx - 1] * 0.5 +
                             centers[idx] - sizes[idx] * 0.5) * 0.5;
        solidBrush_->SetColor(isDark_
            ? ColorFromRgba(255, 255, 255, 0.22f)
            : ColorFromRgba(15, 23, 42, 0.16f));
        const float dx = static_cast<float>(std::round(divX)) + 0.5f;
        rt->DrawLine(
            D2D1::Point2F(dx, shelfTop + 12.0f),
            D2D1::Point2F(dx, shelfBottom - 12.0f),
            solidBrush_.Get(),
            1.0f);
    }

    // Draw icons, running dots, and collect hovered tooltip anchor.
    float tipX = 0.0f;
    float tipAnchorTop = shelfTop;
    std::wstring tipText;

    auto drawOneSlot = [&](size_t i, float cx, float lift, bool isDraggedTop) {
        const auto& s = slots_[i];
        const float sz = static_cast<float>(s.currentSize);
        const float left = cx - sz * 0.5f;
        const float bottom = iconBaselineY + lift;
        const float top = bottom - sz;
        D2D1_RECT_F iconRect = D2D1::RectF(left, top, left + sz, bottom);
        if (!animRunning_) {
            const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
            iconRect = D2D1::RectF(
                std::round(left * scale) / scale,
                std::round(top * scale) / scale,
                std::round((left + sz) * scale) / scale,
                std::round(bottom * scale) / scale);
        }

        if (s.isTrash) {
            if (trashDragHover_) {
                const float pulse = static_cast<float>(std::sin(trashHoverPhase_ * 7.5));
                const D2D1_POINT_2F tCenter = D2D1::Point2F(cx, (top + bottom) * 0.5f);
                // Breathing outer soft red aura
                solidBrush_->SetColor(ColorFromRgba(
                    255, 59, 48,
                    isDark_ ? (0.24f + 0.06f * pulse) : (0.17f + 0.05f * pulse)));
                rt->FillEllipse(D2D1::Ellipse(tCenter, sz * (0.74f + 0.06f * pulse), sz * (0.74f + 0.06f * pulse)),
                                solidBrush_.Get());
                // Inner vivid red glow
                solidBrush_->SetColor(ColorFromRgba(255, 59, 48, isDark_ ? 0.40f : 0.30f));
                rt->FillEllipse(D2D1::Ellipse(tCenter, sz * (0.58f + 0.03f * pulse), sz * (0.58f + 0.03f * pulse)),
                                solidBrush_.Get());
                // Crisp pulsing red ring
                solidBrush_->SetColor(ColorFromRgba(255, 59, 48, 0.94f));
                rt->DrawEllipse(D2D1::Ellipse(tCenter, sz * (0.61f + 0.04f * pulse), sz * (0.61f + 0.04f * pulse)),
                                solidBrush_.Get(), 2.4f);
            }

            // Elastic squash-and-stretch + playful wiggle around bottom center
            const float pDrop = (trashDropAnim_ > 0.0) ? static_cast<float>(1.0 - trashDropAnim_) : -1.0f;
            const D2D1_POINT_2F binPivot = D2D1::Point2F(cx, bottom);
            float binScaleX = 1.0f;
            float binScaleY = 1.0f;
            float binAngleDeg = 0.0f;
            if (trashDragHover_ && trashDropAnim_ <= 0.0) {
                binAngleDeg = static_cast<float>(std::sin(trashHoverPhase_ * 6.5) * 4.5);
                binScaleX = 0.97f;
                binScaleY = 1.04f;
            } else if (pDrop >= 0.22f && pDrop < 0.94f) {
                const float u = (pDrop - 0.22f) / 0.72f;
                const float env = std::exp(-u * 4.2f);
                const float squash = -std::sin(u * 3.14159265f * 2.5f) * env;
                binScaleX = 1.0f - squash * 0.20f;
                binScaleY = 1.0f + squash * 0.20f;
                binAngleDeg = std::sin(u * 3.14159265f * 3.5f) * std::exp(-u * 4.0f) * 11.0f;
            }

            D2D1_MATRIX_3X2_F prevXform{};
            rt->GetTransform(&prevXform);
            rt->SetTransform(
                D2D1::Matrix3x2F::Scale(binScaleX, binScaleY, binPivot) *
                D2D1::Matrix3x2F::Rotation(binAngleDeg, binPivot) *
                prevXform);
            DrawRecycleBinVector(rt, iconRect, trashEmpty_);
            rt->SetTransform(prevXform);

            if (trashDropAnim_ > 0.0) {
                const float p = pDrop;
                // 1. Parabolic tumbling document + motion ghost (p < 0.42)
                if (p < 0.42f) {
                    const float t = p / 0.42f;
                    auto drawDoc = [&](float tt, float alphaMul) {
                        const float easeIn = tt * tt;
                        const float docX = cx - 16.0f * (1.0f - tt);
                        const float docY = (top - 30.0f) - 10.0f * std::sin(tt * 3.14159265f)
                            + ((top + sz * 0.24f) - (top - 30.0f)) * easeIn;
                        const float docSz = 16.0f - 10.5f * easeIn;
                        const float angleDeg = -24.0f + 58.0f * tt;
                        const float fade = (tt < 0.78f) ? 0.98f : (0.98f * (1.0f - (tt - 0.78f) / 0.22f));
                        const float docAlpha = fade * alphaMul;
                        const D2D1_RECT_F docRc = D2D1::RectF(
                            docX - docSz * 0.42f, docY - docSz * 0.5f,
                            docX + docSz * 0.42f, docY + docSz * 0.5f);

                        rt->SetTransform(
                            D2D1::Matrix3x2F::Rotation(angleDeg, D2D1::Point2F(docX, docY)) *
                            prevXform);
                        solidBrush_->SetColor(ColorFromRgba(255, 255, 255, docAlpha));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(docRc, 2.5f, 2.5f), solidBrush_.Get());
                        solidBrush_->SetColor(ColorFromRgba(255, 59, 48, docAlpha * 0.95f));
                        rt->DrawRoundedRectangle(D2D1::RoundedRect(docRc, 2.5f, 2.5f), solidBrush_.Get(), 1.2f);
                        if (docSz > 7.5f) {
                            rt->DrawLine(
                                D2D1::Point2F(docRc.left + 2.0f, docRc.top + docSz * 0.35f),
                                D2D1::Point2F(docRc.right - 2.0f, docRc.top + docSz * 0.35f),
                                solidBrush_.Get(), 1.0f);
                            rt->DrawLine(
                                D2D1::Point2F(docRc.left + 2.0f, docRc.top + docSz * 0.62f),
                                D2D1::Point2F(docRc.right - 2.8f, docRc.top + docSz * 0.62f),
                                solidBrush_.Get(), 1.0f);
                        }
                        rt->SetTransform(prevXform);
                    };

                    if (t > 0.10f) {
                        drawDoc(t - 0.10f, 0.32f);
                    }
                    drawDoc(t, 1.0f);
                }

                // 2. Soft crimson gulp flash at bin mouth (p in [0.22, 0.46))
                if (p >= 0.22f && p < 0.46f) {
                    const float f = (p - 0.22f) / 0.24f;
                    const float flashAlpha = std::sin(f * 3.14159265f) * 0.55f;
                    solidBrush_->SetColor(ColorFromRgba(255, 59, 48, flashAlpha));
                    rt->FillEllipse(
                        D2D1::Ellipse(D2D1::Point2F(cx, top + sz * 0.24f), sz * 0.34f, sz * 0.14f),
                        solidBrush_.Get());
                }

                // 3. 7 playful burst spark particles (p in [0.24, 0.94))
                if (p >= 0.24f && p < 0.94f) {
                    const float u = (p - 0.24f) / 0.70f;
                    const float easeOut = 1.0f - (1.0f - u) * (1.0f - u);
                    const float pRad = 3.2f + (0.6f - 3.2f) * u;
                    const float pAlpha = 1.0f - u;
                    const float angles[7] = {-2.55f, -2.20f, -1.85f, -1.57f, -1.28f, -0.94f, -0.58f};
                    const float speeds[7] = {34.0f, 44.0f, 38.0f, 48.0f, 40.0f, 43.0f, 33.0f};
                    const float mouthY = top + sz * 0.22f;
                    for (int k = 0; k < 7; ++k) {
                        const float px = cx + std::cos(angles[k]) * speeds[k] * easeOut;
                        const float py = mouthY + std::sin(angles[k]) * speeds[k] * easeOut + 24.0f * u * u;
                        if (k % 3 == 0) {
                            solidBrush_->SetColor(ColorFromRgba(255, 59, 48, pAlpha));
                        } else if (k % 3 == 1) {
                            solidBrush_->SetColor(ColorFromRgba(255, 105, 97, pAlpha));
                        } else {
                            solidBrush_->SetColor(ColorFromRgba(255, 255, 255, pAlpha));
                        }
                        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), pRad, pRad), solidBrush_.Get());
                    }
                }

                // 4. Silky crimson shockwave ring (p in [0.24, 0.85))
                if (p >= 0.24f && p < 0.85f) {
                    const float r = (p - 0.24f) / 0.61f;
                    const float easeOut = 1.0f - (1.0f - r) * (1.0f - r);
                    const float ringRad = sz * (0.34f + (0.92f - 0.34f) * easeOut);
                    const D2D1_POINT_2F tCenter = D2D1::Point2F(cx, (top + bottom) * 0.5f);
                    solidBrush_->SetColor(ColorFromRgba(255, 59, 48, (1.0f - r) * 0.88f));
                    rt->DrawEllipse(D2D1::Ellipse(tCenter, ringRad, ringRad),
                                    solidBrush_.Get(), 2.8f * (1.0f - r * 0.55f));
                }
            }
        } else if (s.isSpotlight) {
            // macOS-style vibrant indigo-to-blue Spotlight search squircle icon
            const float pad = sz * 0.04f;
            const D2D1_RECT_F sq = D2D1::RectF(
                iconRect.left + pad, iconRect.top + pad,
                iconRect.right - pad, iconRect.bottom - pad);
            const float rad = (sq.right - sq.left) * 0.225f;
            const float scx = (sq.left + sq.right) * 0.5f;
            const float scy = (sq.top + sq.bottom) * 0.5f;
            const float bodySz = sq.right - sq.left;

            solidBrush_->SetColor(ColorFromRgba(0, 0, 0, isDark_ ? 0.28f : 0.14f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left, sq.top + 1.6f, sq.right, sq.bottom + 1.8f), rad, rad),
                solidBrush_.Get());

            D2D1_GRADIENT_STOP spStops[2] = {
                {0.0f, ColorFromRgba(99, 102, 241, 1.0f)},
                {1.0f, ColorFromRgba(37, 99, 235, 1.0f)},
            };
            ComPtr<ID2D1GradientStopCollection> spSc;
            if (SUCCEEDED(rt->CreateGradientStopCollection(spStops, 2, &spSc)) && spSc) {
                ComPtr<ID2D1LinearGradientBrush> spGb;
                if (SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(sq.left, sq.top), D2D1::Point2F(sq.right, sq.bottom)),
                        spSc.Get(), &spGb)) && spGb) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(sq, rad, rad), spGb.Get());
                }
            }
            solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.34f));
            rt->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left + 0.8f, sq.top + 0.8f, sq.right - 0.8f, sq.bottom - 0.8f),
                                  rad - 0.8f, rad - 0.8f),
                solidBrush_.Get(), 1.0f);

            const float rGlass = bodySz * 0.19f;
            const float stroke = (std::max)(2.0f, bodySz * 0.068f);
            const float gcx = scx - bodySz * 0.045f;
            const float gcy = scy - bodySz * 0.045f;
            solidBrush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f));
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(gcx, gcy), rGlass, rGlass), solidBrush_.Get(), stroke);
            rt->DrawLine(
                D2D1::Point2F(gcx + rGlass * 0.72f, gcy + rGlass * 0.72f),
                D2D1::Point2F(scx + bodySz * 0.24f, scy + bodySz * 0.24f),
                solidBrush_.Get(), stroke);
        } else if (s.isOrganizer) {
            // Exact v1 HubLauncherGlyph: macOS stacked-tray-box gradient icon (#38bdf8 -> #2563eb -> #4f46e5)
            const float pad = sz * 0.04f;
            const D2D1_RECT_F sq = D2D1::RectF(
                iconRect.left + pad, iconRect.top + pad,
                iconRect.right - pad, iconRect.bottom - pad);
            const float w = sq.right - sq.left;
            const float rad = w * (11.0f / 44.0f);
            const float scx = (sq.left + sq.right) * 0.5f;
            const float scy = (sq.top + sq.bottom) * 0.5f;
            auto ux = [&](float v) { return sq.left + ((v - 2.0f) / 44.0f) * w; };
            auto uy = [&](float v) { return sq.top + ((v - 2.0f) / 44.0f) * w; };
            auto us = [&](float v) { return (v / 44.0f) * w; };

            if (organizerDragHover_) {
                solidBrush_->SetColor(ColorFromRgba(37, 99, 235, isDark_ ? 0.36f : 0.24f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), sz * 0.68f, sz * 0.68f), solidBrush_.Get());
                solidBrush_->SetColor(ColorFromRgba(56, 189, 248, 0.94f));
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), sz * 0.62f, sz * 0.62f), solidBrush_.Get(), 2.2f);
            }

            solidBrush_->SetColor(ColorFromRgba(0, 0, 0, isDark_ ? 0.28f : 0.14f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left, sq.top + 1.6f, sq.right, sq.bottom + 1.8f), rad, rad),
                solidBrush_.Get());

            D2D1_GRADIENT_STOP oStops[3] = {
                {0.0f,  ColorFromRgba(56, 189, 248, 1.0f)},
                {0.52f, ColorFromRgba(37, 99, 235, 1.0f)},
                {1.0f,  ColorFromRgba(79, 70, 229, 1.0f)},
            };
            ComPtr<ID2D1GradientStopCollection> oSc;
            if (SUCCEEDED(rt->CreateGradientStopCollection(oStops, 3, &oSc)) && oSc) {
                ComPtr<ID2D1LinearGradientBrush> oGb;
                if (SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(sq.left, sq.top), D2D1::Point2F(sq.right, sq.bottom)),
                        oSc.Get(), &oGb)) && oGb) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(sq, rad, rad), oGb.Get());
                }
            }
            solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.28f));
            rt->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left + 0.8f, sq.top + 0.8f, sq.right - 0.8f, sq.bottom - 0.8f),
                                  rad - 0.8f, rad - 0.8f),
                solidBrush_.Get(), 1.1f);

            // Back stacked sheet (x=13, y=11, w=22, h=5)
            solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.42f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(ux(13.0f), uy(11.0f), ux(35.0f), uy(16.0f)), us(2.5f), us(2.5f)),
                solidBrush_.Get());
            // Middle stacked sheet (x=10.5, y=16.5, w=27, h=5.5)
            solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.68f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(ux(10.5f), uy(16.5f), ux(37.5f), uy(22.0f)), us(2.75f), us(2.75f)),
                solidBrush_.Get());
            // Front pure-white main tray box (x=8, y=22.5, w=32, h=15.5)
            solidBrush_->SetColor(ColorFromRgba(255, 255, 255, 0.99f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(ux(8.0f), uy(22.5f), ux(40.0f), uy(38.0f)), us(3.8f), us(3.8f)),
                solidBrush_.Get());
            // Centered handle pill cutout (x=17.6, y=26.7, w=12.8, h=2.8)
            solidBrush_->SetColor(ColorFromRgba(37, 99, 235, 0.94f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(ux(17.6f), uy(26.7f), ux(30.4f), uy(29.5f)), us(1.4f), us(1.4f)),
                solidBrush_.Get());

            const size_t orgCount = DesktopOrganizer::Instance().CountByCategory(OrganizeCategory::App);
            if (orgCount > 0) {
                wchar_t bTxt[16]{};
                swprintf_s(bTxt, orgCount > 99 ? L"99+" : L"%zu", orgCount);
                const float bw = (orgCount > 9) ? 20.0f : 16.0f;
                const D2D1_RECT_F badge = D2D1::RectF(sq.right - bw + 4.0f, sq.top - 4.0f, sq.right + 4.0f, sq.top + 12.0f);
                solidBrush_->SetColor(ColorFromRgba(255, 59, 48, 0.96f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(badge, 8.0f, 8.0f), solidBrush_.Get());
                solidBrush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
                if (tooltipFont_) {
                    rt->DrawTextW(bTxt, static_cast<UINT32>(wcslen(bTxt)), tooltipFont_.Get(), badge, solidBrush_.Get());
                }
            }
        } else if (s.isSettings) {
            // macOS Sequoia-style brushed-metallic Settings icon
            const float pad = sz * 0.04f;
            const D2D1_RECT_F sq = D2D1::RectF(
                iconRect.left + pad, iconRect.top + pad,
                iconRect.right - pad, iconRect.bottom - pad);
            const float rad = (sq.right - sq.left) * 0.225f;
            const float scx = (sq.left + sq.right) * 0.5f;
            const float scy = (sq.top + sq.bottom) * 0.5f;
            const float bodySz = sq.right - sq.left;

            // Soft squircle drop shadow
            solidBrush_->SetColor(ColorFromRgba(0, 0, 0, isDark_ ? 0.28f : 0.14f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left, sq.top + 1.6f, sq.right, sq.bottom + 1.8f), rad, rad),
                solidBrush_.Get());

            // Metallic silver-slate vertical gradient backdrop
            D2D1_GRADIENT_STOP bgStops[2] = {
                {0.0f, isDark_ ? ColorFromRgba(128, 134, 146, 1.0f) : ColorFromRgba(236, 240, 246, 1.0f)},
                {1.0f, isDark_ ? ColorFromRgba(72, 78, 90, 1.0f)    : ColorFromRgba(180, 188, 200, 1.0f)},
            };
            ComPtr<ID2D1GradientStopCollection> bgSc;
            if (SUCCEEDED(rt->CreateGradientStopCollection(bgStops, 2, &bgSc)) && bgSc) {
                ComPtr<ID2D1LinearGradientBrush> bgGb;
                if (SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(scx, sq.top), D2D1::Point2F(scx, sq.bottom)),
                        bgSc.Get(), &bgGb)) && bgGb) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(sq, rad, rad), bgGb.Get());
                }
            }
            // Crisp specular rim
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(255, 255, 255, 0.26f) : ColorFromRgba(255, 255, 255, 0.85f));
            rt->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left + 0.8f, sq.top + 0.8f, sq.right - 0.8f, sq.bottom - 0.8f),
                                  rad - 0.8f, rad - 0.8f),
                solidBrush_.Get(), 1.0f);

            // Recessed inner ring
            const float outerR = bodySz * 0.34f;
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(34, 38, 46, 0.72f) : ColorFromRgba(78, 86, 98, 0.45f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), outerR, outerR), solidBrush_.Get());

            // 8 precision gear teeth
            const float toothLen = bodySz * 0.095f;
            const float toothStroke = (std::max)(2.0f, bodySz * 0.088f);
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(226, 232, 240, 0.96f) : ColorFromRgba(255, 255, 255, 0.98f));
            for (int ti = 0; ti < 8; ++ti) {
                const float ang = static_cast<float>(ti) * 0.78539816f;
                const float ca = std::cos(ang);
                const float sa = std::sin(ang);
                rt->DrawLine(
                    D2D1::Point2F(scx + ca * (outerR * 0.62f), scy + sa * (outerR * 0.62f)),
                    D2D1::Point2F(scx + ca * (outerR * 0.62f + toothLen), scy + sa * (outerR * 0.62f + toothLen)),
                    solidBrush_.Get(), toothStroke);
            }
            // Gear body ring
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(214, 222, 232, 0.95f) : ColorFromRgba(248, 250, 252, 0.98f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), outerR * 0.76f, outerR * 0.76f), solidBrush_.Get());
            // Center axle hole
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(62, 68, 80, 1.0f) : ColorFromRgba(128, 138, 152, 1.0f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), outerR * 0.34f, outerR * 0.34f), solidBrush_.Get());
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(255, 255, 255, 0.30f) : ColorFromRgba(70, 78, 92, 0.40f));
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(scx, scy), outerR * 0.34f, outerR * 0.34f), solidBrush_.Get(), 0.9f);
        } else if (s.isGroupStack) {
            // Frosted 2x2 Multi-Stack mini-grid icon (locked sequoia-glass tokens)
            const float pad = sz * 0.04f;
            const D2D1_RECT_F sq = D2D1::RectF(
                iconRect.left + pad, iconRect.top + pad,
                iconRect.right - pad, iconRect.bottom - pad);
            const float bodySz = sq.right - sq.left;
            const float rad = bodySz * 0.23f;

            solidBrush_->SetColor(ColorFromRgba(0, 0, 0, isDark_ ? 0.30f : 0.14f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left, sq.top + 1.6f, sq.right, sq.bottom + 1.8f), rad, rad),
                solidBrush_.Get());

            solidBrush_->SetColor(isDark_
                ? ColorFromRgba(44, 52, 68, 0.88f)
                : ColorFromRgba(248, 250, 252, 0.90f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(sq, rad, rad), solidBrush_.Get());

            const float innerPad = bodySz * 0.14f;
            const float gap = bodySz * 0.09f;
            const float cellSz = (bodySz - innerPad * 2.0f - gap) * 0.5f;
            const float cellRad = cellSz * 0.24f;
            for (int ti = 0; ti < 4; ++ti) {
                const int col = ti % 2;
                const int row = ti / 2;
                const float lx = sq.left + innerPad + static_cast<float>(col) * (cellSz + gap);
                const float ly = sq.top + innerPad + static_cast<float>(row) * (cellSz + gap);
                const D2D1_RECT_F tile = D2D1::RectF(lx, ly, lx + cellSz, ly + cellSz);
                if (static_cast<size_t>(ti) < s.groupThumbs.size() && s.groupThumbs[static_cast<size_t>(ti)]) {
                    solidBrush_->SetColor(isDark_ ? ColorFromRgba(255, 255, 255, 0.08f) : ColorFromRgba(255, 255, 255, 0.72f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tile, cellRad, cellRad), solidBrush_.Get());
                    rt->DrawBitmap(
                        s.groupThumbs[static_cast<size_t>(ti)].Get(),
                        D2D1::RectF(tile.left + 0.6f, tile.top + 0.6f, tile.right - 0.6f, tile.bottom - 0.6f),
                        1.0f,
                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    solidBrush_->SetColor(isDark_ ? ColorFromRgba(255, 255, 255, 0.12f) : ColorFromRgba(15, 23, 42, 0.09f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tile, cellRad, cellRad), solidBrush_.Get());
                }
            }

            solidBrush_->SetColor(isDark_ ? ColorFromRgba(255, 255, 255, 0.22f) : ColorFromRgba(255, 255, 255, 0.90f));
            rt->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(sq.left + 0.7f, sq.top + 0.7f, sq.right - 0.7f, sq.bottom - 0.7f),
                                  rad - 0.7f, rad - 0.7f),
                solidBrush_.Get(), 1.0f);
            solidBrush_->SetColor(isDark_ ? ColorFromRgba(0, 0, 0, 0.35f) : ColorFromRgba(15, 23, 42, 0.10f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(sq, rad, rad), solidBrush_.Get(), 0.8f);

            const bool isOpen = (groupDrawerPopup_ && groupDrawerPopup_->IsVisible() &&
                                 groupDrawerPopup_->ActiveGroup() == s.groupName);
            if (isOpen && !isDraggedTop) {
                const float dotY = shelfBottom - 6.0f;
                solidBrush_->SetColor(ColorFromRgba(0, 122, 255, 1.0f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, dotY), 2.5f, 2.5f), solidBrush_.Get());
            }
        } else if (s.isFolderHub) {
            const bool isOpen = (folderStackPopup_ && folderStackPopup_->IsVisible());
            DrawFolderStackVector(rt, iconRect, s.displayName, isOpen);
            if (isOpen && !isDraggedTop) {
                const float dotY = shelfBottom - 6.0f;
                solidBrush_->SetColor(ColorFromRgba(0, 122, 255, 1.0f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, dotY), 2.5f, 2.5f), solidBrush_.Get());
            }
        } else if (s.hasBitmap && s.bitmap) {
            rt->DrawBitmap(
                s.bitmap.Get(),
                iconRect,
                1.0f,
                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            DrawFallbackIcon(rt, iconRect, s.displayName);
        }

        // Unread notification badge: macOS red pill (1..99+) or red dot for flash-only apps.
        AppBadgeInfo badgeInfo{};
        if (!IsSystemSlot(s) && config_.settings.dockBadgeEnabled && !isDraggedTop) {
            badgeInfo = NotificationCenter::Instance().BadgeForAppCandidates(
                s.target.exeBaseNameLower, s.target.resolvedExePath,
                s.target.launchPath, s.displayName);
            if (badgeInfo.HasBadge()) {
                if (badgeInfo.count > 0) {
                    wchar_t bTxt[16]{};
                    swprintf_s(bTxt, badgeInfo.count > 99 ? L"99+" : L"%d", badgeInfo.count);
                    const float bw = (badgeInfo.count > 99) ? 26.0f : ((badgeInfo.count > 9) ? 21.0f : 17.0f);
                    const float bh = 17.0f;
                    const D2D1_RECT_F badge = D2D1::RectF(
                        iconRect.right - bw + 5.0f,
                        iconRect.top - 5.0f,
                        iconRect.right + 5.0f,
                        iconRect.top - 5.0f + bh);
                    solidBrush_->SetColor(ColorFromRgba(255, 59, 48, 0.98f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(badge, bh * 0.5f, bh * 0.5f), solidBrush_.Get());
                    solidBrush_->SetColor(isDark_ ? ColorFromRgba(20, 24, 34, 0.85f) : ColorFromRgba(255, 255, 255, 0.95f));
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(badge, bh * 0.5f, bh * 0.5f), solidBrush_.Get(), 1.3f);
                    solidBrush_->SetColor(D2D1::ColorF(1, 1, 1, 1));
                    if (tooltipFont_) {
                        rt->DrawTextW(bTxt, static_cast<UINT32>(wcslen(bTxt)), tooltipFont_.Get(), badge, solidBrush_.Get());
                    }
                } else if (badgeInfo.dotOnly) {
                    const float bx = iconRect.right + 1.0f;
                    const float by = iconRect.top + 1.0f;
                    solidBrush_->SetColor(ColorFromRgba(255, 59, 48, 0.98f));
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), 5.0f, 5.0f), solidBrush_.Get());
                    solidBrush_->SetColor(isDark_ ? ColorFromRgba(20, 24, 34, 0.85f) : ColorFromRgba(255, 255, 255, 0.95f));
                    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), 5.0f, 5.0f), solidBrush_.Get(), 1.3f);
                }
            }
        }

        // Running / foreground / minimized indicator dot.
        if (!IsSystemSlot(s) && !isDraggedTop) {
            auto it = runningMap_.find(s.id);
            if (it != runningMap_.end()) {
                const float dotY = shelfBottom - 6.0f;
                const bool isFg = it->second.isForeground;
                const bool isMin = (it->second.status == RunningStatus::Minimized);
                const float radius = isFg ? 2.5f : 2.1f;
                if (isFg) {
                    solidBrush_->SetColor(isDark_
                        ? ColorFromRgba(96, 165, 250, 1.0f)
                        : ColorFromRgba(37, 99, 235, 1.0f));
                } else if (isMin) {
                    solidBrush_->SetColor(isDark_
                        ? ColorFromRgba(248, 250, 252, 0.45f)
                        : ColorFromRgba(15, 23, 42, 0.36f));
                } else {
                    solidBrush_->SetColor(isDark_
                        ? ColorFromRgba(248, 250, 252, 0.88f)
                        : ColorFromRgba(15, 23, 42, 0.72f));
                }
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, dotY), radius, radius), solidBrush_.Get());
            }
        }

        if (!draggingSlot_ && static_cast<int>(i) == hoveredIndex_) {
            tipX = cx;
            tipAnchorTop = (std::min)(top, shelfTop);
            tipText = s.displayName;
            if (badgeInfo.count > 0) {
                tipText += L" (" + std::to_wstring(badgeInfo.count) + L" 条未读)";
            } else if (badgeInfo.dotOnly) {
                tipText += L" (新消息)";
            }
        }
    };

    for (size_t i = 0; i < slots_.size(); ++i) {
        if (draggingSlot_ && static_cast<int>(i) == dragSlotIndex_) continue;
        const auto& s = slots_[i];
        drawOneSlot(i, static_cast<float>(centers[i] + s.visualOffsetX),
                    static_cast<float>(s.bounceOffset + s.liftOffset), false);
    }

    if (draggingSlot_ && !dragOutToDesktop_ && dragSlotIndex_ >= 0 && dragSlotIndex_ < static_cast<int>(slots_.size())) {
        const size_t di = static_cast<size_t>(dragSlotIndex_);
        drawOneSlot(di, static_cast<float>(dragCursorDipX_), static_cast<float>(slots_[di].liftOffset), true);
    }

    const bool switcherShowingForHover = (windowSwitcher_ && windowSwitcher_->visible && switcherSlotIndex_ == hoveredIndex_);
    if (!draggingSlot_ && !tipText.empty() && !switcherShowingForHover) {
        DrawTooltip(rt, tipText, tipX, tipAnchorTop, winW);
    }

    const HRESULT hr = surface_.EndDrawAndPresent(updateWindow);
    return SUCCEEDED(hr);
}

bool DockWindow::SavePreviewPng(const std::wstring& path) const {
    return SUCCEEDED(surface_.SavePng(path));
}

void DockWindow::RefreshNotificationBadges() {
    forceRedraw_ = true;
    RenderFrame(true);
    if (windowSwitcher_ && windowSwitcher_->visible) {
        UpdateWindowSwitcherForHover();
    }
}

void DockWindow::TriggerBadgeBounceForApp(const std::wstring& exeOrName) {
    if (!config_.settings.dockBadgeEnabled || exeOrName.empty()) {
        forceRedraw_ = true;
        RenderFrame(true);
        return;
    }
    const std::wstring needle = NotificationCenter::NormalizeKey(exeOrName);
    for (auto& s : slots_) {
        if (IsSystemSlot(s)) continue;
        if (NotificationCenter::NormalizeKey(s.target.exeBaseNameLower) == needle ||
            NotificationCenter::NormalizeKey(s.target.resolvedExePath) == needle ||
            NotificationCenter::NormalizeKey(s.target.launchPath) == needle ||
            NotificationCenter::NormalizeKey(s.displayName) == needle) {
            s.bounceVel = -5.2;
            animRunning_ = true;
            break;
        }
    }
    forceRedraw_ = true;
    RenderFrame(true);
}

} // namespace dg
