#include "ui/desktop_widgets.h"

#include <Windows.h>
#include <imm.h>
#include <iphlpapi.h>
#include <ShlObj.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

#include "sys/app_launcher.h"
#include "sys/desktop_organizer.h"
#include "sys/system_status.h"

using Microsoft::WRL::ComPtr;
using nlohmann::json;

namespace dg {

namespace {

constexpr float kPi = 3.14159265358979323846f;

D2D1_COLOR_F Rgba(int r, int g, int b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

std::wstring FormatRate(double kbps) {
    wchar_t buf[32]{};
    if (kbps >= 1024.0) {
        swprintf_s(buf, L"%.1f MB/s", kbps / 1024.0);
    } else if (kbps >= 10.0) {
        swprintf_s(buf, L"%.0f KB/s", kbps);
    } else {
        swprintf_s(buf, L"%.1f KB/s", (std::max)(0.0, kbps));
    }
    return buf;
}

const char* SizeToStr(WidgetSize s) {
    switch (s) {
        case WidgetSize::M: return "M";
        case WidgetSize::L: return "L";
        default: return "S";
    }
}

WidgetSize StrToSize(const std::string& s) {
    if (s == "M" || s == "m") return WidgetSize::M;
    if (s == "L" || s == "l") return WidgetSize::L;
    return WidgetSize::S;
}

RECT GetPrimaryWorkArea() {
    RECT rc{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0)) {
        rc = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    return rc;
}

bool RectsOverlap(const RECT& a, const RECT& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

HWND FindDesktopListViewHwnd() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    HWND defView = progman ? FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr) : nullptr;
    if (!defView) {
        HWND worker = nullptr;
        while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) != nullptr) {
            defView = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
            if (defView) break;
        }
    }
    return defView ? FindWindowExW(defView, nullptr, L"SysListView32", nullptr) : nullptr;
}

std::vector<RECT> CollectDesktopIconScreenRects(float scale) {
    std::vector<RECT> out;
    HWND lv = FindDesktopListViewHwnd();
    if (!lv || !IsWindow(lv)) return out;

    const auto posMap = DesktopOrganizer::SnapshotDesktopIconPositions();
    const int cellW = static_cast<int>(std::lround(88.0f * scale));
    const int cellH = static_cast<int>(std::lround(104.0f * scale));
    const int pad = static_cast<int>(std::lround(8.0f * scale));

    std::vector<POINT> seen;
    seen.reserve(posMap.size());
    for (const auto& [key, rawPt] : posMap) {
        (void)key;
        bool dup = false;
        for (const auto& s : seen) {
            if (s.x == rawPt.x && s.y == rawPt.y) { dup = true; break; }
        }
        if (dup) continue;
        seen.push_back(rawPt);
        POINT scr = rawPt;
        ClientToScreen(lv, &scr);
        out.push_back(RECT{scr.x - pad, scr.y - pad, scr.x + cellW + pad, scr.y + cellH + pad});
    }
    return out;
}

int CountOverlaps(const RECT& rc, const std::vector<RECT>& obstacles) {
    int cnt = 0;
    for (const auto& ob : obstacles) {
        if (RectsOverlap(rc, ob)) ++cnt;
    }
    return cnt;
}

struct BentoGrid {
    int unitPx = 168;
    int gapPx = 14;
    int stepPx = 182;
    int cols = 2;
    int rows = 2;
    int originX = 0;
    int originY = 0;

    BentoGrid(const RECT& wa, float scale, float unitDip, float gapDip) {
        unitPx = (std::max)(80, static_cast<int>(std::lround(unitDip * scale)));
        gapPx = (std::max)(6, static_cast<int>(std::lround(gapDip * scale)));
        stepPx = unitPx + gapPx;
        const int marginX = static_cast<int>(std::lround(28.0f * scale));
        const int minTop = wa.top + static_cast<int>(std::lround(40.0f * scale));
        const int maxBot = wa.bottom - static_cast<int>(std::lround(104.0f * scale));
        const int availW = (std::max)(unitPx * 2 + gapPx, static_cast<int>(wa.right - wa.left) - marginX * 2);
        const int availH = (std::max)(unitPx * 2 + gapPx, maxBot - minTop);
        cols = (std::max)(2, (availW + gapPx) / stepPx);
        rows = (std::max)(2, (availH + gapPx) / stepPx);
        // Right-aligned origin so the rightmost widget column aligns cleanly to wa.right - marginX.
        originX = (static_cast<int>(wa.right) - marginX) - cols * stepPx + gapPx;
        originY = minTop;
    }

    static int SpanCols(WidgetSize sz) { return (sz == WidgetSize::S) ? 1 : 2; }
    static int SpanRows(WidgetSize sz) { return (sz == WidgetSize::L) ? 2 : 1; }

    POINT CellToPos(int col, int row) const {
        return POINT{originX + col * stepPx, originY + row * stepPx};
    }

    RECT CellRect(int col, int row, WidgetSize sz) const {
        const int sc = SpanCols(sz);
        const int sr = SpanRows(sz);
        const int x = originX + col * stepPx;
        const int y = originY + row * stepPx;
        return RECT{x, y, x + sc * unitPx + (sc - 1) * gapPx, y + sr * unitPx + (sr - 1) * gapPx};
    }

    std::pair<int, int> PosToNearestCell(int x, int y, WidgetSize sz) const {
        const int maxCol = (std::max)(0, cols - SpanCols(sz));
        const int maxRow = (std::max)(0, rows - SpanRows(sz));
        const int col = static_cast<int>(std::lround(static_cast<double>(x - originX) / stepPx));
        const int row = static_cast<int>(std::lround(static_cast<double>(y - originY) / stepPx));
        return {std::clamp(col, 0, maxCol), std::clamp(row, 0, maxRow)};
    }
};

void DrawRoundedGradient(
    ID2D1DCRenderTarget* rt,
    const D2D1_RECT_F& rc,
    float radius,
    D2D1_COLOR_F c0,
    D2D1_COLOR_F c1,
    bool horizontal = false) {
    D2D1_GRADIENT_STOP stops[2] = {
        {0.0f, c0},
        {1.0f, c1},
    };
    ComPtr<ID2D1GradientStopCollection> col;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, &col)) || !col) return;
    ComPtr<ID2D1LinearGradientBrush> lg;
    const D2D1_POINT_2F p0 = D2D1::Point2F(rc.left, rc.top);
    const D2D1_POINT_2F p1 = horizontal ? D2D1::Point2F(rc.right, rc.top) : D2D1::Point2F(rc.left, rc.bottom);
    if (SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), col.Get(), &lg)) && lg) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), lg.Get());
    }
}

void DrawStrokeLine(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    D2D1_POINT_2F a,
    D2D1_POINT_2F b,
    float w,
    ID2D1StrokeStyle* st = nullptr) {
    rt->DrawLine(a, b, br, w, st);
}

// ---------------------------------------------------------------------------
// Minimal Pure-D2D Liquid Glass Context Menu (shared pattern, zero shadow blur issues)
// ---------------------------------------------------------------------------

struct WidgetMenuItem {
    UINT id = 0;
    std::wstring label;
    bool separator = false;
    bool checked = false;
    bool destructive = false;
};

struct WidgetMenuState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    std::vector<WidgetMenuItem> items;
    std::vector<D2D1_RECT_F> rects;
    bool isDark = false;
    int hoverIdx = -1;
    UINT selectedId = 0;
    bool done = false;
    bool prevLDown = true;
    bool prevRDown = true;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> font;
};

WidgetMenuState* gActiveWidgetMenu = nullptr;

LRESULT CALLBACK WidgetMenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* st = reinterpret_cast<WidgetMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    auto paint = [&]() {
        if (!st->surface.RenderTarget()) return;
        if (!st->brush) st->surface.RenderTarget()->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &st->brush);
        if (!st->font) {
            st->ctx->DWriteFactory()->CreateTextFormat(
                L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, 12.5f, L"zh-CN", &st->font);
            if (st->font) {
                st->font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                st->font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        }
        ID2D1DCRenderTarget* rt = st->surface.BeginDraw();
        if (!rt) return;
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const float w = static_cast<float>(st->surface.Width()) / scale;
        const float h = static_cast<float>(st->surface.Height()) / scale;
        const D2D1_RECT_F card = D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 1.0f);
        st->brush->SetColor(st->isDark ? Rgba(28, 34, 48, 0.94f) : Rgba(250, 252, 255, 0.95f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), st->brush.Get());
        st->brush->SetColor(st->isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.12f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), st->brush.Get(), 1.0f);

        for (size_t i = 0; i < st->items.size(); ++i) {
            const auto& it = st->items[i];
            const auto& rc = st->rects[i];
            if (it.separator) {
                st->brush->SetColor(st->isDark ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.08f));
                const float cy = (rc.top + rc.bottom) * 0.5f;
                rt->DrawLine(D2D1::Point2F(rc.left + 8.0f, cy), D2D1::Point2F(rc.right - 8.0f, cy), st->brush.Get(), 1.0f);
                continue;
            }
            if (static_cast<int>(i) == st->hoverIdx) {
                st->brush->SetColor(it.destructive ? Rgba(239, 68, 68, st->isDark ? 0.25f : 0.14f) : Rgba(0, 122, 255, st->isDark ? 0.85f : 0.90f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 7.0f, 7.0f), st->brush.Get());
            }
            if (static_cast<int>(i) == st->hoverIdx && !it.destructive) {
                st->brush->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
            } else if (it.destructive) {
                st->brush->SetColor(st->isDark ? Rgba(252, 165, 165) : Rgba(220, 38, 38));
            } else {
                st->brush->SetColor(st->isDark ? Rgba(241, 245, 249) : Rgba(15, 23, 42));
            }
            const std::wstring txt = (it.checked ? L"✓  " : L"    ") + it.label;
            rt->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), st->font.Get(),
                          D2D1::RectF(rc.left + 8.0f, rc.top, rc.right - 8.0f, rc.bottom), st->brush.Get());
        }
        st->surface.EndDrawAndPresent(true);
    };

    switch (msg) {
        case WM_CREATE:
            SetTimer(hwnd, 1, 30, nullptr);
            return 0;
        case WM_TIMER:
            if (wParam == 1) {
                const bool lDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                const bool rDown = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                if ((lDown && !st->prevLDown) || (rDown && !st->prevRDown)) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    RECT wrc{};
                    GetWindowRect(hwnd, &wrc);
                    if (!PtInRect(&wrc, pt)) {
                        st->done = true;
                    }
                }
                st->prevLDown = lDown;
                st->prevRDown = rDown;
            }
            return 0;
        case WM_CLOSE:
            st->done = true;
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            paint();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int hov = -1;
            for (size_t i = 0; i < st->items.size(); ++i) {
                if (!st->items[i].separator && PtInRectF(st->rects[i], dx, dy)) {
                    hov = static_cast<int>(i);
                    break;
                }
            }
            if (hov != st->hoverIdx) {
                st->hoverIdx = hov;
                paint();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (size_t i = 0; i < st->items.size(); ++i) {
                if (!st->items[i].separator && PtInRectF(st->rects[i], dx, dy)) {
                    st->selectedId = st->items[i].id;
                    break;
                }
            }
            st->done = true;
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) { st->done = true; return 0; }
            break;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

UINT RunWidgetGlassMenu(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    POINT screenPt,
    const std::vector<WidgetMenuItem>& items) {
    if (gActiveWidgetMenu) {
        gActiveWidgetMenu->done = true;
        return 0;
    }
    WidgetMenuState st;
    st.ctx = &ctx;
    st.items = items;
    st.isDark = isDark;
    st.prevLDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    st.prevRDown = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const float wDip = 176.0f;
    float y = 7.0f;
    for (const auto& it : items) {
        if (it.separator) {
            st.rects.push_back(D2D1::RectF(7.0f, y, wDip - 7.0f, y + 9.0f));
            y += 9.0f;
        } else {
            st.rects.push_back(D2D1::RectF(6.0f, y, wDip - 6.0f, y + 30.0f));
            y += 30.0f;
        }
    }
    const float hDip = y + 7.0f;
    const int pxW = static_cast<int>(std::ceil(wDip * scale));
    const int pxH = static_cast<int>(std::ceil(hDip * scale));
    const RECT wa = GetPrimaryWorkArea();
    int x = std::clamp<int>(screenPt.x, wa.left + 6, wa.right - pxW - 6);
    int wy = std::clamp<int>(screenPt.y, wa.top + 6, wa.bottom - pxH - 6);

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_WidgetMenu",
            L"WidgetMenu",
            x, wy, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &WidgetMenuWndProc,
            &st))) {
        return 0;
    }
    st.surface.SetDpi(dpi);
    ShowWindow(st.surface.Handle(), SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    PostMessageW(st.surface.Handle(), WM_PAINT, 0, 0);

    gActiveWidgetMenu = &st;
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    gActiveWidgetMenu = nullptr;
    KillTimer(st.surface.Handle(), 1);
    st.surface.Destroy();
    return st.selectedId;
}

// ---------------------------------------------------------------------------
// Minimal Pure-D2D Input Modal for Adding Todo Item (with blinking caret)
// ---------------------------------------------------------------------------

struct TodoInputState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    std::wstring title;
    std::wstring text;
    bool isDark = false;
    bool accepted = false;
    bool done = false;
    bool caretVisible = true;
    int hoverBtn = 0; // 1 = cancel, 2 = ok
    D2D1_RECT_F inputRc{};
    D2D1_RECT_F cancelRc{};
    D2D1_RECT_F okRc{};
    ComPtr<ID2D1SolidColorBrush> br;
    ComPtr<IDWriteTextFormat> fTitle;
    ComPtr<IDWriteTextFormat> fBody;
    ComPtr<IDWriteTextFormat> fBtn;

    float MeasureTextWidth() const {
        if (text.empty() || !ctx || !ctx->DWriteFactory() || !fBody) return 0.0f;
        ComPtr<IDWriteTextLayout> tl;
        if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), fBody.Get(), 600.0f, 34.0f, &tl)) && tl) {
            DWRITE_TEXT_METRICS tm{};
            tl->GetMetrics(&tm);
            return tm.widthIncludingTrailingWhitespace;
        }
        return 0.0f;
    }

    mutable bool syncingIme = false;

    void SyncImePos(HWND hwnd) const {
        if (!hwnd || syncingIme) return;
        syncingIme = true;
        HIMC himc = ImmGetContext(hwnd);
        if (!himc) {
            syncingIme = false;
            return;
        }
        const float scale = surface.Scale() > 0.0f ? surface.Scale() : 1.0f;
        const float textW = MeasureTextWidth();
        const float maxW = (std::max)(10.0f, inputRc.right - inputRc.left - 22.0f);
        const int pxX = static_cast<int>(std::lround((inputRc.left + 10.0f + (std::min)(textW, maxW)) * scale));
        const int pxTop = static_cast<int>(std::lround((inputRc.top + 8.0f) * scale));
        const int pxBot = static_cast<int>(std::lround((inputRc.bottom + 4.0f) * scale));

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
        syncingIme = false;
    }
};

LRESULT CALLBACK TodoInputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* st = reinterpret_cast<TodoInputState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;

    auto paint = [&]() {
        if (!st->surface.RenderTarget()) return;
        if (!st->br) st->surface.RenderTarget()->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &st->br);
        auto mk = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha) {
            if (out) return;
            st->ctx->DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                       DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(ha);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        mk(st->fTitle, 14.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(st->fBody, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(st->fBtn, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);

        ID2D1DCRenderTarget* rt = st->surface.BeginDraw();
        if (!rt) return;
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const float w = static_cast<float>(st->surface.Width()) / scale;
        const float h = static_cast<float>(st->surface.Height()) / scale;
        const D2D1_RECT_F card = D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 1.0f);
        st->br->SetColor(st->isDark ? Rgba(24, 30, 44, 0.96f) : Rgba(248, 250, 254, 0.98f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), st->br.Get());
        st->br->SetColor(st->isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.12f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), st->br.Get(), 1.0f);

        st->br->SetColor(st->isDark ? Rgba(248, 250, 252) : Rgba(15, 23, 42));
        rt->DrawTextW(st->title.c_str(), static_cast<UINT32>(st->title.size()), st->fTitle.Get(),
                      D2D1::RectF(20.0f, 16.0f, w - 20.0f, 40.0f), st->br.Get());

        st->inputRc = D2D1::RectF(20.0f, 50.0f, w - 20.0f, 84.0f);
        st->br->SetColor(st->isDark ? Rgba(15, 23, 42, 0.72f) : Rgba(255, 255, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->inputRc, 9.0f, 9.0f), st->br.Get());
        st->br->SetColor(Rgba(0, 122, 255, 0.85f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(st->inputRc, 9.0f, 9.0f), st->br.Get(), 1.4f);

        const D2D1_RECT_F txtRc = D2D1::RectF(st->inputRc.left + 10.0f, st->inputRc.top, st->inputRc.right - 10.0f, st->inputRc.bottom);
        float textW = 0.0f;
        if (!st->text.empty()) {
            st->br->SetColor(st->isDark ? Rgba(248, 250, 252) : Rgba(15, 23, 42));
            rt->DrawTextW(st->text.c_str(), static_cast<UINT32>(st->text.size()), st->fBody.Get(), txtRc, st->br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(st->ctx->DWriteFactory()->CreateTextLayout(
                    st->text.c_str(), static_cast<UINT32>(st->text.size()), st->fBody.Get(), 600.0f, 34.0f, &tl)) && tl) {
                DWRITE_TEXT_METRICS tm{};
                tl->GetMetrics(&tm);
                textW = tm.widthIncludingTrailingWhitespace;
            }
        }
        if (st->caretVisible) {
            const float cx = (std::min)(txtRc.left + textW + 1.5f, txtRc.right - 2.0f);
            st->br->SetColor(Rgba(0, 122, 255, 1.0f));
            rt->DrawLine(D2D1::Point2F(cx, st->inputRc.top + 8.0f), D2D1::Point2F(cx, st->inputRc.bottom - 8.0f), st->br.Get(), 1.8f);
        }

        st->okRc = D2D1::RectF(w - 94.0f, h - 46.0f, w - 20.0f, h - 16.0f);
        st->cancelRc = D2D1::RectF(st->okRc.left - 82.0f, h - 46.0f, st->okRc.left - 8.0f, h - 16.0f);
        st->br->SetColor(st->hoverBtn == 1 ? (st->isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f))
                                           : (st->isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->cancelRc, 8.0f, 8.0f), st->br.Get());
        st->br->SetColor(st->isDark ? Rgba(241, 245, 249) : Rgba(15, 23, 42));
        rt->DrawTextW(L"取消", 2, st->fBtn.Get(), st->cancelRc, st->br.Get());

        st->br->SetColor(st->hoverBtn == 2 ? Rgba(0, 110, 235) : Rgba(0, 122, 255));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->okRc, 8.0f, 8.0f), st->br.Get());
        st->br->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        rt->DrawTextW(L"添加", 2, st->fBtn.Get(), st->okRc, st->br.Get());

        st->surface.EndDrawAndPresent(true);
        st->SyncImePos(hwnd);
    };

    switch (msg) {
        case WM_CREATE:
            SetTimer(hwnd, 1, 530, nullptr);
            return 0;
        case WM_SETFOCUS:
        case WM_IME_SETCONTEXT:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
            st->caretVisible = true;
            st->SyncImePos(hwnd);
            break;
        case WM_TIMER:
            if (wParam == 1) {
                st->caretVisible = !st->caretVisible;
                paint();
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            paint();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SETCURSOR: {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            if (PtInRectF(st->inputRc, pt.x / scale, pt.y / scale)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            break;
        }
        case WM_CHAR:
            if (wParam == VK_BACK) {
                if (!st->text.empty()) st->text.pop_back();
                st->caretVisible = true;
                paint();
                st->SyncImePos(hwnd);
                return 0;
            }
            if (wParam == VK_RETURN) {
                st->accepted = true;
                st->done = true;
                return 0;
            }
            if (wParam >= 32 && st->text.size() < 48) {
                st->text.push_back(static_cast<wchar_t>(wParam));
                st->caretVisible = true;
                paint();
                st->SyncImePos(hwnd);
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            break;
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int h = PtInRectF(st->cancelRc, dx, dy) ? 1 : (PtInRectF(st->okRc, dx, dy) ? 2 : 0);
            if (h != st->hoverBtn) { st->hoverBtn = h; paint(); }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PtInRectF(st->okRc, dx, dy)) { st->accepted = true; st->done = true; }
            else if (PtInRectF(st->cancelRc, dx, dy)) { st->done = true; }
            return 0;
        }
        case WM_CLOSE:
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowAddTodoModal(D2DContext& ctx, HINSTANCE hInstance, bool isDark, float dpi, std::wstring& outText) {
    TodoInputState st;
    st.ctx = &ctx;
    st.title = L"添加待办事项";
    st.isDark = isDark;
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const int pxW = static_cast<int>(std::ceil(340.0f * scale));
    const int pxH = static_cast<int>(std::ceil(148.0f * scale));
    const RECT wa = GetPrimaryWorkArea();
    const int x = (wa.left + wa.right - pxW) / 2;
    const int y = (wa.top + wa.bottom - pxH) / 2;

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_WidgetTodoInput",
            L"添加待办事项",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &TodoInputWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(dpi);
    ShowWindow(st.surface.Handle(), SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    st.SyncImePos(st.surface.Handle());
    PostMessageW(st.surface.Handle(), WM_PAINT, 0, 0);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(st.surface.Handle(), 1);
    st.surface.Destroy();
    if (st.accepted && !st.text.empty()) {
        outText = st.text;
        return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// DesktopWidgetsManager
// ---------------------------------------------------------------------------

DesktopWidgetsManager::DesktopWidgetsManager(D2DContext& ctx) : ctx_(ctx) {
    cards_[0].kind = WidgetKind::Clock;   cards_[0].key = "clock";   cards_[0].owner = this;
    cards_[1].kind = WidgetKind::Weather; cards_[1].key = "weather"; cards_[1].owner = this;
    cards_[2].kind = WidgetKind::Monitor; cards_[2].key = "monitor"; cards_[2].owner = this;
    cards_[3].kind = WidgetKind::Todo;    cards_[3].key = "todo";    cards_[3].owner = this;
    cpuHistory_.assign(60, 0);
}

DesktopWidgetsManager::~DesktopWidgetsManager() {
    Destroy();
}

std::wstring DesktopWidgetsManager::StateFilePath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock-native";
        CoTaskMemFree(appData);
    } else {
        dir = std::filesystem::temp_directory_path() / L"deskgrid-dock-native";
    }
    return (dir / L"widgets-state.json").wstring();
}

D2D1_SIZE_F DesktopWidgetsManager::SizeDipFor(WidgetSize sz) {
    switch (sz) {
        case WidgetSize::M: return D2D1::SizeF(kUnitDip * 2.0f + kGapDip, kUnitDip);
        case WidgetSize::L: return D2D1::SizeF(kUnitDip * 2.0f + kGapDip, kUnitDip * 2.0f + kGapDip);
        default:            return D2D1::SizeF(kUnitDip, kUnitDip);
    }
}

void DesktopWidgetsManager::LoadState() {
    hasSavedPositions_ = false;
    todos_.clear();
    const std::filesystem::path fp(StateFilePath());
    std::ifstream in(fp, std::ios::binary);
    bool hadTodosKey = false;
    if (in.is_open()) {
        try {
            json root;
            in >> root;
            if (root.contains("cards") && root["cards"].is_object()) {
                for (auto& c : cards_) {
                    if (root["cards"].contains(c.key) && root["cards"][c.key].is_object()) {
                        const auto& jc = root["cards"][c.key];
                        c.enabled = jc.value("enabled", true);
                        c.size = StrToSize(jc.value("size", "S"));
                        c.x = jc.value("x", 0);
                        c.y = jc.value("y", 0);
                        hasSavedPositions_ = true;
                    }
                }
            }
            if (root.contains("todos") && root["todos"].is_array()) {
                hadTodosKey = true;
                for (const auto& t : root["todos"]) {
                    if (t.is_object()) {
                        WidgetTodoItem item;
                        item.text = AppLauncher::Utf8ToWide(t.value("text", ""));
                        item.done = t.value("done", false);
                        if (!item.text.empty()) todos_.push_back(std::move(item));
                    }
                }
            }
        } catch (...) {
        }
    }
    if (!hadTodosKey) {
        todos_ = {
            {L"体验 S / M / L 卡片切换", false},
            {L"右键菜单可添加待办事项", false},
            {L"设置顶栏天气位置后同步", false},
        };
    }
}

void DesktopWidgetsManager::SaveState() const {
    const std::filesystem::path fp(StateFilePath());
    std::error_code ec;
    std::filesystem::create_directories(fp.parent_path(), ec);
    json cardsJson = json::object();
    for (const auto& c : cards_) {
        cardsJson[c.key] = {
            {"enabled", c.enabled},
            {"size", SizeToStr(c.size)},
            {"x", c.x},
            {"y", c.y},
        };
    }
    json todosJson = json::array();
    for (const auto& t : todos_) {
        todosJson.push_back({{"text", AppLauncher::WideToUtf8(t.text)}, {"done", t.done}});
    }
    json root = {{"version", 1}, {"cards", std::move(cardsJson)}, {"todos", std::move(todosJson)}};
    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        const std::string text = root.dump(2);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
}

void DesktopWidgetsManager::ApplyDefaultLayout() {
    const RECT wa = GetPrimaryWorkArea();
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const BentoGrid grid(wa, scale, kUnitDip, kGapDip);
    const auto obstacles = CollectDesktopIconScreenRects(scale);

    int bestCol = (std::max)(0, grid.cols - 2);
    int bestRow = 0;
    int bestHits = INT_MAX;

    auto evalCell = [&](int col, int row) -> bool {
        const int c = std::clamp(col, 0, (std::max)(0, grid.cols - 2));
        const int r = std::clamp(row, 0, (std::max)(0, grid.rows - 2));
        const RECT blockRc = grid.CellRect(c, r, WidgetSize::L); // 2x2 block bounds
        const int hits = CountOverlaps(blockRc, obstacles);
        if (hits < bestHits) {
            bestHits = hits;
            bestCol = c;
            bestRow = r;
        }
        return bestHits == 0;
    };

    // Preferred unobstructed grid zones: top-right, bottom-right, shifted-left top-right, top-left.
    bool foundClear = evalCell(grid.cols - 2, 0)
                   || evalCell(grid.cols - 2, grid.rows - 2)
                   || evalCell(grid.cols - 4, 0)
                   || evalCell(0, 0);

    if (!foundClear) {
        for (int r = 0; r <= grid.rows - 2 && !foundClear; ++r) {
            for (int c = grid.cols - 2; c >= 0 && !foundClear; --c) {
                foundClear = evalCell(c, r);
            }
        }
    }

    const POINT p0 = grid.CellToPos(bestCol, bestRow);
    const POINT p1 = grid.CellToPos(bestCol + 1, bestRow);
    const POINT p2 = grid.CellToPos(bestCol, bestRow + 1);
    const POINT p3 = grid.CellToPos(bestCol + 1, bestRow + 1);
    cards_[0].size = WidgetSize::S; cards_[0].enabled = true; cards_[0].x = p0.x; cards_[0].y = p0.y;
    cards_[1].size = WidgetSize::S; cards_[1].enabled = true; cards_[1].x = p1.x; cards_[1].y = p1.y;
    cards_[2].size = WidgetSize::S; cards_[2].enabled = true; cards_[2].x = p2.x; cards_[2].y = p2.y;
    cards_[3].size = WidgetSize::S; cards_[3].enabled = true; cards_[3].x = p3.x; cards_[3].y = p3.y;
}

void DesktopWidgetsManager::ResetDefaultPositions() {
    ApplyDefaultLayout();
    for (auto& c : cards_) {
        c.enabled = true;
        if (enabled_) {
            CreateOrUpdateCardWindow(c);
            RenderCard(c, true);
        }
    }
    EnsureTickTimer();
    EnforceDesktopIconExclusion(true);
    SaveState();
    if (callbacks_.onCardVisibilityChanged) {
        callbacks_.onCardVisibilityChanged();
    }
}

void DesktopWidgetsManager::OnDisplayOrDpiChanged() {
    if (!initialized_ || !enabled_ || handlingDisplayChange_) return;
    handlingDisplayChange_ = true;
    HideTodoTooltip();
    int firstEnabled = -1;
    for (int i = 0; i < 4; ++i) {
        if (cards_[i].enabled) {
            CreateOrUpdateCardWindow(cards_[i]);
            if (firstEnabled < 0) firstEnabled = i;
        }
    }
    if (firstEnabled >= 0) {
        ResolveOverlap(cards_[firstEnabled]);
    }
    for (auto& c : cards_) {
        if (c.enabled && c.created) {
            RenderCard(c, true);
        }
    }
    EnsureTickTimer();
    EnforceDesktopIconExclusion(true);
    SaveState();
    handlingDisplayChange_ = false;
}

bool DesktopWidgetsManager::IsCardEnabled(WidgetKind kind) const {
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= 4) return false;
    return cards_[idx].enabled;
}

void DesktopWidgetsManager::SetCardEnabled(WidgetKind kind, bool enabled) {
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= 4) return;
    WidgetCard& c = cards_[idx];
    if (c.enabled == enabled && (!enabled_ || (enabled == c.created))) return;
    c.enabled = enabled;
    if (enabled_) {
        if (c.enabled) {
            if (c.kind == WidgetKind::Weather) RefreshWeatherState(false);
            if (c.kind == WidgetKind::Monitor) SampleMonitorMetrics();
            CreateOrUpdateCardWindow(c);
            ResolveOverlap(c);
            RenderCard(c, true);
            EnforceDesktopIconExclusion(true);
        } else {
            DestroyCardWindow(c);
        }
        EnsureTickTimer();
    }
    SaveState();
    if (callbacks_.onCardVisibilityChanged) {
        callbacks_.onCardVisibilityChanged();
    }
}

void DesktopWidgetsManager::EnsureTickTimer() {
    if (!enabled_) {
        if (tickHostHwnd_ && IsWindow(tickHostHwnd_)) {
            KillTimer(tickHostHwnd_, kTimerTick);
        }
        tickHostHwnd_ = nullptr;
        return;
    }
    HWND target = nullptr;
    for (auto& c : cards_) {
        if (c.enabled && c.created && c.surface.Handle()) {
            target = c.surface.Handle();
            break;
        }
    }
    if (!target) {
        if (tickHostHwnd_ && IsWindow(tickHostHwnd_)) {
            KillTimer(tickHostHwnd_, kTimerTick);
        }
        tickHostHwnd_ = nullptr;
        return;
    }
    if (tickHostHwnd_ != target) {
        if (tickHostHwnd_ && IsWindow(tickHostHwnd_)) {
            KillTimer(tickHostHwnd_, kTimerTick);
        }
        tickHostHwnd_ = target;
        SetTimer(tickHostHwnd_, kTimerTick, 1000, nullptr);
    }
}

bool DesktopWidgetsManager::Initialize(
    HINSTANCE hInstance,
    bool isDark,
    bool enabled,
    DesktopWidgetsCallbacks callbacks) {
    hInstance_ = hInstance;
    isDark_ = isDark;
    enabled_ = enabled;
    callbacks_ = std::move(callbacks);
    initialized_ = true;

    LoadState();
    if (!hasSavedPositions_) {
        ApplyDefaultLayout();
    }
    SampleMonitorMetrics();
    RefreshWeatherState(false);

    if (enabled_) {
        for (auto& c : cards_) {
            if (c.enabled) {
                CreateOrUpdateCardWindow(c);
            }
        }
        ResolveOverlap(cards_[0]);
        for (auto& c : cards_) {
            if (c.enabled && c.created) {
                RenderCard(c, true);
            }
        }
        EnforceDesktopIconExclusion(true);
        SaveState();
    }
    EnsureTickTimer();
    return true;
}

void DesktopWidgetsManager::Destroy() {
    if (!initialized_) return;
    if (tickHostHwnd_ && IsWindow(tickHostHwnd_)) {
        KillTimer(tickHostHwnd_, kTimerTick);
    }
    tickHostHwnd_ = nullptr;
    HideTodoTooltip();
    for (auto& c : cards_) {
        DestroyCardWindow(c);
    }
    ReleaseFonts();
    initialized_ = false;
}

void DesktopWidgetsManager::SetEnabled(bool enabled) {
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    if (enabled_) {
        RefreshWeatherState(false);
        SampleMonitorMetrics();
        for (auto& c : cards_) {
            if (c.enabled) {
                CreateOrUpdateCardWindow(c);
                RenderCard(c, true);
            }
        }
        EnsureTickTimer();
        EnforceDesktopIconExclusion(true);
    } else {
        if (tickHostHwnd_ && IsWindow(tickHostHwnd_)) {
            KillTimer(tickHostHwnd_, kTimerTick);
        }
        tickHostHwnd_ = nullptr;
        for (auto& c : cards_) {
            DestroyCardWindow(c);
        }
    }
}

void DesktopWidgetsManager::SetDarkTheme(bool isDark, bool redraw) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (redraw && enabled_) {
        for (auto& c : cards_) {
            if (c.created) RenderCard(c, true);
        }
    }
}

void DesktopWidgetsManager::RefreshWeather() {
    RefreshWeatherState(false);
    if (enabled_ && cards_[1].created) {
        RenderCard(cards_[1], true);
    }
}

void DesktopWidgetsManager::RefreshWeatherState(bool triggerFetch) {
    const auto mode = CalendarWeather::Instance().GetLocationMode();
    weather_ = CalendarWeather::Instance().GetCachedWeather();
    weather_.locationMode = mode;
    if (triggerFetch && mode != LocationMode::Unset && cards_[1].surface.Handle()) {
        CalendarWeather::Instance().RefreshWeatherAsync(cards_[1].surface.Handle(), kWmWeatherDone, false);
    } else if (mode != LocationMode::Unset && !weather_.loaded && cards_[1].surface.Handle()) {
        CalendarWeather::Instance().RefreshWeatherAsync(cards_[1].surface.Handle(), kWmWeatherDone, false);
    }
}

void DesktopWidgetsManager::SampleMonitorMetrics() {
    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (GetSystemTimes(&idleFt, &kernelFt, &userFt)) {
        auto to64 = [](const FILETIME& ft) -> uint64_t {
            return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        };
        const uint64_t idle = to64(idleFt);
        const uint64_t kernel = to64(kernelFt);
        const uint64_t user = to64(userFt);
        if (prevKernel_ > 0 || prevUser_ > 0) {
            const uint64_t dIdle = idle - prevIdle_;
            const uint64_t dTotal = (kernel - prevKernel_) + (user - prevUser_);
            if (dTotal > 0) {
                const double busy = static_cast<double>(dTotal - (std::min)(dIdle, dTotal)) / static_cast<double>(dTotal);
                mon_.cpuPct = std::clamp(static_cast<int>(std::lround(busy * 100.0)), 0, 100);
            }
        }
        prevIdle_ = idle;
        prevKernel_ = kernel;
        prevUser_ = user;
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        mon_.memPct = static_cast<int>(ms.dwMemoryLoad);
        mon_.memFreeGb = static_cast<double>(ms.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0);
    }

    const BatteryState bs = SystemStatus::Instance().GetBatteryState();
    mon_.hasBattery = bs.hasBattery;
    mon_.batPct = bs.percent;
    mon_.batCharging = bs.charging;

    ULARGE_INTEGER avail{}, total{}, freeB{};
    if (GetDiskFreeSpaceExW(L"C:\\", &avail, &total, &freeB) && total.QuadPart > 0) {
        const double used = static_cast<double>(total.QuadPart - freeB.QuadPart) / static_cast<double>(total.QuadPart);
        mon_.diskPct = std::clamp(static_cast<int>(std::lround(used * 100.0)), 0, 100);
    }

    DWORD size = 0;
    if (GetIfTable(nullptr, &size, FALSE) == ERROR_INSUFFICIENT_BUFFER && size > 0 && size < 2 * 1024 * 1024) {
        std::vector<BYTE> buf(size);
        auto* tbl = reinterpret_cast<MIB_IFTABLE*>(buf.data());
        if (GetIfTable(tbl, &size, FALSE) == NO_ERROR) {
            uint64_t rx = 0, tx = 0;
            for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
                const auto& row = tbl->table[i];
                if (row.dwType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                rx += row.dwInOctets;
                tx += row.dwOutOctets;
            }
            const ULONGLONG now = GetTickCount64();
            if (prevNetAt_ > 0 && now > prevNetAt_) {
                const double dtSec = static_cast<double>(now - prevNetAt_) / 1000.0;
                if (dtSec >= 0.25 && rx >= prevRxBytes_ && tx >= prevTxBytes_) {
                    mon_.downKbps = (static_cast<double>(rx - prevRxBytes_) / 1024.0) / dtSec;
                    mon_.upKbps = (static_cast<double>(tx - prevTxBytes_) / 1024.0) / dtSec;
                }
            }
            prevRxBytes_ = rx;
            prevTxBytes_ = tx;
            prevNetAt_ = now;
        }
    }

    if (!cpuHistory_.empty()) {
        cpuHistory_.erase(cpuHistory_.begin());
        cpuHistory_.push_back(mon_.cpuPct);
    }
}

void DesktopWidgetsManager::ClampCardToWorkArea(WidgetCard& card) {
    const RECT wa = GetPrimaryWorkArea();
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const D2D1_SIZE_F sz = SizeDipFor(card.size);
    const int wPx = static_cast<int>(std::lround(sz.width * scale));
    const int hPx = static_cast<int>(std::lround(sz.height * scale));
    const int minTop = wa.top + static_cast<int>(std::lround(32.0f * scale));
    const int maxBot = wa.bottom - static_cast<int>(std::lround(88.0f * scale));
    card.x = std::clamp(card.x, static_cast<int>(wa.left + 8), (std::max)(static_cast<int>(wa.left + 8), static_cast<int>(wa.right - wPx - 8)));
    card.y = std::clamp(card.y, minTop, (std::max)(minTop, maxBot - hPx));
}

void DesktopWidgetsManager::ResolveOverlap(WidgetCard& moved) {
    const RECT wa = GetPrimaryWorkArea();
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const int gap = static_cast<int>(std::lround(kGapDip * scale));
    const int snapThresh = static_cast<int>(std::lround(22.0f * scale));
    const int minTop = wa.top + static_cast<int>(std::lround(36.0f * scale));
    const int maxBot = wa.bottom - static_cast<int>(std::lround(96.0f * scale));

    auto sizePxOf = [&](const WidgetCard& c) -> SIZE {
        const D2D1_SIZE_F sz = SizeDipFor(c.size);
        return SIZE{static_cast<LONG>(std::lround(sz.width * scale)), static_cast<LONG>(std::lround(sz.height * scale))};
    };
    auto rectAt = [](int x, int y, SIZE sz) -> RECT {
        return RECT{x, y, x + sz.cx, y + sz.cy};
    };
    auto applyPos = [&](WidgetCard& c) {
        if (!c.created || !c.surface.Handle()) return;
        c.surface.SyncPosition(c.x, c.y);
        SetWindowPos(c.surface.Handle(), HWND_BOTTOM, c.x, c.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    };
    auto overlapsAny = [](const RECT& r, const std::vector<RECT>& list) {
        for (const auto& p : list) {
            if (RectsOverlap(r, p)) return true;
        }
        return false;
    };

    const auto obstacles = CollectDesktopIconScreenRects(scale);

    // Step A: Figma/macOS-style magnetic edge & small-gap (14 DIP) snap for `moved`.
    // Allows free fine positioning anywhere — NO forced full-card jumps!
    if (moved.enabled && moved.created) {
        ClampCardToWorkArea(moved);
        const SIZE mSz = sizePxOf(moved);
        int bestDx = snapThresh + 1;
        int snapX = moved.x;
        int bestDy = snapThresh + 1;
        int snapY = moved.y;

        auto testX = [&](int candX) {
            const int d = std::abs(candX - moved.x);
            if (d <= snapThresh && d < bestDx) { bestDx = d; snapX = candX; }
        };
        auto testY = [&](int candY) {
            const int d = std::abs(candY - moved.y);
            if (d <= snapThresh && d < bestDy) { bestDy = d; snapY = candY; }
        };

        for (const auto& o : cards_) {
            if (&o == &moved || !o.enabled || !o.created) continue;
            const RECT orRc = rectAt(o.x, o.y, sizePxOf(o));
            testX(orRc.left);                   // left edge flush
            testX(orRc.right - mSz.cx);         // right edge flush
            testX(orRc.right + gap);            // dock right with exact small gap
            testX(orRc.left - mSz.cx - gap);    // dock left with exact small gap

            testY(orRc.top);                    // top edge flush
            testY(orRc.bottom - mSz.cy);        // bottom edge flush
            testY(orRc.bottom + gap);           // dock below with exact small gap
            testY(orRc.top - mSz.cy - gap);     // dock above with exact small gap
        }
        moved.x = snapX;
        moved.y = snapY;
        ClampCardToWorkArea(moved);
    }

    // Step B: Free-coordinate zero-overlap placement (desktop icons strictly higher priority).
    auto placeAvoidingAll = [&](WidgetCard& c, const std::vector<RECT>& placed) {
        const SIZE sz = sizePxOf(c);
        const int origX = c.x;
        const int origY = c.y;
        ClampCardToWorkArea(c);
        const int minX = static_cast<int>(wa.left + 8);
        const int maxX = (std::max)(minX, static_cast<int>(wa.right - sz.cx - 8));
        const int maxY = (std::max)(minTop, maxBot - static_cast<int>(sz.cy));

        const RECT curRc = rectAt(c.x, c.y, sz);
        if (!overlapsAny(curRc, placed) && CountOverlaps(curRc, obstacles) == 0) {
            applyPos(c);
            return rectAt(c.x, c.y, sz);
        }

        bool found = false;
        int bestX = c.x;
        int bestY = c.y;
        long long bestScore = (1LL << 60);

        auto tryCandidate = [&](int cx, int cy) {
            const int px = std::clamp(cx, minX, maxX);
            const int py = std::clamp(cy, minTop, maxY);
            const RECT cand = rectAt(px, py, sz);
            if (!overlapsAny(cand, placed)) {
                const long long dist = std::llabs(static_cast<long long>(px) - origX) +
                                       std::llabs(static_cast<long long>(py) - origY);
                const long long score = static_cast<long long>(CountOverlaps(cand, obstacles)) * 1000000LL + dist;
                if (!found || score < bestScore) {
                    found = true;
                    bestScore = score;
                    bestX = px;
                    bestY = py;
                }
            }
        };

        for (const auto& p : placed) {
            if (!RectsOverlap(curRc, p)) continue;
            tryCandidate(p.left, p.bottom + gap);
            tryCandidate(p.left - sz.cx - gap, p.top);
            tryCandidate(p.right + gap, p.top);
            tryCandidate(p.left, p.top - sz.cy - gap);
            tryCandidate(p.right - sz.cx, p.bottom + gap);
            tryCandidate(p.right - sz.cx, p.top - sz.cy - gap);
            tryCandidate(p.left - sz.cx - gap, p.bottom - sz.cy);
            tryCandidate(p.right + gap, p.bottom - sz.cy);
        }
        for (const auto& ob : obstacles) {
            if (!RectsOverlap(curRc, ob)) continue;
            tryCandidate(ob.right + gap, origY);
            tryCandidate(ob.left - sz.cx - gap, origY);
            tryCandidate(origX, ob.bottom + gap);
            tryCandidate(origX, ob.top - sz.cy - gap);
        }
        if (!found || bestScore >= 1000000LL) {
            const int step = (std::max)(16, static_cast<int>(std::lround(20.0f * scale)));
            for (int y = minTop; y <= maxY; y += step) {
                for (int x = maxX; x >= minX; x -= step) {
                    tryCandidate(x, y);
                }
            }
        }
        c.x = bestX;
        c.y = bestY;
        applyPos(c);
        return rectAt(c.x, c.y, sz);
    };

    std::vector<RECT> placed;
    if (moved.enabled && moved.created) {
        placed.push_back(placeAvoidingAll(moved, placed));
    }
    for (auto& c : cards_) {
        if (&c == &moved || !c.enabled || !c.created) continue;
        placed.push_back(placeAvoidingAll(c, placed));
    }
}

void DesktopWidgetsManager::EnforceDesktopIconExclusion(bool forceAll) {
    // Desktop icons & files have strictly higher priority than widgets.
    // NEVER move desktop icons — if an icon now occupies a widget's space, the WIDGET yields instead!
    if (!enabled_) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    (void)forceAll;
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const auto obstacles = CollectDesktopIconScreenRects(scale);
    if (obstacles.empty()) return;

    for (auto& c : cards_) {
        if (!c.enabled || !c.created || !c.surface.Handle()) continue;
        RECT rc{};
        if (GetWindowRect(c.surface.Handle(), &rc) && CountOverlaps(rc, obstacles) > 0) {
            ResolveOverlap(c);
            SaveState();
            return;
        }
    }
}

void DesktopWidgetsManager::CreateOrUpdateCardWindow(WidgetCard& card) {
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const D2D1_SIZE_F szDip = SizeDipFor(card.size);
    const int wPx = static_cast<int>(std::lround(szDip.width * scale));
    const int hPx = static_cast<int>(std::lround(szDip.height * scale));
    ClampCardToWorkArea(card);

    if (!card.created) {
        const std::wstring cls = L"DeskGridNativeV2_Widget_" + AppLauncher::Utf8ToWide(card.key);
        if (FAILED(card.surface.Create(
                ctx_, hInstance_,
                cls.c_str(),
                L"DeskGrid Widget",
                card.x, card.y, wPx, hPx,
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                &DesktopWidgetsManager::CardWndProc,
                &card))) {
            return;
        }
        card.created = true;
        card.surface.SetDpi(dpi);
        card.surface.SyncPosition(card.x, card.y);
        SetWindowPos(card.surface.Handle(), HWND_BOTTOM, card.x, card.y, wPx, hPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        card.surface.SetDpi(dpi);
        card.surface.SyncPosition(card.x, card.y);
        card.surface.Resize(wPx, hPx);
        SetWindowPos(card.surface.Handle(), HWND_BOTTOM, card.x, card.y, wPx, hPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

void DesktopWidgetsManager::DestroyCardWindow(WidgetCard& card) {
    if (card.surface.Handle() && card.surface.Handle() == tickHostHwnd_) {
        KillTimer(tickHostHwnd_, kTimerTick);
        tickHostHwnd_ = nullptr;
    }
    if (card.kind == WidgetKind::Todo && card.surface.Handle()) {
        KillTimer(card.surface.Handle(), kTimerTodoTip);
        hoverTodoIdx_ = -1;
        hoverTodoTruncated_ = false;
        HideTodoTooltip();
    }
    card.brush.Reset();
    if (card.created) {
        card.surface.Destroy();
        card.created = false;
    }
}

void DesktopWidgetsManager::HideTodoTooltip() {
    if (todoTipVisible_ && todoTipSurface_.Handle()) {
        ShowWindow(todoTipSurface_.Handle(), SW_HIDE);
    }
    todoTipVisible_ = false;
}

void DesktopWidgetsManager::ShowTodoTooltip(
    const WidgetCard& card,
    const std::wstring& fullText,
    const D2D1_RECT_F& rowRectDip) {
    if (fullText.empty() || !card.surface.Handle()) return;
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!dw) return;

    const float scale = card.surface.Scale() > 0.0f ? card.surface.Scale() : 1.0f;
    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(dw->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"zh-CN", &fmt)) || !fmt) {
        return;
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    const float maxTextW = 248.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dw->CreateTextLayout(
            fullText.c_str(), static_cast<UINT32>(fullText.size()),
            fmt.Get(), maxTextW, 400.0f, &tl)) || !tl) {
        return;
    }
    DWRITE_TEXT_METRICS tm{};
    tl->GetMetrics(&tm);

    const float padX = 12.0f;
    const float padY = 9.0f;
    const float wDip = std::clamp(tm.widthIncludingTrailingWhitespace + padX * 2.0f + 4.0f, 80.0f, maxTextW + padX * 2.0f + 4.0f);
    const float hDip = (std::max)(34.0f, tm.height + padY * 2.0f);
    const int pxW = static_cast<int>(std::ceil(wDip * scale));
    const int pxH = static_cast<int>(std::ceil(hDip * scale));

    POINT anchorTop{
        static_cast<LONG>(std::lround(rowRectDip.left * scale)),
        static_cast<LONG>(std::lround(rowRectDip.top * scale))
    };
    POINT anchorBot{
        static_cast<LONG>(std::lround(rowRectDip.left * scale)),
        static_cast<LONG>(std::lround(rowRectDip.bottom * scale))
    };
    ClientToScreen(card.surface.Handle(), &anchorTop);
    ClientToScreen(card.surface.Handle(), &anchorBot);

    const RECT wa = GetPrimaryWorkArea();
    int x = std::clamp<int>(anchorTop.x, wa.left + 8, (std::max)(static_cast<int>(wa.left + 8), static_cast<int>(wa.right - pxW - 8)));
    int y = anchorTop.y - pxH - static_cast<int>(std::lround(6.0f * scale));
    if (y < wa.top + 8) {
        y = anchorBot.y + static_cast<int>(std::lround(6.0f * scale));
    }

    if (!todoTipSurface_.Handle()) {
        if (FAILED(todoTipSurface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_WidgetTodoTip",
                L"TodoPreview",
                x, y, pxW, pxH,
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                nullptr, nullptr))) {
            return;
        }
    } else {
        todoTipSurface_.Resize(pxW, pxH);
    }
    todoTipSurface_.SetDpi(card.surface.Dpi());
    todoTipSurface_.SyncPosition(x, y);

    ID2D1DCRenderTarget* rt = todoTipSurface_.BeginDraw();
    if (!rt) return;
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    ComPtr<ID2D1SolidColorBrush> br;
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);
    const D2D1_RECT_F box = D2D1::RectF(0.8f, 0.8f, wDip - 0.8f, hDip - 0.8f);
    br->SetColor(isDark_ ? Rgba(24, 30, 44, 0.96f) : Rgba(250, 252, 255, 0.97f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(box, 11.0f, 11.0f), br.Get());
    br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.22f) : Rgba(15, 23, 42, 0.14f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 11.0f, 11.0f), br.Get(), 1.0f);

    br->SetColor(isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.95f));
    rt->DrawTextW(fullText.c_str(), static_cast<UINT32>(fullText.size()), fmt.Get(),
                  D2D1::RectF(padX, padY, wDip - padX, hDip - padY), br.Get());

    todoTipSurface_.EndDrawAndPresent(true);
    SetWindowPos(todoTipSurface_.Handle(), HWND_TOPMOST, x, y, pxW, pxH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    todoTipVisible_ = true;
}

LRESULT CALLBACK DesktopWidgetsManager::CardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* card = reinterpret_cast<WidgetCard*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!card || !card->owner) return DefWindowProcW(hwnd, msg, wParam, lParam);
    return card->owner->HandleCardMessage(*card, hwnd, msg, wParam, lParam);
}

LRESULT DesktopWidgetsManager::HandleCardMessage(WidgetCard& card, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = card.surface.Scale() > 0.0f ? card.surface.Scale() : 1.0f;

    switch (msg) {
        case WM_WINDOWPOSCHANGING: {
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            if (wp && !(wp->flags & SWP_NOZORDER)) {
                wp->hwndInsertAfter = HWND_BOTTOM;
            }
            return 0;
        }
        case WM_MOVE: {
            if (!card.dragging && IsWindow(hwnd)) {
                RECT wr{};
                if (GetWindowRect(hwnd, &wr)) {
                    card.x = wr.left;
                    card.y = wr.top;
                    card.surface.SyncPosition(wr.left, wr.top);
                }
            }
            return 0;
        }
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            if (hwnd == tickHostHwnd_ || !tickHostHwnd_) {
                OnDisplayOrDpiChanged();
            }
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_TIMER:
            if (wParam == kTimerTick && hwnd == tickHostHwnd_) {
                ++tickCounter_;
                SampleMonitorMetrics();
                if (tickCounter_ % 600 == 0) {
                    RefreshWeatherState(true);
                }
                for (auto& c : cards_) {
                    if (c.created && c.enabled) {
                        RenderCard(c, true);
                    }
                }
                if (tickCounter_ % 2 == 0) {
                    EnforceDesktopIconExclusion(false);
                }
            } else if (wParam == kTimerTodoTip && card.kind == WidgetKind::Todo) {
                KillTimer(hwnd, kTimerTodoTip);
                if (hoverTodoIdx_ >= 0 && hoverTodoIdx_ < static_cast<int>(todos_.size()) &&
                    hoverTodoTruncated_ && !card.dragging && !gActiveWidgetMenu) {
                    ShowTodoTooltip(card, todos_[static_cast<size_t>(hoverTodoIdx_)].text, hoverTodoRect_);
                }
            }
            return 0;
        case kWmWeatherDone:
            weather_ = CalendarWeather::Instance().GetCachedWeather();
            if (cards_[1].created) RenderCard(cards_[1], true);
            return 0;
        case WM_MOUSEMOVE: {
            if (card.dragging) {
                if (card.kind == WidgetKind::Todo) {
                    KillTimer(hwnd, kTimerTodoTip);
                    HideTodoTooltip();
                    hoverTodoIdx_ = -1;
                }
                POINT cur{};
                GetCursorPos(&cur);
                card.x = card.dragStartWin.x + (cur.x - card.dragStartCursor.x);
                card.y = card.dragStartWin.y + (cur.y - card.dragStartCursor.y);
                ClampCardToWorkArea(card);
                card.surface.SyncPosition(card.x, card.y);
                SetWindowPos(hwnd, HWND_BOTTOM, card.x, card.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                return 0;
            }
            if (card.kind == WidgetKind::Todo) {
                if (!card.hovering) {
                    card.hovering = true;
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                }
                const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
                const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
                int hitIdx = -1;
                bool hitTrunc = false;
                D2D1_RECT_F hitRc{};
                for (auto it = card.hits.rbegin(); it != card.hits.rend(); ++it) {
                    if (it->id == "todo-toggle" && PtInRectF(it->rect, dx, dy)) {
                        hitIdx = it->index;
                        hitTrunc = it->truncated;
                        hitRc = it->rect;
                        break;
                    }
                }
                if (hitIdx != hoverTodoIdx_) {
                    KillTimer(hwnd, kTimerTodoTip);
                    HideTodoTooltip();
                    hoverTodoIdx_ = hitIdx;
                    hoverTodoTruncated_ = hitTrunc;
                    hoverTodoRect_ = hitRc;
                    if (hoverTodoIdx_ >= 0 && hoverTodoTruncated_) {
                        SetTimer(hwnd, kTimerTodoTip, 800, nullptr);
                    }
                }
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            card.hovering = false;
            if (card.kind == WidgetKind::Todo) {
                KillTimer(hwnd, kTimerTodoTip);
                hoverTodoIdx_ = -1;
                hoverTodoTruncated_ = false;
                HideTodoTooltip();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            if (card.kind == WidgetKind::Todo) {
                KillTimer(hwnd, kTimerTodoTip);
                HideTodoTooltip();
            }
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = card.hits.rbegin(); it != card.hits.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
                if (it->id == "cal-prev") {
                    --calMonthOffset_;
                    if (calMonthOffset_ < -12) { calMonthOffset_ = 11; --calYearOffset_; }
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "cal-next") {
                    ++calMonthOffset_;
                    if (calMonthOffset_ > 11) { calMonthOffset_ = 0; ++calYearOffset_; }
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "cal-today") {
                    calYearOffset_ = 0;
                    calMonthOffset_ = 0;
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "wx-setup") {
                    if (callbacks_.onOpenWeatherLocation) callbacks_.onOpenWeatherLocation();
                    return 0;
                }
                if (it->id == "todo-toggle" && it->index >= 0 && it->index < static_cast<int>(todos_.size())) {
                    todos_[static_cast<size_t>(it->index)].done = !todos_[static_cast<size_t>(it->index)].done;
                    SaveState();
                    RenderCard(card, true);
                    return 0;
                }
            }
            card.dragging = true;
            GetCursorPos(&card.dragStartCursor);
            card.dragStartWin = POINT{card.x, card.y};
            SetCapture(hwnd);
            return 0;
        }
        case WM_LBUTTONUP:
            if (card.dragging) {
                card.dragging = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                ResolveOverlap(card);
                EnforceDesktopIconExclusion(true);
                SaveState();
            }
            return 0;
        case WM_RBUTTONUP: {
            if (card.kind == WidgetKind::Todo) {
                KillTimer(hwnd, kTimerTodoTip);
                HideTodoTooltip();
            }
            if (gActiveWidgetMenu) {
                gActiveWidgetMenu->done = true;
                return 0;
            }
            POINT pt{};
            GetCursorPos(&pt);
            ShowCardContextMenu(card, pt);
            return 0;
        }
        case WM_CAPTURECHANGED:
            card.dragging = false;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DesktopWidgetsManager::ShowCardContextMenu(WidgetCard& card, POINT screenPt) {
    std::vector<WidgetMenuItem> items = {
        {1, L"小卡片 (S)", false, card.size == WidgetSize::S},
        {2, L"中卡片 (M)", false, card.size == WidgetSize::M},
        {3, L"大卡片 (L)", false, card.size == WidgetSize::L},
        {0, L"", true},
    };
    if (card.kind == WidgetKind::Weather) {
        items.push_back({10, L"设置天气地区…"});
        items.push_back({0, L"", true});
    } else if (card.kind == WidgetKind::Todo) {
        items.push_back({20, L"添加待办事项…"});
        items.push_back({21, L"清除已完成"});
        items.push_back({22, L"清空全部待办", false, false, true});
        items.push_back({0, L"", true});
    }
    items.push_back({30, L"重置默认位置"});
    items.push_back({31, L"隐藏此组件", false, false, true});

    const UINT cmd = RunWidgetGlassMenu(ctx_, hInstance_, isDark_, card.surface.Dpi(), screenPt, items);
    if (cmd == 1 || cmd == 2 || cmd == 3) {
        card.size = (cmd == 3) ? WidgetSize::L : (cmd == 2 ? WidgetSize::M : WidgetSize::S);
        CreateOrUpdateCardWindow(card);
        ResolveOverlap(card);
        RenderCard(card, true);
        EnforceDesktopIconExclusion(true);
        SaveState();
    } else if (cmd == 10) {
        if (callbacks_.onOpenWeatherLocation) callbacks_.onOpenWeatherLocation();
    } else if (cmd == 20) {
        std::wstring text;
        if (ShowAddTodoModal(ctx_, hInstance_, isDark_, card.surface.Dpi(), text)) {
            todos_.insert(todos_.begin(), {text, false});
            if (todos_.size() > 16) todos_.resize(16);
            SaveState();
            RenderCard(card, true);
        }
    } else if (cmd == 21) {
        todos_.erase(std::remove_if(todos_.begin(), todos_.end(), [](const WidgetTodoItem& t) { return t.done; }), todos_.end());
        SaveState();
        RenderCard(card, true);
    } else if (cmd == 22) {
        todos_.clear();
        SaveState();
        RenderCard(card, true);
    } else if (cmd == 30) {
        ResetDefaultPositions();
    } else if (cmd == 31) {
        SetCardEnabled(card.kind, false);
    }
}

void DesktopWidgetsManager::EnsureFonts() {
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!dw) return;
    auto mk = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha, DWRITE_PARAGRAPH_ALIGNMENT pa = DWRITE_PARAGRAPH_ALIGNMENT_CENTER, bool ellipsis = false) {
        if (out) return;
        dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
        if (out) {
            out->SetTextAlignment(ha);
            out->SetParagraphAlignment(pa);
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
    mk(fontKicker_, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontTimeBig_, 36.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontTimeMed_, 26.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontTempBig_, 36.0f, DWRITE_FONT_WEIGHT_LIGHT, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontTitle_, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontBody_, 11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontBodyL_, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontSmall_, 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontTiny_, 9.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
    mk(fontTinyCenter_, 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontDayNum_, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontDayTag_, 8.2f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontValCenter_, 10.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontValRight_, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
    mk(fontPill_, 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DesktopWidgetsManager::ReleaseFonts() {
    fontKicker_.Reset(); fontTimeBig_.Reset(); fontTimeMed_.Reset(); fontTempBig_.Reset();
    fontTitle_.Reset(); fontBody_.Reset(); fontBodyL_.Reset(); fontSmall_.Reset();
    fontTiny_.Reset(); fontTinyCenter_.Reset(); fontDayNum_.Reset(); fontDayTag_.Reset();
    fontValCenter_.Reset(); fontValRight_.Reset(); fontPill_.Reset();
}

void DesktopWidgetsManager::DrawCardChrome(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const D2D1_RECT_F& cardRc,
    bool isDark) {
    // STRICT ZERO EXTERNAL SHADOW — fill exact card bounds only.
    // Locked user tokens: preset=sequoia-glass, radius=20, bgOpacity=0.70, borderOpacity=0.58.
    const D2D1_COLOR_F fill = isDark ? Rgba(22, 28, 42, 0.62f) : Rgba(255, 255, 255, 0.70f);
    br->SetColor(fill);
    rt->FillRoundedRectangle(D2D1::RoundedRect(cardRc, kRadiusDip, kRadiusDip), br);

    // Subtle inner top specular reflection clipped strictly inside card bounds.
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(cardRc, kRadiusDip, kRadiusDip), &geo)) && geo) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);
        const D2D1_RECT_F specRc = D2D1::RectF(cardRc.left, cardRc.top, cardRc.right, cardRc.top + (cardRc.bottom - cardRc.top) * 0.28f);
        DrawRoundedGradient(
            rt, specRc, 0.0f,
            isDark ? Rgba(255, 255, 255, 0.14f) : Rgba(255, 255, 255, 0.36f),
            D2D1::ColorF(1, 1, 1, 0.0f),
            false);
        rt->PopLayer();
    }

    // Crisp 1px inner specular border + hairline outer edge (zero drop shadow).
    const D2D1_RECT_F inRc = D2D1::RectF(cardRc.left + 0.9f, cardRc.top + 0.9f, cardRc.right - 0.9f, cardRc.bottom - 0.9f);
    br->SetColor(isDark ? Rgba(255, 255, 255, 0.28f) : Rgba(255, 255, 255, 0.76f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(inRc, kRadiusDip - 0.8f, kRadiusDip - 0.8f), br, 1.0f);

    const D2D1_RECT_F outRc = D2D1::RectF(cardRc.left + 0.4f, cardRc.top + 0.4f, cardRc.right - 0.4f, cardRc.bottom - 0.4f);
    br->SetColor(isDark ? Rgba(0, 0, 0, 0.32f) : Rgba(15, 23, 42, 0.09f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(outRc, kRadiusDip - 0.4f, kRadiusDip - 0.4f), br, 0.8f);
}

void DesktopWidgetsManager::DrawSizePill(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    WidgetCard& card,
    float w) {
    if (!card.hovering) return;
    const float pw = 66.0f, ph = 18.0f;
    const D2D1_RECT_F pill = D2D1::RectF((w - pw) * 0.5f, 6.0f, (w + pw) * 0.5f, 6.0f + ph);
    br->SetColor(isDark_ ? Rgba(15, 23, 42, 0.82f) : Rgba(30, 41, 59, 0.78f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 9.0f, 9.0f), br);

    const char* ids[3] = {"size-S", "size-M", "size-L"};
    const wchar_t* lbls[3] = {L"S", L"M", L"L"};
    const WidgetSize szs[3] = {WidgetSize::S, WidgetSize::M, WidgetSize::L};
    const float bw = (pw - 4.0f) / 3.0f;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F b = D2D1::RectF(pill.left + 2.0f + i * bw, pill.top + 2.0f, pill.left + 2.0f + (i + 1) * bw, pill.bottom - 2.0f);
        if (card.size == szs[i]) {
            br->SetColor(Rgba(0, 122, 255, 1.0f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(b, 7.0f, 7.0f), br);
            br->SetColor(D2D1::ColorF(1, 1, 1, 1));
        } else {
            br->SetColor(Rgba(241, 245, 249, 0.80f));
        }
        rt->DrawTextW(lbls[i], 1, fontPill_.Get(), b, br);
        card.hits.push_back({ids[i], b, i});
    }
}

void DesktopWidgetsManager::DrawAnalogDial(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    D2D1_POINT_2F c,
    float r,
    int hour, int minute, int second,
    bool isDark) {
    br->SetColor(isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.05f));
    rt->FillEllipse(D2D1::Ellipse(c, r, r), br);
    br->SetColor(isDark ? Rgba(255, 255, 255, 0.22f) : Rgba(15, 23, 42, 0.14f));
    rt->DrawEllipse(D2D1::Ellipse(c, r, r), br, 1.0f);

    for (int i = 0; i < 12; ++i) {
        const float a = static_cast<float>(i) * 30.0f * kPi / 180.0f;
        const float r1 = (i % 3 == 0) ? r * 0.78f : r * 0.84f;
        const float r2 = r * 0.92f;
        br->SetColor(isDark ? Rgba(248, 250, 252, (i % 3 == 0) ? 0.88f : 0.36f)
                            : Rgba(15, 23, 42, (i % 3 == 0) ? 0.82f : 0.32f));
        DrawStrokeLine(rt, br,
                       D2D1::Point2F(c.x + std::sin(a) * r1, c.y - std::cos(a) * r1),
                       D2D1::Point2F(c.x + std::sin(a) * r2, c.y - std::cos(a) * r2),
                       (i % 3 == 0) ? 1.8f : 1.0f);
    }

    const float sAng = static_cast<float>(second) * 6.0f * kPi / 180.0f;
    const float mAng = (static_cast<float>(minute) + second / 60.0f) * 6.0f * kPi / 180.0f;
    const float hAng = (static_cast<float>(hour % 12) + minute / 60.0f) * 30.0f * kPi / 180.0f;

    br->SetColor(isDark ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.92f));
    DrawStrokeLine(rt, br, c, D2D1::Point2F(c.x + std::sin(hAng) * r * 0.48f, c.y - std::cos(hAng) * r * 0.48f), 3.0f);
    DrawStrokeLine(rt, br, c, D2D1::Point2F(c.x + std::sin(mAng) * r * 0.68f, c.y - std::cos(mAng) * r * 0.68f), 2.1f);

    br->SetColor(Rgba(239, 68, 68, 1.0f));
    DrawStrokeLine(rt, br,
                   D2D1::Point2F(c.x - std::sin(sAng) * r * 0.14f, c.y + std::cos(sAng) * r * 0.14f),
                   D2D1::Point2F(c.x + std::sin(sAng) * r * 0.78f, c.y - std::cos(sAng) * r * 0.78f),
                   1.2f);
    rt->FillEllipse(D2D1::Ellipse(c, 2.8f, 2.8f), br);
}

void DesktopWidgetsManager::DrawWeatherIcon(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    const D2D1_RECT_F& rc,
    int wmoCode,
    bool isDark) {
    const float cx = (rc.left + rc.right) * 0.5f;
    const float cy = (rc.top + rc.bottom) * 0.5f;
    const float s = (std::min)(rc.right - rc.left, rc.bottom - rc.top) * 0.5f;

    const bool hasSun = (wmoCode <= 2);
    const bool hasCloud = (wmoCode >= 1);
    const bool hasRain = (wmoCode >= 51 && wmoCode <= 67) || (wmoCode >= 80 && wmoCode <= 82);

    if (hasSun) {
        br->SetColor(Rgba(251, 191, 36, 1.0f));
        const float sx = hasCloud ? cx - s * 0.22f : cx;
        const float sy = hasCloud ? cy - s * 0.20f : cy;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), s * (hasCloud ? 0.36f : 0.44f), s * (hasCloud ? 0.36f : 0.44f)), br);
    }
    if (hasCloud) {
        br->SetColor(isDark ? Rgba(241, 245, 249, 0.94f) : Rgba(148, 163, 184, 0.88f));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - s * 0.22f, cy + s * 0.16f), s * 0.32f, s * 0.28f), br);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + s * 0.10f, cy + s * 0.04f), s * 0.36f, s * 0.34f), br);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + s * 0.36f, cy + s * 0.20f), s * 0.26f, s * 0.24f), br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - s * 0.42f, cy + s * 0.16f, cx + s * 0.48f, cy + s * 0.44f), s * 0.16f, s * 0.16f), br);
    }
    if (hasRain) {
        br->SetColor(Rgba(56, 189, 248, 1.0f));
        for (int i = -1; i <= 1; ++i) {
            const float rx = cx + i * s * 0.30f;
            rt->DrawLine(D2D1::Point2F(rx, cy + s * 0.56f), D2D1::Point2F(rx - s * 0.10f, cy + s * 0.78f), br, 1.7f);
        }
    }
}

void DesktopWidgetsManager::DrawRing(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    D2D1_POINT_2F center,
    float radius,
    int pct,
    D2D1_COLOR_F color,
    const wchar_t* label,
    bool isDark) {
    br->SetColor(isDark ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.10f));
    rt->DrawEllipse(D2D1::Ellipse(center, radius, radius), br, 4.2f);

    const float clamped = std::clamp(static_cast<float>(pct), 0.0f, 100.0f);
    if (clamped > 0.5f) {
        const float startDeg = -90.0f;
        const float sweepDeg = (clamped / 100.0f) * 359.5f;
        const int segs = (std::max)(8, static_cast<int>(sweepDeg / 8.0f));
        ComPtr<ID2D1PathGeometry> path;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&path)) && path) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(path->Open(&sink)) && sink) {
                for (int i = 0; i <= segs; ++i) {
                    const float a = (startDeg + sweepDeg * (static_cast<float>(i) / segs)) * kPi / 180.0f;
                    const D2D1_POINT_2F p = D2D1::Point2F(center.x + std::cos(a) * radius, center.y + std::sin(a) * radius);
                    if (i == 0) sink->BeginFigure(p, D2D1_FIGURE_BEGIN_HOLLOW);
                    else sink->AddLine(p);
                }
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                br->SetColor(color);
                rt->DrawGeometry(path.Get(), br, 4.2f);
            }
        }
    }

    wchar_t numBuf[16]{};
    swprintf_s(numBuf, L"%d", pct);
    br->SetColor(isDark ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.94f));
    rt->DrawTextW(numBuf, static_cast<UINT32>(wcslen(numBuf)), fontValCenter_.Get(),
                  D2D1::RectF(center.x - radius, center.y - 10.0f, center.x + radius, center.y + 10.0f), br);

    br->SetColor(isDark ? Rgba(203, 213, 225, 0.78f) : Rgba(51, 65, 85, 0.76f));
    rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fontTinyCenter_.Get(),
                  D2D1::RectF(center.x - 26.0f, center.y + radius + 5.0f, center.x + 26.0f, center.y + radius + 20.0f), br);
}

void DesktopWidgetsManager::DrawClockContent(
    ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, bool previewClock) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const std::string cc = weather_.countryCode.empty() ? CalendarWeather::DetectFallbackCountryCode() : weather_.countryCode;
    const wchar_t* wds[7] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.94f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(203, 213, 225, 0.74f) : Rgba(51, 65, 85, 0.68f);

    wchar_t timeBuf[16]{};
    swprintf_s(timeBuf, L"%02d:%02d", st.wHour, st.wMinute);
    wchar_t dateBuf[40]{};
    swprintf_s(dateBuf, L"%d月%d日 %s", st.wMonth, st.wDay, wds[st.wDayOfWeek % 7]);
    const DayTag todayTag = CalendarWeather::GetDayTag(st.wYear, st.wMonth, st.wDay, cc);
    const std::wstring tagStr = todayTag.label.empty() ? L"今日" : todayTag.label;

    if (card.size == WidgetSize::S) {
        br->SetColor(muted);
        rt->DrawTextW(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), fontKicker_.Get(),
                      D2D1::RectF(14.0f, 11.0f, w - 14.0f, 27.0f), br);
        DrawAnalogDial(rt, br, D2D1::Point2F(w * 0.5f, h * 0.51f), 49.0f, st.wHour, st.wMinute, st.wSecond, isDark_);
        br->SetColor(todayTag.kind == DayTagKind::Holiday ? Rgba(220, 38, 38) : muted);
        rt->DrawTextW(tagStr.c_str(), static_cast<UINT32>(tagStr.size()), fontTinyCenter_.Get(),
                      D2D1::RectF(12.0f, h - 24.0f, w - 12.0f, h - 8.0f), br);
        return;
    }

    if (card.size == WidgetSize::M) {
        br->SetColor(muted);
        rt->DrawTextW(L"时钟 · 本地", 7, fontKicker_.Get(), D2D1::RectF(18.0f, 22.0f, 200.0f, 38.0f), br);
        br->SetColor(fg);
        rt->DrawTextW(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), fontTimeBig_.Get(), D2D1::RectF(18.0f, 44.0f, 210.0f, 94.0f), br);
        br->SetColor(fg);
        rt->DrawTextW(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), fontTitle_.Get(), D2D1::RectF(18.0f, 98.0f, 210.0f, 118.0f), br);
        br->SetColor(todayTag.kind == DayTagKind::Holiday ? Rgba(220, 38, 38) : muted);
        const std::wstring sub = todayTag.label.empty() ? CalendarWeather::RegionDisplayName(cc) : todayTag.label;
        rt->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), fontSmall_.Get(), D2D1::RectF(18.0f, 120.0f, 210.0f, 138.0f), br);
        DrawAnalogDial(rt, br, D2D1::Point2F(w - 76.0f, h * 0.5f), 54.0f, st.wHour, st.wMinute, st.wSecond, isDark_);
        return;
    }

    // LARGE (L): Full Month Calendar with Holidays & Solar Terms directly in cells!
    int viewYear = st.wYear + calYearOffset_;
    int viewMonth = st.wMonth + calMonthOffset_;
    while (viewMonth < 1) { viewMonth += 12; --viewYear; }
    while (viewMonth > 12) { viewMonth -= 12; ++viewYear; }

    wchar_t ymBuf[32]{};
    swprintf_s(ymBuf, L"%d 年 %d 月", viewYear, viewMonth);
    br->SetColor(muted);
    rt->DrawTextW(ymBuf, static_cast<UINT32>(wcslen(ymBuf)), fontKicker_.Get(), D2D1::RectF(18.0f, 14.0f, 170.0f, 30.0f), br);
    br->SetColor(fg);
    rt->DrawTextW(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), fontTimeMed_.Get(), D2D1::RectF(18.0f, 30.0f, 160.0f, 64.0f), br);

    // Month nav buttons (‹ / 今 / ›)
    const D2D1_RECT_F bNext = D2D1::RectF(w - 42.0f, 22.0f, w - 18.0f, 46.0f);
    const D2D1_RECT_F bToday = D2D1::RectF(bNext.left - 36.0f, 22.0f, bNext.left - 6.0f, 46.0f);
    const D2D1_RECT_F bPrev = D2D1::RectF(bToday.left - 30.0f, 22.0f, bToday.left - 6.0f, 46.0f);
    auto navBtn = [&](const D2D1_RECT_F& rc, const wchar_t* lbl, const char* id) {
        br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.06f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), br);
        br->SetColor(fg);
        rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fontValCenter_.Get(), rc, br);
        if (!previewClock) card.hits.push_back({id, rc, 0});
    };
    navBtn(bPrev, L"‹", "cal-prev");
    navBtn(bToday, L"今", "cal-today");
    navBtn(bNext, L"›", "cal-next");

    // Divider
    br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawLine(D2D1::Point2F(16.0f, 70.0f), D2D1::Point2F(w - 16.0f, 70.0f), br, 1.0f);

    const wchar_t* dows[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
    const float gx = 14.0f, gy = 76.0f;
    const float cw = (w - gx * 2.0f) / 7.0f;
    for (int i = 0; i < 7; ++i) {
        br->SetColor(i >= 5 ? Rgba(220, 38, 38, 0.85f) : muted);
        rt->DrawTextW(dows[i], 1, fontTinyCenter_.Get(), D2D1::RectF(gx + i * cw, gy, gx + (i + 1) * cw, gy + 18.0f), br);
    }

    // First day of month calculation
    SYSTEMTIME first{};
    first.wYear = static_cast<WORD>(viewYear);
    first.wMonth = static_cast<WORD>(viewMonth);
    first.wDay = 1;
    FILETIME ft{};
    SystemTimeToFileTime(&first, &ft);
    FileTimeToSystemTime(&ft, &first);
    const int startDow = (first.wDayOfWeek + 6) % 7; // Mon=0..Sun=6
    const int daysInMonth = [](int y, int m) {
        static const int d[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
        if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
        return d[m - 1];
    }(viewYear, viewMonth);

    const float cellH = (h - (gy + 20.0f) - 12.0f) / 6.0f;
    for (int idx = 0; idx < 42; ++idx) {
        const int day = idx - startDow + 1;
        if (day < 1 || day > daysInMonth) continue;
        const int col = idx % 7;
        const int row = idx / 7;
        const D2D1_RECT_F cell = D2D1::RectF(gx + col * cw, gy + 20.0f + row * cellH, gx + (col + 1) * cw, gy + 20.0f + (row + 1) * cellH);
        const bool isToday = (viewYear == st.wYear && viewMonth == st.wMonth && day == st.wDay);
        const DayTag tag = CalendarWeather::GetDayTag(viewYear, viewMonth, day, cc);

        if (isToday) {
            br->SetColor(Rgba(239, 68, 68, 1.0f));
            const float rr = (std::min)(cw, cellH) * 0.44f;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F((cell.left + cell.right) * 0.5f, cell.top + 12.5f), rr * 0.66f, rr * 0.66f), br);
        }

        wchar_t dbuf[8]{};
        swprintf_s(dbuf, L"%d", day);
        br->SetColor(isToday ? D2D1::ColorF(1, 1, 1, 1)
                             : (tag.kind == DayTagKind::Holiday ? Rgba(220, 38, 38) : fg));
        rt->DrawTextW(dbuf, static_cast<UINT32>(wcslen(dbuf)), fontDayNum_.Get(),
                      D2D1::RectF(cell.left, cell.top + 2.0f, cell.right, cell.top + 23.0f), br);

        if (!tag.label.empty()) {
            const D2D1_COLOR_F tagClr = isToday
                ? Rgba(220, 38, 38, 0.95f)
                : (tag.kind == DayTagKind::Holiday ? Rgba(220, 38, 38, 0.92f)
                                                   : (isDark_ ? Rgba(125, 211, 252, 0.95f) : Rgba(2, 132, 199, 0.95f)));
            br->SetColor(tagClr);
            rt->DrawTextW(tag.label.c_str(), static_cast<UINT32>(tag.label.size()), fontDayTag_.Get(),
                          D2D1::RectF(cell.left - 2.0f, cell.top + 22.0f, cell.right + 2.0f, cell.bottom - 1.0f),
                          br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
}

void DesktopWidgetsManager::DrawWeatherContent(
    ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, const WeatherSnapshot& wx) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.94f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(203, 213, 225, 0.74f) : Rgba(51, 65, 85, 0.68f);
    const D2D1_COLOR_F accent = isDark_ ? Rgba(96, 165, 250, 1.0f) : Rgba(0, 102, 220, 1.0f);

    if (wx.locationMode == LocationMode::Unset) {
        br->SetColor(muted);
        rt->DrawTextW(L"实时天气", 4, fontKicker_.Get(), D2D1::RectF(14.0f, 12.0f, w - 14.0f, 28.0f), br);
        DrawWeatherIcon(rt, br, D2D1::RectF(w * 0.5f - 22.0f, h * 0.5f - 36.0f, w * 0.5f + 22.0f, h * 0.5f + 8.0f), 2, isDark_);
        br->SetColor(fg);
        rt->DrawTextW(L"未设置位置", 5, fontDayNum_.Get(), D2D1::RectF(12.0f, h * 0.5f + 10.0f, w - 12.0f, h * 0.5f + 30.0f), br);
        const D2D1_RECT_F btn = D2D1::RectF(w * 0.5f - 62.0f, h - 42.0f, w * 0.5f + 62.0f, h - 16.0f);
        br->SetColor(isDark_ ? Rgba(0, 122, 255, 0.28f) : Rgba(0, 122, 255, 0.14f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(btn, 13.0f, 13.0f), br);
        br->SetColor(accent);
        rt->DrawTextW(L"点击设置或授权", 7, fontTinyCenter_.Get(), btn, br);
        card.hits.push_back({"wx-setup", btn, 0});
        return;
    }

    const std::wstring city = wx.city.empty() ? L"正在加载…" : wx.city;
    wchar_t tempBuf[16]{};
    swprintf_s(tempBuf, L"%.0f°", wx.tempC);
    wchar_t hlBuf[48]{};
    swprintf_s(hlBuf, L"最高 %.0f° · 最低 %.0f°", wx.tempMaxC, wx.tempMinC);
    const std::wstring cond = wx.conditionText.empty() ? (wx.loading ? L"更新中…" : L"—") : wx.conditionText;

    if (card.size == WidgetSize::S) {
        br->SetColor(fg);
        rt->DrawTextW(city.c_str(), static_cast<UINT32>(city.size()), fontTitle_.Get(), D2D1::RectF(14.0f, 14.0f, w - 58.0f, 34.0f), br);
        DrawWeatherIcon(rt, br, D2D1::RectF(w - 56.0f, 14.0f, w - 14.0f, 56.0f), wx.wmoCode, isDark_);
        br->SetColor(fg);
        rt->DrawTextW(tempBuf, static_cast<UINT32>(wcslen(tempBuf)), fontTempBig_.Get(), D2D1::RectF(14.0f, 40.0f, 118.0f, 92.0f), br);
        br->SetColor(fg);
        rt->DrawTextW(cond.c_str(), static_cast<UINT32>(cond.size()), fontBody_.Get(), D2D1::RectF(14.0f, h - 46.0f, w - 14.0f, h - 26.0f), br);
        br->SetColor(muted);
        rt->DrawTextW(hlBuf, static_cast<UINT32>(wcslen(hlBuf)), fontSmall_.Get(), D2D1::RectF(14.0f, h - 28.0f, w - 14.0f, h - 10.0f), br);
        return;
    }

    // M & L header
    br->SetColor(muted);
    const std::wstring k = city + (card.size == WidgetSize::L ? L" · 5 日预报" : L" · 实时天气");
    rt->DrawTextW(k.c_str(), static_cast<UINT32>(k.size()), fontKicker_.Get(), D2D1::RectF(16.0f, 14.0f, w - 70.0f, 30.0f), br);
    br->SetColor(fg);
    rt->DrawTextW(tempBuf, static_cast<UINT32>(wcslen(tempBuf)), fontTempBig_.Get(), D2D1::RectF(16.0f, 30.0f, 110.0f, 76.0f), br);
    br->SetColor(muted);
    wchar_t subBuf[64]{};
    swprintf_s(subBuf, L"%s  ·  体感 %.0f°  湿度 %d%%", cond.c_str(), wx.feelsLikeC, wx.humidity);
    rt->DrawTextW(subBuf, static_cast<UINT32>(wcslen(subBuf)), fontSmall_.Get(), D2D1::RectF(108.0f, 46.0f, w - 66.0f, 68.0f), br);
    DrawWeatherIcon(rt, br, D2D1::RectF(w - 60.0f, 20.0f, w - 16.0f, 64.0f), wx.wmoCode, isDark_);

    br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawLine(D2D1::Point2F(16.0f, 82.0f), D2D1::Point2F(w - 16.0f, 82.0f), br, 1.0f);

    const size_t nDays = (std::min)(wx.daily.size(), static_cast<size_t>(5));
    if (card.size == WidgetSize::M) {
        const float colW = (w - 32.0f) / 5.0f;
        for (size_t i = 0; i < nDays; ++i) {
            const auto& d = wx.daily[i];
            const float cx = 16.0f + i * colW;
            br->SetColor(muted);
            rt->DrawTextW(d.dayLabel.c_str(), static_cast<UINT32>(d.dayLabel.size()), fontTinyCenter_.Get(),
                          D2D1::RectF(cx, 90.0f, cx + colW, 108.0f), br);
            DrawWeatherIcon(rt, br, D2D1::RectF(cx + colW * 0.5f - 11.0f, 110.0f, cx + colW * 0.5f + 11.0f, 132.0f), d.wmoCode, isDark_);
            wchar_t tbuf[16]{};
            swprintf_s(tbuf, L"%.0f°", d.tempMaxC);
            br->SetColor(fg);
            rt->DrawTextW(tbuf, static_cast<UINT32>(wcslen(tbuf)), fontValCenter_.Get(),
                          D2D1::RectF(cx, 136.0f, cx + colW, 156.0f), br);
        }
        return;
    }

    // LARGE (L): 5-day macOS gradient temperature range bars
    double globalMin = 100.0, globalMax = -100.0;
    for (size_t i = 0; i < nDays; ++i) {
        globalMin = (std::min)(globalMin, wx.daily[i].tempMinC);
        globalMax = (std::max)(globalMax, wx.daily[i].tempMaxC);
    }
    const double span = (std::max)(1.0, globalMax - globalMin);
    const float rowH = (h - 102.0f - 14.0f) / 5.0f;
    for (size_t i = 0; i < nDays; ++i) {
        const auto& d = wx.daily[i];
        const float ry = 98.0f + i * rowH;
        br->SetColor(fg);
        rt->DrawTextW(d.dayLabel.c_str(), static_cast<UINT32>(d.dayLabel.size()), fontBody_.Get(),
                      D2D1::RectF(18.0f, ry, 62.0f, ry + rowH), br);
        DrawWeatherIcon(rt, br, D2D1::RectF(66.0f, ry + rowH * 0.5f - 11.0f, 88.0f, ry + rowH * 0.5f + 11.0f), d.wmoCode, isDark_);

        wchar_t loBuf[12]{}, hiBuf[12]{};
        swprintf_s(loBuf, L"%.0f°", d.tempMinC);
        swprintf_s(hiBuf, L"%.0f°", d.tempMaxC);
        br->SetColor(muted);
        rt->DrawTextW(loBuf, static_cast<UINT32>(wcslen(loBuf)), fontValRight_.Get(), D2D1::RectF(94.0f, ry, 124.0f, ry + rowH), br);

        const D2D1_RECT_F track = D2D1::RectF(132.0f, ry + rowH * 0.5f - 3.0f, w - 58.0f, ry + rowH * 0.5f + 3.0f);
        br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.10f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(track, 3.0f, 3.0f), br);
        const float tw = track.right - track.left;
        const float f0 = static_cast<float>((d.tempMinC - globalMin) / span);
        const float f1 = static_cast<float>((d.tempMaxC - globalMin) / span);
        DrawRoundedGradient(rt, D2D1::RectF(track.left + tw * f0, track.top, track.left + tw * (std::max)(f0 + 0.08f, f1), track.bottom),
                            3.0f, Rgba(56, 189, 248), Rgba(251, 146, 60), true);

        br->SetColor(fg);
        rt->DrawTextW(hiBuf, static_cast<UINT32>(wcslen(hiBuf)), fontValRight_.Get(), D2D1::RectF(w - 54.0f, ry, w - 18.0f, ry + rowH), br);
    }
}

void DesktopWidgetsManager::DrawMonitorContent(
    ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, const MonitorSnapshot& mon) {
    // STRICT RULE: ZERO refresh rate text anywhere in this widget!
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.94f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(203, 213, 225, 0.74f) : Rgba(51, 65, 85, 0.68f);

    if (card.size == WidgetSize::S) {
        br->SetColor(muted);
        rt->DrawTextW(L"系统状态", 4, fontKicker_.Get(), D2D1::RectF(14.0f, 12.0f, w - 14.0f, 28.0f), br);
        const float cy = h * 0.50f;
        DrawRing(rt, br, D2D1::Point2F(36.0f, cy), 18.5f, mon.cpuPct, Rgba(14, 165, 233), L"CPU", isDark_);
        DrawRing(rt, br, D2D1::Point2F(w * 0.5f, cy), 18.5f, mon.memPct, Rgba(139, 92, 246), L"内存", isDark_);
        DrawRing(rt, br, D2D1::Point2F(w - 36.0f, cy), 18.5f, mon.batPct, Rgba(16, 185, 129), mon.hasBattery ? L"电量" : L"磁盘", isDark_);
        wchar_t foot[32]{};
        swprintf_s(foot, L"可用内存 %.1f GB", mon.memFreeGb);
        br->SetColor(muted);
        rt->DrawTextW(foot, static_cast<UINT32>(wcslen(foot)), fontTinyCenter_.Get(), D2D1::RectF(10.0f, h - 26.0f, w - 10.0f, h - 10.0f), br);
        return;
    }

    if (card.size == WidgetSize::M) {
        br->SetColor(muted);
        rt->DrawTextW(L"性能监控", 4, fontKicker_.Get(), D2D1::RectF(16.0f, 14.0f, 170.0f, 30.0f), br);
        const float cy = h * 0.54f;
        DrawRing(rt, br, D2D1::Point2F(44.0f, cy), 21.0f, mon.cpuPct, Rgba(14, 165, 233), L"CPU", isDark_);
        DrawRing(rt, br, D2D1::Point2F(104.0f, cy), 21.0f, mon.memPct, Rgba(139, 92, 246), L"内存", isDark_);
        DrawRing(rt, br, D2D1::Point2F(164.0f, cy), 21.0f, mon.batPct, Rgba(16, 185, 129), mon.hasBattery ? L"电量" : L"磁盘", isDark_);

        br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.08f));
        rt->DrawLine(D2D1::Point2F(204.0f, 24.0f), D2D1::Point2F(204.0f, h - 24.0f), br, 1.0f);

        auto statRow = [&](float y, const wchar_t* k, const std::wstring& v, D2D1_COLOR_F vc) {
            br->SetColor(muted);
            rt->DrawTextW(k, static_cast<UINT32>(wcslen(k)), fontBody_.Get(), D2D1::RectF(218.0f, y, 276.0f, y + 26.0f), br);
            br->SetColor(vc);
            rt->DrawTextW(v.c_str(), static_cast<UINT32>(v.size()), fontValRight_.Get(), D2D1::RectF(262.0f, y, w - 16.0f, y + 26.0f), br);
        };
        wchar_t memBuf[24]{};
        swprintf_s(memBuf, L"%.1f GB", mon.memFreeGb);
        statRow(40.0f, L"下载", FormatRate(mon.downKbps), Rgba(14, 165, 233));
        statRow(72.0f, L"上传", FormatRate(mon.upKbps), Rgba(16, 185, 129));
        statRow(104.0f, L"可用", memBuf, fg);
        return;
    }

    // LARGE (L): 3 rings + CPU trend sparkline + 3 mini-cards (Disk C:, Free RAM, Down Rate)
    br->SetColor(muted);
    rt->DrawTextW(L"实时性能仪表盘", 7, fontKicker_.Get(), D2D1::RectF(18.0f, 14.0f, 200.0f, 30.0f), br);
    wchar_t cpuLbl[24]{};
    swprintf_s(cpuLbl, L"CPU %d%%", mon.cpuPct);
    br->SetColor(Rgba(14, 165, 233));
    rt->DrawTextW(cpuLbl, static_cast<UINT32>(wcslen(cpuLbl)), fontValRight_.Get(), D2D1::RectF(w - 110.0f, 14.0f, w - 18.0f, 30.0f), br);

    DrawRing(rt, br, D2D1::Point2F(68.0f, 76.0f), 24.0f, mon.cpuPct, Rgba(14, 165, 233), L"CPU", isDark_);
    DrawRing(rt, br, D2D1::Point2F(w * 0.5f, 76.0f), 24.0f, mon.memPct, Rgba(139, 92, 246), L"内存", isDark_);
    DrawRing(rt, br, D2D1::Point2F(w - 68.0f, 76.0f), 24.0f, mon.batPct, Rgba(16, 185, 129), mon.hasBattery ? L"电量" : L"磁盘", isDark_);

    const D2D1_RECT_F chartBox = D2D1::RectF(18.0f, 134.0f, w - 18.0f, 256.0f);
    br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.055f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(chartBox, 12.0f, 12.0f), br);
    br->SetColor(muted);
    rt->DrawTextW(L"CPU 趋势（最近 60 秒）", 13, fontTiny_.Get(), D2D1::RectF(chartBox.left + 12.0f, chartBox.top + 8.0f, chartBox.right - 12.0f, chartBox.top + 24.0f), br);

    if (cpuHistory_.size() >= 2) {
        ComPtr<ID2D1PathGeometry> lineGeo;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&lineGeo)) && lineGeo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(lineGeo->Open(&sink)) && sink) {
                const float lx = chartBox.left + 12.0f;
                const float rx = chartBox.right - 12.0f;
                const float ty = chartBox.top + 32.0f;
                const float by = chartBox.bottom - 12.0f;
                for (size_t i = 0; i < cpuHistory_.size(); ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(cpuHistory_.size() - 1);
                    const float v = std::clamp(static_cast<float>(cpuHistory_[i]) / 100.0f, 0.0f, 1.0f);
                    const D2D1_POINT_2F p = D2D1::Point2F(lx + (rx - lx) * t, by - (by - ty) * v);
                    if (i == 0) sink->BeginFigure(p, D2D1_FIGURE_BEGIN_HOLLOW);
                    else sink->AddLine(p);
                }
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                br->SetColor(Rgba(14, 165, 233));
                rt->DrawGeometry(lineGeo.Get(), br, 2.0f);
            }
        }
    }

    const float mw = (w - 36.0f - 16.0f) / 3.0f;
    auto mini = [&](int i, const wchar_t* lbl, const std::wstring& val) {
        const D2D1_RECT_F rc = D2D1::RectF(18.0f + i * (mw + 8.0f), 270.0f, 18.0f + i * (mw + 8.0f) + mw, h - 18.0f);
        br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.055f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 11.0f, 11.0f), br);
        br->SetColor(muted);
        rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fontTiny_.Get(), D2D1::RectF(rc.left + 10.0f, rc.top + 8.0f, rc.right - 8.0f, rc.top + 24.0f), br);
        br->SetColor(fg);
        rt->DrawTextW(val.c_str(), static_cast<UINT32>(val.size()), fontTitle_.Get(), D2D1::RectF(rc.left + 10.0f, rc.top + 26.0f, rc.right - 8.0f, rc.bottom - 6.0f), br);
    };
    wchar_t diskBuf[16]{}, memBuf[20]{};
    swprintf_s(diskBuf, L"%d%%", mon.diskPct);
    swprintf_s(memBuf, L"%.1f GB", mon.memFreeGb);
    mini(0, L"磁盘 C:", diskBuf);
    mini(1, L"可用内存", memBuf);
    mini(2, L"下行速率", FormatRate(mon.downKbps));
}

void DesktopWidgetsManager::DrawTodoContent(
    ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.94f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(203, 213, 225, 0.74f) : Rgba(51, 65, 85, 0.68f);

    size_t doneCnt = 0;
    for (const auto& t : todos_) if (t.done) ++doneCnt;
    wchar_t cntBuf[24]{};
    swprintf_s(cntBuf, L"%zu/%zu", doneCnt, todos_.size());

    br->SetColor(muted);
    const wchar_t* hdr = (card.size == WidgetSize::S) ? L"待办" : L"待办清单";
    rt->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), fontKicker_.Get(), D2D1::RectF(14.0f, 12.0f, w - 58.0f, 28.0f), br);
    br->SetColor(Rgba(16, 185, 129));
    rt->DrawTextW(cntBuf, static_cast<UINT32>(wcslen(cntBuf)), fontValRight_.Get(), D2D1::RectF(w - 64.0f, 12.0f, w - 14.0f, 28.0f), br);

    float startY = 38.0f;
    if (card.size == WidgetSize::L) {
        const D2D1_RECT_F track = D2D1::RectF(14.0f, 36.0f, w - 14.0f, 41.0f);
        br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(15, 23, 42, 0.08f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(track, 2.5f, 2.5f), br);
        const float pct = todos_.empty() ? 0.0f : static_cast<float>(doneCnt) / static_cast<float>(todos_.size());
        if (pct > 0.01f) {
            br->SetColor(Rgba(16, 185, 129));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(track.left, track.top, track.left + (track.right - track.left) * pct, track.bottom), 2.5f, 2.5f), br);
        }
        startY = 52.0f;
    }

    if (todos_.empty()) {
        br->SetColor(muted);
        rt->DrawTextW(L"暂无待办事项", 6, fontDayNum_.Get(), D2D1::RectF(12.0f, h * 0.5f - 14.0f, w - 12.0f, h * 0.5f + 6.0f), br);
        rt->DrawTextW(L"右键添加新待办", 7, fontTinyCenter_.Get(), D2D1::RectF(12.0f, h * 0.5f + 8.0f, w - 12.0f, h * 0.5f + 24.0f), br);
        return;
    }

    const size_t maxItems = (card.size == WidgetSize::S) ? 3 : (card.size == WidgetSize::M ? 4 : 7);
    const float rowH = (card.size == WidgetSize::L) ? 36.0f : 31.0f;
    for (size_t i = 0; i < (std::min)(todos_.size(), maxItems); ++i) {
        const auto& t = todos_[i];
        const float ry = startY + i * rowH;
        const D2D1_RECT_F rowRc = D2D1::RectF(12.0f, ry, w - 12.0f, ry + rowH - 2.0f);
        const D2D1_POINT_2F cc = D2D1::Point2F(22.0f, ry + rowH * 0.5f - 1.0f);
        if (t.done) {
            br->SetColor(Rgba(16, 185, 129));
            rt->FillEllipse(D2D1::Ellipse(cc, 7.0f, 7.0f), br);
            br->SetColor(D2D1::ColorF(1, 1, 1, 1));
            rt->DrawLine(D2D1::Point2F(cc.x - 3.2f, cc.y), D2D1::Point2F(cc.x - 0.8f, cc.y + 2.6f), br, 1.6f);
            rt->DrawLine(D2D1::Point2F(cc.x - 0.8f, cc.y + 2.6f), D2D1::Point2F(cc.x + 3.4f, cc.y - 2.6f), br, 1.6f);
        } else {
            br->SetColor(muted);
            rt->DrawEllipse(D2D1::Ellipse(cc, 6.8f, 6.8f), br, 1.4f);
        }
        IDWriteTextFormat* rowFmt = (card.size == WidgetSize::L) ? fontBodyL_.Get() : fontBody_.Get();
        const D2D1_RECT_F textRc = D2D1::RectF(36.0f, rowRc.top, rowRc.right - 4.0f, rowRc.bottom);
        bool isTruncated = false;
        if (ctx_.DWriteFactory() && rowFmt && !t.text.empty()) {
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(ctx_.DWriteFactory()->CreateTextLayout(
                    t.text.c_str(), static_cast<UINT32>(t.text.size()),
                    rowFmt, 2000.0f, rowRc.bottom - rowRc.top, &tl)) && tl) {
                DWRITE_TEXT_METRICS tm{};
                tl->GetMetrics(&tm);
                isTruncated = (tm.widthIncludingTrailingWhitespace > (textRc.right - textRc.left) - 1.0f);
            }
        }
        br->SetColor(t.done ? muted : fg);
        rt->DrawTextW(t.text.c_str(), static_cast<UINT32>(t.text.size()),
                      rowFmt, textRc, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        card.hits.push_back({"todo-toggle", rowRc, static_cast<int>(i), isTruncated});
    }

    br->SetColor(muted);
    rt->DrawTextW(L"右键添加待办或清除已完成", 12, fontTinyCenter_.Get(),
                  D2D1::RectF(12.0f, h - 22.0f, w - 12.0f, h - 8.0f), br);
}

void DesktopWidgetsManager::RenderCard(WidgetCard& card, bool updateWindow) {
    if (!card.surface.RenderTarget()) return;
    EnsureFonts();
    if (!card.brush) {
        card.surface.RenderTarget()->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &card.brush);
    }
    ID2D1DCRenderTarget* rt = card.surface.BeginDraw();
    if (!rt) return;

    card.hits.clear();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float scale = card.surface.Scale() > 0.0f ? card.surface.Scale() : 1.0f;
    const float w = static_cast<float>(card.surface.Width()) / scale;
    const float h = static_cast<float>(card.surface.Height()) / scale;

    DrawCardChrome(rt, card.brush.Get(), D2D1::RectF(0.0f, 0.0f, w, h), isDark_);

    switch (card.kind) {
        case WidgetKind::Clock:   DrawClockContent(rt, card.brush.Get(), card, w, h, false); break;
        case WidgetKind::Weather: DrawWeatherContent(rt, card.brush.Get(), card, w, h, weather_); break;
        case WidgetKind::Monitor: DrawMonitorContent(rt, card.brush.Get(), card, w, h, mon_); break;
        case WidgetKind::Todo:    DrawTodoContent(rt, card.brush.Get(), card, w, h); break;
    }

    card.surface.EndDrawAndPresent(updateWindow);
}

bool DesktopWidgetsManager::RenderPreviewShowcase(HINSTANCE hInstance, bool isDark, const std::wstring& pngPath) {
    isDark_ = isDark;
    const int pxW = 958;
    const int pxH = 420;
    LayeredSurface surf;
    if (FAILED(surf.Create(
            ctx_, hInstance,
            L"DeskGridNativeV2_WidgetsPreview",
            L"WidgetsPreview",
            -32000, -32000, pxW, pxH,
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            nullptr, nullptr))) {
        return false;
    }
    surf.SetDpi(96.0f);
    EnsureFonts();
    ComPtr<ID2D1SolidColorBrush> br;
    surf.RenderTarget()->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);

    ID2D1DCRenderTarget* rt = surf.BeginDraw();
    if (!rt) { surf.Destroy(); return false; }

    // Wallpaper backdrop for preview clarity
    DrawRoundedGradient(
        rt, D2D1::RectF(0, 0, static_cast<float>(pxW), static_cast<float>(pxH)), 0.0f,
        isDark ? Rgba(11, 30, 56) : Rgba(79, 139, 214),
        isDark ? Rgba(16, 22, 42) : Rgba(220, 232, 246),
        false);

    // Prepare mock data strictly for preview
    WeatherSnapshot wx;
    wx.locationMode = LocationMode::Custom;
    wx.city = L"上海";
    wx.countryCode = "CN";
    wx.tempC = 18; wx.feelsLikeC = 17; wx.tempMaxC = 21; wx.tempMinC = 13; wx.humidity = 52; wx.wmoCode = 1; wx.conditionText = L"晴朗微风";
    wx.daily = {
        {L"今天", 1, 13, 21}, {L"周日", 2, 11, 18}, {L"周一", 61, 10, 16}, {L"周二", 0, 12, 20}, {L"周三", 1, 14, 22},
    };
    MonitorSnapshot mon;
    mon.cpuPct = 34; mon.memPct = 54; mon.memFreeGb = 14.7; mon.batPct = 92; mon.hasBattery = true; mon.diskPct = 61;
    mon.downKbps = 14500.0; mon.upKbps = 1840.0;
    todos_ = {
        {L"体验 S / M / L 卡片", false},
        {L"确认零外部阴影效果", true},
        {L"同步顶部天气位置", false},
    };

    auto drawAt = [&](float x, float y, float w, float h, WidgetKind k, WidgetSize sz) {
        WidgetCard tmp;
        tmp.kind = k;
        tmp.size = sz;
        rt->SetTransform(D2D1::Matrix3x2F::Translation(x, y));
        DrawCardChrome(rt, br.Get(), D2D1::RectF(0, 0, w, h), isDark);
        if (k == WidgetKind::Clock) DrawClockContent(rt, br.Get(), tmp, w, h, true);
        else if (k == WidgetKind::Weather) DrawWeatherContent(rt, br.Get(), tmp, w, h, wx);
        else if (k == WidgetKind::Monitor) DrawMonitorContent(rt, br.Get(), tmp, w, h, mon);
        else if (k == WidgetKind::Todo) DrawTodoContent(rt, br.Get(), tmp, w, h);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    };

    // Left: Clock (L) showing full month calendar with holidays & solar terms
    drawAt(28.0f, 34.0f, 350.0f, 350.0f, WidgetKind::Clock, WidgetSize::L);
    // Top-right: Weather (M)
    drawAt(396.0f, 34.0f, 350.0f, 168.0f, WidgetKind::Weather, WidgetSize::M);
    // Bottom-right: Monitor (M) - ZERO refresh rate
    drawAt(396.0f, 216.0f, 350.0f, 168.0f, WidgetKind::Monitor, WidgetSize::M);
    // Far-right: authentic 168px Todo (S) + Weather Unset privacy card (S)
    drawAt(762.0f, 34.0f, 168.0f, 168.0f, WidgetKind::Todo, WidgetSize::S);
    WeatherSnapshot wxUnset;
    wxUnset.locationMode = LocationMode::Unset;
    WidgetCard tmpW; tmpW.kind = WidgetKind::Weather; tmpW.size = WidgetSize::S;
    rt->SetTransform(D2D1::Matrix3x2F::Translation(762.0f, 216.0f));
    DrawCardChrome(rt, br.Get(), D2D1::RectF(0, 0, 168.0f, 168.0f), isDark);
    DrawWeatherContent(rt, br.Get(), tmpW, 168.0f, 168.0f, wxUnset);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    surf.EndDrawAndPresent(false);
    const bool ok = SUCCEEDED(surf.SavePng(pngPath));
    surf.Destroy();
    ReleaseFonts();
    return ok;
}

} // namespace dg
