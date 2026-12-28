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

// ---------------------------------------------------------------------------
// Multi-line Pure-D2D Liquid Glass Sticky Note Editor Modal (IME-safe)
// ---------------------------------------------------------------------------

struct NoteEditorState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    std::wstring text;
    std::string theme = "amber";
    bool isDark = false;
    bool accepted = false;
    bool done = false;
    bool caretVisible = true;
    int hoverBtn = 0; // 1 = cancel, 2 = save
    size_t caretPos = 0;
    size_t selAnchor = 0;
    bool draggingSel = false;
    ULONGLONG lastClickAt = 0;
    D2D1_RECT_F inputRc{};
    D2D1_RECT_F cancelRc{};
    D2D1_RECT_F saveRc{};
    ComPtr<ID2D1SolidColorBrush> br;
    ComPtr<IDWriteTextFormat> fTitle;
    ComPtr<IDWriteTextFormat> fHint;
    ComPtr<IDWriteTextFormat> fBody;
    ComPtr<IDWriteTextFormat> fBtn;

    mutable bool syncingIme = false;

    bool HasSel() const { return caretPos != selAnchor; }
    std::pair<size_t, size_t> SelRange() const {
        return caretPos < selAnchor ? std::make_pair(caretPos, selAnchor) : std::make_pair(selAnchor, caretPos);
    }
    void ClampIndices() {
        caretPos = (std::min)(caretPos, text.size());
        selAnchor = (std::min)(selAnchor, text.size());
    }
    void DeleteSelection() {
        if (!HasSel()) return;
        const auto [a, b] = SelRange();
        text.erase(a, b - a);
        caretPos = a;
        selAnchor = a;
    }
    void InsertText(const std::wstring& ins) {
        if (HasSel()) DeleteSelection();
        const size_t avail = (text.size() < 400) ? (400 - text.size()) : 0;
        if (avail == 0 || ins.empty()) return;
        const std::wstring chunk = (ins.size() > avail) ? ins.substr(0, avail) : ins;
        text.insert(caretPos, chunk);
        caretPos += chunk.size();
        selAnchor = caretPos;
    }
    ComPtr<IDWriteTextLayout> MakeLayout() const {
        ComPtr<IDWriteTextLayout> tl;
        if (!ctx || !ctx->DWriteFactory() || !fBody) return tl;
        const float boxW = (std::max)(40.0f, inputRc.right - inputRc.left - 24.0f);
        const float boxH = (std::max)(40.0f, inputRc.bottom - inputRc.top - 20.0f);
        ctx->DWriteFactory()->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), fBody.Get(), boxW, boxH, &tl);
        return tl;
    }
    size_t HitTestPos(float dx, float dy) const {
        if (text.empty()) return 0;
        const auto tl = MakeLayout();
        if (!tl) return text.size();
        const float lx = dx - (inputRc.left + 12.0f);
        const float ly = dy - (inputRc.top + 10.0f);
        BOOL isTrailing = FALSE, isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        tl->HitTestPoint(lx, ly, &isTrailing, &isInside, &htm);
        size_t pos = static_cast<size_t>(htm.textPosition) + (isTrailing ? 1 : 0);
        return (std::min)(pos, text.size());
    }

    D2D1_POINT_2F CaretDipPos() const {
        const float baseX = inputRc.left + 12.0f;
        const float baseY = inputRc.top + 10.0f;
        if (text.empty()) return D2D1::Point2F(baseX, baseY + 2.0f);
        const auto tl = MakeLayout();
        if (!tl) return D2D1::Point2F(baseX, baseY + 2.0f);
        const size_t c = (std::min)(caretPos, text.size());
        FLOAT px = 0.0f, py = 0.0f;
        DWRITE_HIT_TEST_METRICS htm{};
        tl->HitTestTextPosition(static_cast<UINT32>(c), FALSE, &px, &py, &htm);
        const float maxX = inputRc.right - 14.0f;
        const float maxY = inputRc.bottom - 26.0f;
        return D2D1::Point2F((std::min)(baseX + px, maxX), (std::min)(baseY + py + 2.0f, maxY));
    }

    void CopySelectionToClipboard(HWND hwnd) const {
        if (!HasSel()) return;
        const auto [a, b] = SelRange();
        const std::wstring sub = text.substr(a, b - a);
        if (!OpenClipboard(hwnd)) return;
        EmptyClipboard();
        const SIZE_T bytes = (sub.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hMem) {
            void* ptr = GlobalLock(hMem);
            if (ptr) {
                memcpy(ptr, sub.c_str(), bytes);
                GlobalUnlock(hMem);
                SetClipboardData(CF_UNICODETEXT, hMem);
            } else {
                GlobalFree(hMem);
            }
        }
        CloseClipboard();
    }

    void PasteFromClipboard(HWND hwnd) {
        if (!OpenClipboard(hwnd)) return;
        HANDLE hData = GetClipboardData(CF_UNICODETEXT);
        if (hData) {
            const auto* p = static_cast<const wchar_t*>(GlobalLock(hData));
            if (p) {
                std::wstring norm;
                for (size_t i = 0; p[i] != L'\0'; ++i) {
                    if (p[i] == L'\r') {
                        norm.push_back(L'\n');
                        if (p[i + 1] == L'\n') ++i;
                    } else if (p[i] >= 0x20 || p[i] == L'\n') {
                        norm.push_back(p[i]);
                    }
                }
                GlobalUnlock(hData);
                InsertText(norm);
            }
        }
        CloseClipboard();
    }

    void SyncImePos(HWND hwnd) const {
        if (!hwnd || syncingIme) return;
        syncingIme = true;
        HIMC himc = ImmGetContext(hwnd);
        if (!himc) { syncingIme = false; return; }
        const float scale = surface.Scale() > 0.0f ? surface.Scale() : 1.0f;
        const D2D1_POINT_2F cp = CaretDipPos();
        const int pxX = static_cast<int>(std::lround(cp.x * scale));
        const int pxTop = static_cast<int>(std::lround(cp.y * scale));
        const int pxBot = static_cast<int>(std::lround((cp.y + 18.0f) * scale));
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

LRESULT CALLBACK NoteEditorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* st = reinterpret_cast<NoteEditorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;

    auto paint = [&]() {
        if (!st->surface.RenderTarget()) return;
        if (!st->br) st->surface.RenderTarget()->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &st->br);
        auto mk = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha, bool wrap = false) {
            if (out) return;
            st->ctx->DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                       DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
            if (out) {
                out->SetTextAlignment(ha);
                out->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        mk(st->fTitle, 14.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
        mk(st->fHint, 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
        mk(st->fBody, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        mk(st->fBtn, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);

        ID2D1DCRenderTarget* rt = st->surface.BeginDraw();
        if (!rt) return;
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        const float w = 380.0f, h = 256.0f;
        const D2D1_RECT_F card = D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 1.0f);
        st->br->SetColor(st->isDark ? Rgba(26, 31, 44, 0.96f) : Rgba(250, 252, 255, 0.97f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), st->br.Get());
        st->br->SetColor(st->isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.12f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), st->br.Get(), 1.0f);

        st->br->SetColor(st->isDark ? Rgba(248, 250, 252) : Rgba(15, 23, 42));
        rt->DrawTextW(L"编辑速记便签", 6, st->fTitle.Get(), D2D1::RectF(18.0f, 14.0f, 160.0f, 40.0f), st->br.Get());
        st->br->SetColor(st->isDark ? Rgba(148, 163, 184) : Rgba(100, 116, 139));
        rt->DrawTextW(L"Ctrl+A 全选 · Ctrl+Enter 保存", 27, st->fHint.Get(), D2D1::RectF(140.0f, 16.0f, w - 18.0f, 38.0f), st->br.Get());

        st->inputRc = D2D1::RectF(16.0f, 46.0f, w - 16.0f, h - 58.0f);
        st->br->SetColor(st->isDark ? Rgba(15, 23, 42, 0.72f) : Rgba(255, 255, 255, 0.95f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->inputRc, 10.0f, 10.0f), st->br.Get());
        st->br->SetColor(Rgba(0, 122, 255, 0.72f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(st->inputRc, 10.0f, 10.0f), st->br.Get(), 1.2f);

        const D2D1_RECT_F textRc = D2D1::RectF(st->inputRc.left + 12.0f, st->inputRc.top + 10.0f, st->inputRc.right - 12.0f, st->inputRc.bottom - 10.0f);
        rt->PushAxisAlignedClip(D2D1::RectF(st->inputRc.left + 4.0f, st->inputRc.top + 4.0f, st->inputRc.right - 4.0f, st->inputRc.bottom - 4.0f), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        // Selection highlight rectangles
        if (st->HasSel() && !st->text.empty()) {
            const auto tl = st->MakeLayout();
            if (tl) {
                const auto [sa, sb] = st->SelRange();
                UINT32 actual = 0;
                tl->HitTestTextRange(static_cast<UINT32>(sa), static_cast<UINT32>(sb - sa),
                                     textRc.left, textRc.top, nullptr, 0, &actual);
                if (actual > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> hts(actual);
                    if (SUCCEEDED(tl->HitTestTextRange(static_cast<UINT32>(sa), static_cast<UINT32>(sb - sa),
                                                       textRc.left, textRc.top, hts.data(), actual, &actual))) {
                        st->br->SetColor(Rgba(0, 122, 255, st->isDark ? 0.36f : 0.24f));
                        for (UINT32 i = 0; i < actual; ++i) {
                            const float hw = (std::max)(4.0f, hts[i].width);
                            rt->FillRoundedRectangle(
                                D2D1::RoundedRect(D2D1::RectF(hts[i].left, hts[i].top, hts[i].left + hw, hts[i].top + hts[i].height), 2.5f, 2.5f),
                                st->br.Get());
                        }
                    }
                }
            }
        }
        if (!st->text.empty()) {
            st->br->SetColor(st->isDark ? Rgba(241, 245, 249) : Rgba(15, 23, 42));
            rt->DrawTextW(st->text.c_str(), static_cast<UINT32>(st->text.size()), st->fBody.Get(), textRc, st->br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            st->br->SetColor(st->isDark ? Rgba(148, 163, 184, 0.72f) : Rgba(100, 116, 139, 0.72f));
            rt->DrawTextW(L"在此输入随手记…", 8, st->fBody.Get(), textRc, st->br.Get());
        }
        if (st->caretVisible && !st->HasSel()) {
            const D2D1_POINT_2F cp = st->CaretDipPos();
            st->br->SetColor(Rgba(0, 122, 255, 1.0f));
            rt->DrawLine(cp, D2D1::Point2F(cp.x, cp.y + 15.0f), st->br.Get(), 1.6f);
        }
        rt->PopAxisAlignedClip();

        st->saveRc = D2D1::RectF(w - 94.0f, h - 44.0f, w - 16.0f, h - 14.0f);
        st->cancelRc = D2D1::RectF(w - 180.0f, h - 44.0f, w - 102.0f, h - 14.0f);
        st->br->SetColor(st->hoverBtn == 1 ? (st->isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.11f))
                                           : (st->isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->cancelRc, 8.0f, 8.0f), st->br.Get());
        st->br->SetColor(st->isDark ? Rgba(226, 232, 240) : Rgba(51, 65, 85));
        rt->DrawTextW(L"取消", 2, st->fBtn.Get(), st->cancelRc, st->br.Get());

        st->br->SetColor(st->hoverBtn == 2 ? Rgba(0, 108, 230) : Rgba(0, 122, 255));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->saveRc, 8.0f, 8.0f), st->br.Get());
        st->br->SetColor(D2D1::ColorF(1, 1, 1, 1));
        rt->DrawTextW(L"保存", 2, st->fBtn.Get(), st->saveRc, st->br.Get());

        st->surface.EndDrawAndPresent(true);
        st->SyncImePos(hwnd);
    };

    switch (msg) {
        case WM_CREATE:
            SetTimer(hwnd, 1, 520, nullptr);
            return 0;
        case WM_TIMER:
            if (wParam == 1) { st->caretVisible = !st->caretVisible; paint(); }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            paint();
            return 0;
        }
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
            st->SyncImePos(hwnd);
            break;
        case WM_CHAR: {
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                return 0; // handled in WM_KEYDOWN
            }
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == L'\r' || ch == L'\n') {
                st->InsertText(L"\n");
            } else if (ch == L'\b') {
                if (st->HasSel()) {
                    st->DeleteSelection();
                } else if (st->caretPos > 0) {
                    st->text.erase(st->caretPos - 1, 1);
                    --st->caretPos;
                    st->selAnchor = st->caretPos;
                }
            } else if (ch >= 0x20) {
                st->InsertText(std::wstring(1, ch));
            }
            st->caretVisible = true;
            paint();
            return 0;
        }
        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            if (ctrl && wParam == VK_RETURN) { st->accepted = true; st->done = true; return 0; }
            if (ctrl && wParam == 'A') {
                st->selAnchor = 0;
                st->caretPos = st->text.size();
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (ctrl && wParam == 'C') {
                st->CopySelectionToClipboard(hwnd);
                return 0;
            }
            if (ctrl && wParam == 'X') {
                st->CopySelectionToClipboard(hwnd);
                st->DeleteSelection();
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (ctrl && wParam == 'V') {
                st->PasteFromClipboard(hwnd);
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (wParam == VK_DELETE) {
                if (st->HasSel()) {
                    st->DeleteSelection();
                } else if (st->caretPos < st->text.size()) {
                    st->text.erase(st->caretPos, 1);
                }
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (wParam == VK_LEFT) {
                if (!shift && st->HasSel()) st->caretPos = st->SelRange().first;
                else if (st->caretPos > 0) --st->caretPos;
                if (!shift) st->selAnchor = st->caretPos;
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (wParam == VK_RIGHT) {
                if (!shift && st->HasSel()) st->caretPos = st->SelRange().second;
                else if (st->caretPos < st->text.size()) ++st->caretPos;
                if (!shift) st->selAnchor = st->caretPos;
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (wParam == VK_HOME) {
                st->caretPos = 0;
                if (!shift) st->selAnchor = 0;
                st->caretVisible = true;
                paint();
                return 0;
            }
            if (wParam == VK_END) {
                st->caretPos = st->text.size();
                if (!shift) st->selAnchor = st->caretPos;
                st->caretVisible = true;
                paint();
                return 0;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PtInRectF(st->inputRc, dx, dy)) {
                const ULONGLONG now = GetTickCount64();
                if (now - st->lastClickAt < GetDoubleClickTime()) {
                    st->selAnchor = 0;
                    st->caretPos = st->text.size();
                    st->draggingSel = false;
                    st->lastClickAt = 0;
                } else {
                    st->lastClickAt = now;
                    const size_t pos = st->HitTestPos(dx, dy);
                    st->caretPos = pos;
                    if ((GetKeyState(VK_SHIFT) & 0x8000) == 0) {
                        st->selAnchor = pos;
                    }
                    st->draggingSel = true;
                    SetCapture(hwnd);
                }
                st->caretVisible = true;
                paint();
                return 0;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (st->draggingSel) {
                const size_t pos = st->HitTestPos(dx, dy);
                if (pos != st->caretPos) {
                    st->caretPos = pos;
                    st->caretVisible = true;
                    paint();
                }
                return 0;
            }
            const int h = PtInRectF(st->cancelRc, dx, dy) ? 1 : (PtInRectF(st->saveRc, dx, dy) ? 2 : 0);
            if (h != st->hoverBtn) { st->hoverBtn = h; paint(); }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (st->draggingSel) {
                st->draggingSel = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PtInRectF(st->saveRc, dx, dy)) { st->accepted = true; st->done = true; }
            else if (PtInRectF(st->cancelRc, dx, dy)) { st->done = true; }
            return 0;
        }
        case WM_CAPTURECHANGED:
            st->draggingSel = false;
            return 0;
        case WM_CLOSE:
            st->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowNoteEditorModal(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    const std::string& theme,
    const std::wstring& initialText,
    std::wstring& outText) {
    NoteEditorState st;
    st.ctx = &ctx;
    st.text = initialText;
    st.caretPos = initialText.size();
    st.selAnchor = initialText.size();
    st.theme = theme;
    st.isDark = isDark;
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const int pxW = static_cast<int>(std::ceil(380.0f * scale));
    const int pxH = static_cast<int>(std::ceil(256.0f * scale));
    const RECT wa = GetPrimaryWorkArea();
    const int x = (wa.left + wa.right - pxW) / 2;
    const int y = (wa.top + wa.bottom - pxH) / 2;

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_WidgetNoteEditor",
            L"编辑速记便签",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &NoteEditorWndProc,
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
    if (st.accepted) {
        outText = st.text;
        return true;
    }
    return false;
}

std::wstring FormatMediaTime(double sec) {
    const int s = (std::max)(0, static_cast<int>(std::floor(sec)));
    wchar_t buf[24]{};
    swprintf_s(buf, L"%d:%02d", s / 60, s % 60);
    return buf;
}

std::wstring NowTimeShort() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[24]{};
    swprintf_s(buf, L"%02d:%02d 更新", st.wHour, st.wMinute);
    return buf;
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
    cards_[4].kind = WidgetKind::Note;    cards_[4].key = "note";    cards_[4].owner = this;
    cards_[5].kind = WidgetKind::Media;   cards_[5].key = "media";   cards_[5].owner = this;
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
    bool cardLoaded[6]{};
    bool hadTodosKey = false;
    bool hadNoteKey = false;
    const std::filesystem::path fp(StateFilePath());
    std::ifstream in(fp, std::ios::binary);
    if (in.is_open()) {
        try {
            json root;
            in >> root;
            if (root.contains("cards") && root["cards"].is_object()) {
                for (int i = 0; i < 6; ++i) {
                    auto& c = cards_[i];
                    if (root["cards"].contains(c.key) && root["cards"][c.key].is_object()) {
                        const auto& jc = root["cards"][c.key];
                        c.enabled = jc.value("enabled", true);
                        c.size = StrToSize(jc.value("size", i >= 4 ? "M" : "S"));
                        c.x = jc.value("x", 0);
                        c.y = jc.value("y", 0);
                        cardLoaded[i] = true;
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
            if (root.contains("note") && root["note"].is_object()) {
                hadNoteKey = true;
                const auto& jn = root["note"];
                noteText_ = AppLauncher::Utf8ToWide(jn.value("text", ""));
                noteTheme_ = jn.value("theme", "amber");
                if (noteTheme_ != "amber" && noteTheme_ != "white" && noteTheme_ != "mint" && noteTheme_ != "sky") {
                    noteTheme_ = "amber";
                }
                const std::string upd = jn.value("updated", "");
                noteUpdatedStr_ = upd.empty() ? L"刚刚更新" : AppLauncher::Utf8ToWide(upd);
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
    if (!hadNoteKey) {
        noteText_ = L"点击正文即可编辑随手记\n• 点击右上圆点切换便签色\n• Ctrl+Enter 快速保存";
        noteTheme_ = "amber";
        noteUpdatedStr_ = L"刚刚更新";
    }
    // Seamlessly initialize newly added Note & Media cards for existing 4-card state files.
    if (hasSavedPositions_) {
        const RECT wa = GetPrimaryWorkArea();
        const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
        const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
        const BentoGrid grid(wa, scale, kUnitDip, kGapDip);
        const int baseCol = (std::max)(0, grid.cols - 2);
        if (!cardLoaded[4]) {
            const POINT p = grid.CellToPos(baseCol, (std::min)(grid.rows - 1, 2));
            cards_[4].enabled = true; cards_[4].size = WidgetSize::M; cards_[4].x = p.x; cards_[4].y = p.y;
        }
        if (!cardLoaded[5]) {
            const POINT p = grid.CellToPos(baseCol, (std::min)(grid.rows - 1, 3));
            cards_[5].enabled = true; cards_[5].size = WidgetSize::M; cards_[5].x = p.x; cards_[5].y = p.y;
        }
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
    json noteJson = {
        {"text", AppLauncher::WideToUtf8(noteText_)},
        {"theme", noteTheme_},
        {"updated", AppLauncher::WideToUtf8(noteUpdatedStr_)},
    };
    json root = {
        {"version", 2},
        {"cards", std::move(cardsJson)},
        {"todos", std::move(todosJson)},
        {"note", std::move(noteJson)},
    };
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

    const bool hasVerticalRoom = (bestRow + 3 < grid.rows);
    const int nCol = hasVerticalRoom ? bestCol : (bestCol >= 2 ? bestCol - 2 : bestCol);
    const int nRow = hasVerticalRoom ? bestRow + 2 : bestRow;
    const int mRow = hasVerticalRoom ? bestRow + 3 : (std::min)(grid.rows - 1, bestRow + 1);
    const POINT p4 = grid.CellToPos(nCol, nRow);
    const POINT p5 = grid.CellToPos(nCol, mRow);
    cards_[4].size = WidgetSize::M; cards_[4].enabled = true; cards_[4].x = p4.x; cards_[4].y = p4.y;
    cards_[5].size = WidgetSize::M; cards_[5].enabled = true; cards_[5].x = p5.x; cards_[5].y = p5.y;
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
    for (int i = 0; i < 6; ++i) {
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
    if (idx >= 6) return false;
    return cards_[idx].enabled;
}

void DesktopWidgetsManager::SetCardEnabled(WidgetKind kind, bool enabled) {
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= 6) return;
    WidgetCard& c = cards_[idx];
    if (c.enabled == enabled && (!enabled_ || (enabled == c.created))) return;
    c.enabled = enabled;
    if (enabled_) {
        if (c.enabled) {
            if (c.kind == WidgetKind::Weather) RefreshWeatherState(false);
            if (c.kind == WidgetKind::Monitor) SampleMonitorMetrics();
            if (c.kind == WidgetKind::Media) {
                MediaController::Instance().Start();
                mediaSnap_ = MediaController::Instance().GetSnapshot();
            }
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
        MediaController::Instance().Start();
        mediaSnap_ = MediaController::Instance().GetSnapshot();
        for (auto& c : cards_) {
            if (c.enabled) {
                CreateOrUpdateCardWindow(c, /*showImmediately=*/false);
            }
        }
        ResolveOverlap(cards_[0]);
        for (auto& c : cards_) {
            if (c.enabled && c.created) {
                RenderCard(c, true);
            }
        }
        for (auto& c : cards_) {
            if (c.enabled && c.created && c.surface.Handle()) {
                SetWindowPos(c.surface.Handle(), HWND_BOTTOM, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
        EnforceDesktopIconExclusion(true);
        SaveState();
    }
    EnsureTickTimer();
    if (enabled_) {
        StartDesktopWatcher();
    }
    return true;
}

void DesktopWidgetsManager::Destroy() {
    if (!initialized_) return;
    StopDesktopWatcher();
    DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
    MediaController::Instance().Stop();
    cachedArtworkBmp_.Reset();
    cachedArtworkHash_ = 0;
    cachedArtworkRt_ = nullptr;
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
        MediaController::Instance().Start();
        mediaSnap_ = MediaController::Instance().GetSnapshot();
        RefreshWeatherState(false);
        SampleMonitorMetrics();
        for (auto& c : cards_) {
            if (c.enabled) {
                CreateOrUpdateCardWindow(c);
                RenderCard(c, true);
            }
        }
        EnsureTickTimer();
        StartDesktopWatcher();
        EnforceDesktopIconExclusion(true);
    } else {
        StopDesktopWatcher();
        MediaController::Instance().Stop();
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

    // Step B: Free-coordinate zero-overlap placement among widgets ONLY.
    // Widgets have higher priority than desktop icons — icons yield via EnforceDesktopIconExclusion().
    auto placeAvoidingWidgets = [&](WidgetCard& c, const std::vector<RECT>& placed) {
        const SIZE sz = sizePxOf(c);
        const int origX = c.x;
        const int origY = c.y;
        ClampCardToWorkArea(c);
        const int minX = static_cast<int>(wa.left + 8);
        const int maxX = (std::max)(minX, static_cast<int>(wa.right - sz.cx - 8));
        const int maxY = (std::max)(minTop, maxBot - static_cast<int>(sz.cy));

        const RECT curRc = rectAt(c.x, c.y, sz);
        if (!overlapsAny(curRc, placed)) {
            applyPos(c);
            return rectAt(c.x, c.y, sz);
        }

        bool found = false;
        int bestX = c.x;
        int bestY = c.y;
        long long bestDist = (1LL << 60);

        auto tryCandidate = [&](int cx, int cy) {
            const int px = std::clamp(cx, minX, maxX);
            const int py = std::clamp(cy, minTop, maxY);
            const RECT cand = rectAt(px, py, sz);
            if (!overlapsAny(cand, placed)) {
                const long long dist = std::llabs(static_cast<long long>(px) - origX) +
                                       std::llabs(static_cast<long long>(py) - origY);
                if (!found || dist < bestDist) {
                    found = true;
                    bestDist = dist;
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
        if (!found) {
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
        placed.push_back(placeAvoidingWidgets(moved, placed));
    }
    for (auto& c : cards_) {
        if (&c == &moved || !c.enabled || !c.created) continue;
        placed.push_back(placeAvoidingWidgets(c, placed));
    }
}

void DesktopWidgetsManager::BeginOrganizerRestore() {
    restoreSuppressDepth_.fetch_add(1);
    suppressWatcherUntil_.store(GetTickCount64() + 5000ULL);
    DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
}

void DesktopWidgetsManager::EndOrganizerRestore(bool restoredAny) {
    int prev = restoreSuppressDepth_.load();
    while (prev > 0 && !restoreSuppressDepth_.compare_exchange_weak(prev, prev - 1)) {
    }
    suppressWatcherUntil_.store(GetTickCount64() + 1800ULL);
    if (restoredAny && initialized_ && enabled_) {
        RelocateCardsAfterDesktopRestore();
    }
}

DesktopWidgetsManager::RestoreRelocateResult DesktopWidgetsManager::PlanRelocationAfterRestore(
    const std::vector<RestoreRelocateCardInput>& cards,
    const std::vector<RECT>& desktopIconRects,
    const RECT& workArea,
    float scale) {
    RestoreRelocateResult result;
    result.newPositions.resize(cards.size());
    result.moved.assign(cards.size(), false);
    for (size_t i = 0; i < cards.size(); ++i) {
        result.newPositions[i] = POINT{cards[i].x, cards[i].y};
    }
    if (cards.empty() || desktopIconRects.empty()) {
        return result;
    }

    const float safeScale = (scale > 0.1f) ? scale : 1.0f;
    const BentoGrid grid(workArea, safeScale, kUnitDip, kGapDip);
    const int gap = static_cast<int>(std::lround(kGapDip * safeScale));
    const int pad = static_cast<int>(std::lround(8.0f * safeScale));
    const int minTop = workArea.top + static_cast<int>(std::lround(32.0f * safeScale));
    const int maxBot = workArea.bottom - static_cast<int>(std::lround(88.0f * safeScale));
    const int minX = static_cast<int>(workArea.left) + static_cast<int>(std::lround(8.0f * safeScale));
    const int iconCellW = static_cast<int>(std::lround(90.0f * safeScale));
    const int iconCellH = static_cast<int>(std::lround(104.0f * safeScale));
    const int iconOriginX = static_cast<int>(workArea.left) + static_cast<int>(std::lround(14.0f * safeScale));
    const int iconOriginY = static_cast<int>(workArea.top) + static_cast<int>(std::lround(14.0f * safeScale));

    auto sizePxOf = [&](WidgetSize szKind) -> SIZE {
        const D2D1_SIZE_F sz = SizeDipFor(szKind);
        return SIZE{
            static_cast<LONG>(std::lround(sz.width * safeScale)),
            static_cast<LONG>(std::lround(sz.height * safeScale))};
    };
    auto rectAt = [](int x, int y, SIZE sz) -> RECT {
        return RECT{x, y, x + sz.cx, y + sz.cy};
    };
    auto expandedForIcons = [&](const RECT& rc) -> RECT {
        LONG fl = rc.left - pad;
        LONG ft = rc.top - pad;
        if (fl - iconOriginX < iconCellW) {
            fl = (std::min)(static_cast<LONG>(workArea.left), static_cast<LONG>(iconOriginX - pad));
        }
        if (ft - iconOriginY < iconCellH) {
            ft = (std::min)(static_cast<LONG>(workArea.top), static_cast<LONG>(iconOriginY - pad));
        }
        return RECT{fl, ft, rc.right + pad, rc.bottom + pad};
    };
    auto expandedForCards = [&](const RECT& rc) -> RECT {
        return RECT{rc.left, rc.top, rc.right + gap, rc.bottom + gap};
    };
    auto overlapsAny = [](const RECT& rc, const std::vector<RECT>& list) {
        for (const auto& r : list) {
            if (RectsOverlap(rc, r)) return true;
        }
        return false;
    };

    std::vector<RECT> placedCards;
    std::vector<size_t> conflicting;

    for (size_t i = 0; i < cards.size(); ++i) {
        // Hidden cards stay untouched and never reserve space.
        if (!cards[i].enabled) continue;
        const SIZE sz = sizePxOf(cards[i].size);
        const RECT rc = rectAt(cards[i].x, cards[i].y, sz);
        if (overlapsAny(expandedForIcons(rc), desktopIconRects)) {
            conflicting.push_back(i);
        } else {
            placedCards.push_back(expandedForCards(rc));
        }
    }

    if (conflicting.empty()) {
        return result;
    }

    std::sort(conflicting.begin(), conflicting.end(), [&](size_t a, size_t b) {
        if (cards[a].y != cards[b].y) return cards[a].y < cards[b].y;
        if (cards[a].x != cards[b].x) return cards[a].x < cards[b].x;
        return a < b;
    });

    auto overlapsPlaced = [&](const RECT& cand) {
        const RECT candExp = expandedForCards(cand);
        for (const auto& p : placedCards) {
            if (RectsOverlap(candExp, p)) return true;
        }
        return false;
    };

    for (size_t idx : conflicting) {
        const SIZE sz = sizePxOf(cards[idx].size);
        const int maxX = (std::max)(minX, static_cast<int>(workArea.right - sz.cx - std::lround(8.0f * safeScale)));
        const int maxY = (std::max)(minTop, maxBot - static_cast<int>(sz.cy));
        const int spanC = BentoGrid::SpanCols(cards[idx].size);
        const int spanR = BentoGrid::SpanRows(cards[idx].size);
        const int maxCol = (std::max)(0, grid.cols - spanC);
        const int maxRow = (std::max)(0, grid.rows - spanR);

        bool foundClear = false;
        POINT chosen = result.newPositions[idx];

        // Priority 1a: Rightmost 2-column zone on the Bento grid (top-to-bottom, right-to-left).
        const int rightZoneStart = (std::max)(0, grid.cols - 2);
        for (int row = 0; row <= maxRow && !foundClear; ++row) {
            for (int col = maxCol; col >= rightZoneStart; --col) {
                const POINT p = grid.CellToPos(col, row);
                const RECT cand = rectAt(
                    std::clamp(static_cast<int>(p.x), minX, maxX),
                    std::clamp(static_cast<int>(p.y), minTop, maxY),
                    sz);
                if (overlapsPlaced(cand)) continue;
                if (CountOverlaps(expandedForIcons(cand), desktopIconRects) == 0) {
                    chosen = POINT{cand.left, cand.top};
                    foundClear = true;
                    break;
                }
            }
        }

        // Priority 1b: Remaining grid columns scanning right-to-left.
        for (int col = maxCol; col >= 0 && !foundClear; --col) {
            for (int row = 0; row <= maxRow; ++row) {
                const POINT p = grid.CellToPos(col, row);
                const RECT cand = rectAt(
                    std::clamp(static_cast<int>(p.x), minX, maxX),
                    std::clamp(static_cast<int>(p.y), minTop, maxY),
                    sz);
                if (overlapsPlaced(cand)) continue;
                if (CountOverlaps(expandedForIcons(cand), desktopIconRects) == 0) {
                    chosen = POINT{cand.left, cand.top};
                    foundClear = true;
                    break;
                }
            }
        }

        // Priority 1c: Fine-grained scan from right-to-left, top-to-bottom for any clear spot.
        if (!foundClear) {
            const int step = (std::max)(16, static_cast<int>(std::lround(24.0f * safeScale)));
            for (int x = maxX; x >= minX && !foundClear; x -= step) {
                for (int y = minTop; y <= maxY; y += step) {
                    const RECT cand = rectAt(x, y, sz);
                    if (overlapsPlaced(cand)) continue;
                    if (CountOverlaps(expandedForIcons(cand), desktopIconRects) == 0) {
                        chosen = POINT{x, y};
                        foundClear = true;
                        break;
                    }
                }
            }
        }

        // Priority 2: Right side also has icons -> pick rightmost Bento slot with fewest overlapping icons,
        // then ask the caller to move those obstructing icons aside.
        if (!foundClear) {
            bool haveFallback = false;
            int bestHits = INT_MAX;
            int bestX = -1;
            int bestY = INT_MAX;
            for (int col = maxCol; col >= 0; --col) {
                for (int row = 0; row <= maxRow; ++row) {
                    const POINT p = grid.CellToPos(col, row);
                    const RECT cand = rectAt(
                        std::clamp(static_cast<int>(p.x), minX, maxX),
                        std::clamp(static_cast<int>(p.y), minTop, maxY),
                        sz);
                    if (overlapsPlaced(cand)) continue;
                    const int hits = CountOverlaps(expandedForIcons(cand), desktopIconRects);
                    if (!haveFallback ||
                        hits < bestHits ||
                        (hits == bestHits && cand.left > bestX) ||
                        (hits == bestHits && cand.left == bestX && cand.top < bestY)) {
                        haveFallback = true;
                        bestHits = hits;
                        bestX = cand.left;
                        bestY = cand.top;
                    }
                }
            }
            if (haveFallback) {
                chosen = POINT{bestX, bestY};
                if (bestHits > 0) {
                    result.needMoveObstructingIcons = true;
                }
            } else {
                result.needMoveObstructingIcons = true;
            }
        }

        result.newPositions[idx] = chosen;
        result.moved[idx] = (chosen.x != cards[idx].x || chosen.y != cards[idx].y);
        placedCards.push_back(expandedForCards(rectAt(chosen.x, chosen.y, sz)));
    }

    return result;
}

void DesktopWidgetsManager::RelocateCardsAfterDesktopRestore() {
    if (!initialized_ || !enabled_) return;
    const RECT wa = GetPrimaryWorkArea();
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const auto iconRects = CollectDesktopIconScreenRects(scale);
    if (iconRects.empty()) return;

    std::vector<RestoreRelocateCardInput> inputs;
    inputs.reserve(6);
    for (const auto& c : cards_) {
        const bool isShown = c.enabled && c.created && c.surface.Handle() != nullptr;
        inputs.push_back({isShown, c.size, c.x, c.y});
    }

    const RestoreRelocateResult plan = PlanRelocationAfterRestore(inputs, iconRects, wa, scale);

    bool anyMoved = false;
    for (size_t i = 0; i < 6; ++i) {
        if (!plan.moved[i]) continue;
        WidgetCard& c = cards_[i];
        if (!c.enabled || !c.created || !c.surface.Handle()) continue;
        c.x = static_cast<int>(plan.newPositions[i].x);
        c.y = static_cast<int>(plan.newPositions[i].y);
        c.surface.SyncPosition(c.x, c.y);
        // Never pass SWP_SHOWWINDOW — keep hidden cards hidden.
        SetWindowPos(c.surface.Handle(), HWND_BOTTOM, c.x, c.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        anyMoved = true;
    }

    if (anyMoved) {
        SaveState();
    }

    if (plan.needMoveObstructingIcons) {
        std::vector<RECT> visibleCardRects;
        visibleCardRects.reserve(6);
        for (const auto& c : cards_) {
            if (!c.enabled || !c.created || !c.surface.Handle()) continue;
            RECT rc{};
            if (GetWindowRect(c.surface.Handle(), &rc)) {
                visibleCardRects.push_back(rc);
            }
        }
        if (!visibleCardRects.empty()) {
            DesktopOrganizer::MoveDesktopIconsAwayFromRectsWithFreeze(visibleCardRects, 180);
        }
    }
}

void DesktopWidgetsManager::EnforceDesktopIconExclusion(bool forceAll) {
    // Widget cards stay anchored where the user placed them; any overlapping desktop icon yields instead.
    if (!enabled_) return;
    if (restoreSuppressDepth_.load() > 0 || GetTickCount64() < suppressWatcherUntil_.load()) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    (void)forceAll;

    std::vector<RECT> cardRects;
    cardRects.reserve(6);
    for (const auto& c : cards_) {
        if (c.dragging) return;
        if (!c.enabled || !c.created || !c.surface.Handle()) continue;
        RECT rc{};
        if (GetWindowRect(c.surface.Handle(), &rc)) {
            cardRects.push_back(rc);
        }
    }
    if (cardRects.empty()) return;

    DesktopOrganizer::MoveDesktopIconsAwayFromRects(cardRects);
}

void DesktopWidgetsManager::StartDesktopWatcher() {
    if (!enabled_ || desktopWatchRunning_.load()) return;
    if (!tickHostHwnd_ || !IsWindow(tickHostHwnd_)) return;

    if (!desktopWatchStop_) {
        desktopWatchStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(desktopWatchStop_);
    }
    if (!desktopWatchStop_) return;

    desktopWatchPosted_.store(false);
    desktopWatchRunning_.store(true);
    desktopWatchThread_ = std::thread([this]() {
        DesktopWatchLoop();
    });
}

void DesktopWidgetsManager::StopDesktopWatcher() {
    if (!desktopWatchRunning_.load() && !desktopWatchThread_.joinable()) {
        if (desktopWatchStop_) {
            CloseHandle(desktopWatchStop_);
            desktopWatchStop_ = nullptr;
        }
        return;
    }
    desktopWatchRunning_.store(false);
    if (desktopWatchStop_) {
        SetEvent(desktopWatchStop_);
    }
    if (desktopWatchThread_.joinable()) {
        desktopWatchThread_.join();
    }
    if (desktopWatchStop_) {
        CloseHandle(desktopWatchStop_);
        desktopWatchStop_ = nullptr;
    }
    desktopWatchPosted_.store(false);
    DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
}

void DesktopWidgetsManager::DesktopWatchLoop() {
    struct WatchEntry {
        HANDLE hDir = INVALID_HANDLE_VALUE;
        HANDLE hEvent = nullptr;
        OVERLAPPED ov{};
        std::vector<uint8_t> buf;
    };

    std::vector<std::filesystem::path> dirs;
    const auto userDesk = DesktopOrganizer::UserDesktopDir();
    if (!userDesk.empty()) dirs.push_back(userDesk);
    const auto pubDesk = DesktopOrganizer::PublicDesktopDir();
    if (!pubDesk.empty() && (userDesk.empty() || _wcsicmp(pubDesk.wstring().c_str(), userDesk.wstring().c_str()) != 0)) {
        dirs.push_back(pubDesk);
    }

    std::vector<WatchEntry> entries;
    entries.reserve(dirs.size());
    for (const auto& d : dirs) {
        HANDLE hDir = CreateFileW(
            d.wstring().c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hDir == INVALID_HANDLE_VALUE) continue;
        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(hDir);
            continue;
        }
        WatchEntry we;
        we.hDir = hDir;
        we.hEvent = hEv;
        we.buf.resize(16 * 1024);
        entries.push_back(std::move(we));
    }

    if (entries.empty()) {
        desktopWatchRunning_.store(false);
        return;
    }

    auto issueWatch = [](WatchEntry& we) -> bool {
        ResetEvent(we.hEvent);
        we.ov = OVERLAPPED{};
        we.ov.hEvent = we.hEvent;
        DWORD dummy = 0;
        const BOOL ok = ReadDirectoryChangesW(
            we.hDir,
            we.buf.data(),
            static_cast<DWORD>(we.buf.size()),
            FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
            &dummy,
            &we.ov,
            nullptr);
        return ok != FALSE || GetLastError() == ERROR_IO_PENDING;
    };

    for (auto& we : entries) {
        issueWatch(we);
    }

    std::vector<HANDLE> waitHandles;
    waitHandles.reserve(1 + entries.size());
    waitHandles.push_back(desktopWatchStop_);
    for (const auto& we : entries) {
        waitHandles.push_back(we.hEvent);
    }

    while (desktopWatchRunning_.load()) {
        const DWORD wr = WaitForMultipleObjects(
            static_cast<DWORD>(waitHandles.size()),
            waitHandles.data(),
            FALSE,
            INFINITE);
        if (wr == WAIT_OBJECT_0 || !desktopWatchRunning_.load()) {
            break;
        }
        if (wr > WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + waitHandles.size()) {
            const size_t idx = static_cast<size_t>(wr - WAIT_OBJECT_0 - 1);
            WatchEntry& we = entries[idx];
            DWORD transferred = 0;
            bool shouldNotify = false;
            if (GetOverlappedResult(we.hDir, &we.ov, &transferred, FALSE) && transferred > 0) {
                const uint8_t* ptr = we.buf.data();
                while (true) {
                    const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(ptr);
                    if (fni->Action == FILE_ACTION_ADDED || fni->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                        std::wstring name(fni->FileName, fni->FileNameLength / sizeof(wchar_t));
                        const std::wstring base = std::filesystem::path(name).filename().wstring();
                        if (_wcsicmp(base.c_str(), L"desktop.ini") != 0 &&
                            _wcsicmp(base.c_str(), L"thumbs.db") != 0) {
                            shouldNotify = true;
                        }
                    }
                    if (fni->NextEntryOffset == 0) break;
                    ptr += fni->NextEntryOffset;
                }
            }
            const bool restoreSuppressed =
                restoreSuppressDepth_.load() > 0 || GetTickCount64() < suppressWatcherUntil_.load();
            if (shouldNotify && !restoreSuppressed && !desktopWatchPosted_.exchange(true)) {
                HWND host = tickHostHwnd_;
                if (host && IsWindow(host)) {
                    const bool lbtnDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                    if (!lbtnDown) {
                        DesktopOrganizer::FreezeDesktopRedrawImmediate();
                    }
                    if (!PostMessageW(host, kWmDesktopFileAdded, 0, 0)) {
                        if (!lbtnDown) {
                            DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
                        }
                        desktopWatchPosted_.store(false);
                    }
                } else {
                    desktopWatchPosted_.store(false);
                }
            }
            if (desktopWatchRunning_.load()) {
                issueWatch(we);
            }
        } else {
            break;
        }
    }

    for (auto& we : entries) {
        CancelIoEx(we.hDir, &we.ov);
        DWORD dummy = 0;
        GetOverlappedResult(we.hDir, &we.ov, &dummy, TRUE);
        CloseHandle(we.hEvent);
        CloseHandle(we.hDir);
    }
    desktopWatchRunning_.store(false);
}

void DesktopWidgetsManager::CreateOrUpdateCardWindow(WidgetCard& card, bool showImmediately) {
    const float dpi = static_cast<float>(LayeredSurface::QueryPrimaryMonitorDpi());
    const float scale = (dpi > 0.0f ? dpi : 96.0f) / 96.0f;
    const D2D1_SIZE_F szDip = SizeDipFor(card.size);
    const int wPx = static_cast<int>(std::lround(szDip.width * scale));
    const int hPx = static_cast<int>(std::lround(szDip.height * scale));
    ClampCardToWorkArea(card);

    const UINT showFlag = showImmediately ? SWP_SHOWWINDOW : 0;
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
        SetWindowPos(card.surface.Handle(), HWND_BOTTOM, card.x, card.y, wPx, hPx, SWP_NOACTIVATE | showFlag);
    } else {
        card.surface.SetDpi(dpi);
        card.surface.SyncPosition(card.x, card.y);
        card.surface.Resize(wPx, hPx);
        SetWindowPos(card.surface.Handle(), HWND_BOTTOM, card.x, card.y, wPx, hPx, SWP_NOACTIVATE | showFlag);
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
    if (todoTipSurface_.Handle()) {
        ShowWindow(todoTipSurface_.Handle(), SW_HIDE);
        todoTipSurface_.Destroy();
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
                const double heldPos = mediaSnap_.positionSec;
                const bool holdSeek = (cards_[5].scrubMode == 1) || (GetTickCount64() < seekHoldUntil_);
                const float heldVol = mediaSnap_.appVolume;
                const bool heldMuted = mediaSnap_.appMuted;
                const bool holdVol = (cards_[5].scrubMode == 2) || (GetTickCount64() < volHoldUntil_);
                mediaSnap_ = MediaController::Instance().GetSnapshot();
                const ULONGLONG nowTick = GetTickCount64();
                if (nowTick < playHoldUntil_ && mediaSnap_.hasSession) {
                    if (mediaSnap_.isPlaying == heldIsPlaying_) {
                        playHoldUntil_ = 0;
                    } else {
                        mediaSnap_.isPlaying = heldIsPlaying_;
                    }
                }
                if (holdSeek && mediaSnap_.hasSession) {
                    mediaSnap_.positionSec = std::clamp(heldPos, 0.0, mediaSnap_.durationSec > 0.0 ? mediaSnap_.durationSec : heldPos);
                }
                if (holdVol && mediaSnap_.hasSession) {
                    mediaSnap_.appVolume = heldVol;
                    mediaSnap_.appMuted = heldMuted;
                }
                if (cards_[5].created && cards_[5].enabled && cards_[5].surface.Handle()) {
                    const bool wantAnim = mediaSnap_.hasSession && mediaSnap_.isPlaying && !cards_[5].dragging;
                    if (wantAnim) SetTimer(cards_[5].surface.Handle(), kTimerMediaAnim, 33, nullptr);
                    else KillTimer(cards_[5].surface.Handle(), kTimerMediaAnim);
                }
                if (tickCounter_ % 600 == 0) {
                    RefreshWeatherState(true);
                }
                bool anyDragging = false;
                for (const auto& c : cards_) {
                    if (c.dragging) { anyDragging = true; break; }
                }
                for (auto& c : cards_) {
                    if (c.created && c.enabled && !c.dragging && c.scrubMode == 0) {
                        RenderCard(c, true);
                    }
                }
                if (!anyDragging && tickCounter_ % 2 == 0) {
                    EnforceDesktopIconExclusion(false);
                }
            } else if (wParam == kTimerMediaAnim && card.kind == WidgetKind::Media) {
                if (!mediaSnap_.hasSession || !mediaSnap_.isPlaying || !card.enabled) {
                    KillTimer(hwnd, kTimerMediaAnim);
                    mediaVisEnergy_ = 0.0f;
                    return 0;
                }
                if (card.dragging) return 0;
                const float peak = MediaController::Instance().GetLiveAudioPeak();
                const float targetE = (std::max)(0.16f, std::clamp(peak * 1.45f, 0.0f, 1.0f));
                const float coeff = (targetE > mediaVisEnergy_) ? 0.42f : 0.14f;
                mediaVisEnergy_ += (targetE - mediaVisEnergy_) * coeff;
                mediaVisPhase_ += 0.14f;
                for (int i = 0; i < 20; ++i) {
                    const float fi = static_cast<float>(i);
                    const float norm = std::sin(mediaVisPhase_ * 1.15f + fi * 0.58f) * 0.42f +
                                       std::sin(mediaVisPhase_ * 2.05f - fi * 0.37f) * 0.32f +
                                       0.26f;
                    const float centerBell = 0.45f + 0.55f * std::sin((fi + 0.5f) / 20.0f * kPi);
                    const float rawH = std::clamp((0.12f + std::abs(norm) * 0.92f) * mediaVisEnergy_ * centerBell, 0.06f, 1.0f);
                    mediaVisBars_[i] += (rawH - mediaVisBars_[i]) * 0.38f;
                }
                RenderCard(card, true);
            } else if (wParam == kTimerMediaFeedback && card.kind == WidgetKind::Media) {
                const ULONGLONG now = GetTickCount64();
                if (now < playHoldUntil_ && mediaSnap_.hasSession) {
                    mediaSnap_.isPlaying = heldIsPlaying_;
                }
                if (!mediaPressId_.empty() && now >= mediaFlashUntil_) {
                    mediaPressId_.clear();
                }
                if (now >= mediaFlashUntil_ && now >= volHudUntil_) {
                    KillTimer(hwnd, kTimerMediaFeedback);
                }
                if (!card.dragging && card.enabled) {
                    RenderCard(card, true);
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
        case kWmDesktopFileAdded: {
            desktopWatchPosted_.store(false);
            if (!enabled_ ||
                restoreSuppressDepth_.load() > 0 ||
                GetTickCount64() < suppressWatcherUntil_.load() ||
                (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
                return 0;
            }
            std::vector<RECT> cardRects;
            cardRects.reserve(6);
            for (const auto& c : cards_) {
                if (c.dragging) {
                    DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
                    return 0;
                }
                if (!c.enabled || !c.created || !c.surface.Handle()) continue;
                RECT rc{};
                if (GetWindowRect(c.surface.Handle(), &rc)) {
                    cardRects.push_back(rc);
                }
            }
            if (!cardRects.empty()) {
                DesktopOrganizer::MoveDesktopIconsAwayFromRectsWithFreeze(cardRects, 220);
            } else {
                DesktopOrganizer::UnfreezeDesktopRedrawImmediate();
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (card.scrubMode != 0 && card.kind == WidgetKind::Media) {
                const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
                const float rw = (std::max)(1.0f, card.scrubRect.right - card.scrubRect.left);
                const float ratio = std::clamp((dx - card.scrubRect.left) / rw, 0.0f, 1.0f);
                if (card.scrubMode == 1 && mediaSnap_.durationSec > 0.5) {
                    mediaSnap_.positionSec = static_cast<double>(ratio) * mediaSnap_.durationSec;
                    RenderCard(card, true);
                } else if (card.scrubMode == 2) {
                    mediaSnap_.appVolume = ratio;
                    if (ratio > 0.005f) mediaSnap_.appMuted = false;
                    volHudUntil_ = GetTickCount64() + 1200ULL;
                    volHoldUntil_ = GetTickCount64() + 1000ULL;
                    MediaController::Instance().SetAppVolume(ratio);
                    RenderCard(card, true);
                }
                return 0;
            }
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
                SetWindowPos(hwnd, nullptr, card.x, card.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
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
            } else if (card.kind == WidgetKind::Media) {
                if (!card.hovering) {
                    card.hovering = true;
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                }
                const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
                const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
                std::string nextHov;
                for (auto it = card.hits.rbegin(); it != card.hits.rend(); ++it) {
                    if (PtInRectF(it->rect, dx, dy)) {
                        nextHov = it->id;
                        break;
                    }
                }
                if (nextHov != mediaHoverId_) {
                    mediaHoverId_ = std::move(nextHov);
                    RenderCard(card, true);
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
            } else if (card.kind == WidgetKind::Media && !mediaHoverId_.empty()) {
                mediaHoverId_.clear();
                RenderCard(card, true);
            }
            return 0;
        case WM_MOUSEWHEEL: {
            if (card.kind == WidgetKind::Media && mediaSnap_.hasSession && mediaSnap_.hasAppVolume) {
                const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const float step = (delta > 0) ? 0.05f : -0.05f;
                const float nextV = std::clamp(mediaSnap_.appVolume + step, 0.0f, 1.0f);
                mediaSnap_.appVolume = nextV;
                if (nextV > 0.005f) mediaSnap_.appMuted = false;
                volHudUntil_ = GetTickCount64() + 1200ULL;
                volHoldUntil_ = GetTickCount64() + 1000ULL;
                SetTimer(hwnd, kTimerMediaFeedback, 120, nullptr);
                MediaController::Instance().SetAppVolume(nextV);
                RenderCard(card, true);
                return 0;
            }
            break;
        }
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
                if (it->id == "note-dot") {
                    static const char* kThemes[4] = {"amber", "white", "mint", "sky"};
                    if (it->index >= 0 && it->index < 4) {
                        noteTheme_ = kThemes[it->index];
                        SaveState();
                        RenderCard(card, true);
                    }
                    return 0;
                }
                if (it->id == "note-cycle") {
                    static const char* kThemes[4] = {"amber", "white", "mint", "sky"};
                    int cur = 0;
                    for (int i = 0; i < 4; ++i) if (noteTheme_ == kThemes[i]) cur = i;
                    noteTheme_ = kThemes[(cur + 1) % 4];
                    SaveState();
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "note-edit") {
                    std::wstring nextText;
                    if (ShowNoteEditorModal(ctx_, hInstance_, isDark_, card.surface.Dpi(), noteTheme_, noteText_, nextText)) {
                        noteText_ = std::move(nextText);
                        noteUpdatedStr_ = NowTimeShort();
                        SaveState();
                        RenderCard(card, true);
                    }
                    return 0;
                }
                if (it->id == "media-source") {
                    if (mediaSnap_.sessionCount >= 2) {
                        MediaController::Instance().CycleSession();
                    } else {
                        MediaController::Instance().ActivateSourceApp();
                    }
                    return 0;
                }
                if (it->id == "media-jump") {
                    MediaController::Instance().ActivateSourceApp();
                    return 0;
                }
                if (it->id == "media-prev") {
                    mediaPressId_ = "media-prev";
                    mediaFlashUntil_ = GetTickCount64() + 180ULL;
                    SetTimer(hwnd, kTimerMediaFeedback, 120, nullptr);
                    MediaController::Instance().PrevTrack();
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "media-toggle") {
                    const bool nextPlaying = !mediaSnap_.isPlaying;
                    mediaSnap_.isPlaying = nextPlaying;
                    heldIsPlaying_ = nextPlaying;
                    playHoldUntil_ = GetTickCount64() + 1800ULL;
                    if (nextPlaying) {
                        SetTimer(hwnd, kTimerMediaAnim, 33, nullptr);
                    } else {
                        KillTimer(hwnd, kTimerMediaAnim);
                        mediaVisEnergy_ = 0.0f;
                    }
                    mediaPressId_ = "media-toggle";
                    mediaFlashUntil_ = GetTickCount64() + 180ULL;
                    SetTimer(hwnd, kTimerMediaFeedback, 120, nullptr);
                    MediaController::Instance().TogglePlayPause();
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "media-next") {
                    mediaPressId_ = "media-next";
                    mediaFlashUntil_ = GetTickCount64() + 180ULL;
                    SetTimer(hwnd, kTimerMediaFeedback, 120, nullptr);
                    MediaController::Instance().NextTrack();
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "media-seek" && mediaSnap_.durationSec > 0.5) {
                    const float rw = (std::max)(1.0f, it->rect.right - it->rect.left);
                    const double ratio = std::clamp(static_cast<double>(dx - it->rect.left) / rw, 0.0, 1.0);
                    mediaSnap_.positionSec = ratio * mediaSnap_.durationSec;
                    card.scrubMode = 1;
                    card.scrubRect = it->rect;
                    SetCapture(hwnd);
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "media-mute") {
                    mediaSnap_.appMuted = !mediaSnap_.appMuted;
                    mediaPressId_ = "media-mute";
                    mediaFlashUntil_ = GetTickCount64() + 180ULL;
                    volHudUntil_ = GetTickCount64() + 1200ULL;
                    volHoldUntil_ = GetTickCount64() + 1000ULL;
                    SetTimer(hwnd, kTimerMediaFeedback, 120, nullptr);
                    MediaController::Instance().ToggleAppMute();
                    RenderCard(card, true);
                    return 0;
                }
                if (it->id == "media-vol") {
                    const float rw = (std::max)(1.0f, it->rect.right - it->rect.left);
                    const float v = std::clamp((dx - it->rect.left) / rw, 0.0f, 1.0f);
                    mediaSnap_.appVolume = v;
                    if (v > 0.005f) mediaSnap_.appMuted = false;
                    volHudUntil_ = GetTickCount64() + 1200ULL;
                    volHoldUntil_ = GetTickCount64() + 1000ULL;
                    card.scrubMode = 2;
                    card.scrubRect = it->rect;
                    SetCapture(hwnd);
                    MediaController::Instance().SetAppVolume(v);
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
            if (card.scrubMode != 0) {
                if (card.scrubMode == 1 && mediaSnap_.durationSec > 0.5) {
                    MediaController::Instance().SeekTo(mediaSnap_.positionSec);
                    seekHoldUntil_ = GetTickCount64() + 1500ULL;
                } else if (card.scrubMode == 2) {
                    volHudUntil_ = GetTickCount64() + 900ULL;
                    SetTimer(hwnd, kTimerMediaFeedback, 120, nullptr);
                }
                card.scrubMode = 0;
                if (GetCapture() == hwnd) ReleaseCapture();
                RenderCard(card, true);
                return 0;
            }
            if (card.dragging) {
                card.dragging = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                ResolveOverlap(card);
                SetWindowPos(hwnd, HWND_BOTTOM, card.x, card.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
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
            card.scrubMode = 0;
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
    } else if (card.kind == WidgetKind::Note) {
        items.push_back({40, L"编辑便签内容…"});
        items.push_back({41, L"暖黄便签", false, noteTheme_ == "amber"});
        items.push_back({42, L"霜白便签", false, noteTheme_ == "white"});
        items.push_back({43, L"薄荷便签", false, noteTheme_ == "mint"});
        items.push_back({44, L"晴蓝便签", false, noteTheme_ == "sky"});
        items.push_back({45, L"清空便签内容", false, false, true});
        items.push_back({0, L"", true});
    } else if (card.kind == WidgetKind::Media) {
        if (mediaSnap_.hasSession) {
            items.push_back({50, L"打开播放来源应用"});
            if (mediaSnap_.sessionCount >= 2) {
                items.push_back({51, L"切换播放源"});
            }
            items.push_back({0, L"", true});
        }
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
    } else if (cmd == 40) {
        std::wstring nextText;
        if (ShowNoteEditorModal(ctx_, hInstance_, isDark_, card.surface.Dpi(), noteTheme_, noteText_, nextText)) {
            noteText_ = std::move(nextText);
            noteUpdatedStr_ = NowTimeShort();
            SaveState();
            RenderCard(card, true);
        }
    } else if (cmd >= 41 && cmd <= 44) {
        static const char* kThemes[4] = {"amber", "white", "mint", "sky"};
        noteTheme_ = kThemes[cmd - 41];
        SaveState();
        RenderCard(card, true);
    } else if (cmd == 45) {
        noteText_.clear();
        noteUpdatedStr_ = NowTimeShort();
        SaveState();
        RenderCard(card, true);
    } else if (cmd == 50) {
        MediaController::Instance().ActivateSourceApp();
    } else if (cmd == 51) {
        MediaController::Instance().CycleSession();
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
    mk(fontMediaTitle_, 13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontMediaTitleL_, 15.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontMediaTitleCenter_, 12.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    mk(fontMediaArtistCenter_, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    auto mkWrap = [&](ComPtr<IDWriteTextFormat>& out, float sz) {
        if (out) return;
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
        if (out) {
            out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
    };
    mkWrap(fontNoteBody_, 12.5f);
    mkWrap(fontNoteBodyS_, 11.5f);
    mkWrap(fontNoteBodyL_, 13.5f);
}

void DesktopWidgetsManager::ReleaseFonts() {
    fontKicker_.Reset(); fontTimeBig_.Reset(); fontTimeMed_.Reset(); fontTempBig_.Reset();
    fontTitle_.Reset(); fontBody_.Reset(); fontBodyL_.Reset(); fontSmall_.Reset();
    fontTiny_.Reset(); fontTinyCenter_.Reset(); fontDayNum_.Reset(); fontDayTag_.Reset();
    fontValCenter_.Reset(); fontValRight_.Reset(); fontPill_.Reset();
    fontNoteBody_.Reset(); fontNoteBodyS_.Reset(); fontNoteBodyL_.Reset();
    fontMediaTitle_.Reset(); fontMediaTitleL_.Reset();
    fontMediaTitleCenter_.Reset(); fontMediaArtistCenter_.Reset();
    cachedArtworkBmp_.Reset();
    cachedArtworkHash_ = 0;
    cachedArtworkRt_ = nullptr;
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

void DesktopWidgetsManager::EnsureMediaArtworkBitmap(WidgetCard& card, const MediaSnapshot& media) {
    ID2D1DCRenderTarget* rt = card.surface.RenderTarget();
    if (!rt) return;
    if (media.artworkHash == 0 || media.artworkBgra.empty() || media.artworkW <= 0 || media.artworkH <= 0) {
        if (cachedArtworkRt_ == rt) {
            cachedArtworkBmp_.Reset();
            cachedArtworkHash_ = 0;
        }
        return;
    }
    if (cachedArtworkBmp_ && cachedArtworkRt_ == rt && cachedArtworkHash_ == media.artworkHash) return;
    cachedArtworkBmp_.Reset();
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (SUCCEEDED(rt->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(media.artworkW), static_cast<UINT32>(media.artworkH)),
            media.artworkBgra.data(),
            static_cast<UINT32>(media.artworkW * 4),
            &props,
            &cachedArtworkBmp_)) && cachedArtworkBmp_) {
        cachedArtworkHash_ = media.artworkHash;
        cachedArtworkRt_ = rt;
    }
}

void DesktopWidgetsManager::DrawNoteContent(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    WidgetCard& card,
    float w, float h) {
    // Locked tokens: preset=sequoia-glass, noteTheme=amber, notePaperStyle=header-tint, noteShowMeta=true
    D2D1_COLOR_F hdrTint = isDark_ ? Rgba(92, 66, 24, 0.72f) : Rgba(255, 243, 199, 0.78f);
    D2D1_COLOR_F accentIcon = Rgba(217, 119, 6, 1.0f);
    if (noteTheme_ == "white") {
        hdrTint = isDark_ ? Rgba(42, 49, 64, 0.70f) : Rgba(241, 245, 249, 0.80f);
        accentIcon = Rgba(100, 116, 139, 1.0f);
    } else if (noteTheme_ == "mint") {
        hdrTint = isDark_ ? Rgba(19, 78, 58, 0.72f) : Rgba(209, 250, 229, 0.80f);
        accentIcon = Rgba(5, 150, 105, 1.0f);
    } else if (noteTheme_ == "sky") {
        hdrTint = isDark_ ? Rgba(23, 62, 92, 0.72f) : Rgba(224, 242, 254, 0.80f);
        accentIcon = Rgba(2, 132, 199, 1.0f);
    }

    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F sep = isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.07f);
    const float hdrH = 36.0f;
    const float metaH = 26.0f;

    // Clipped header-tint band inside card rounded rect
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), kRadiusDip, kRadiusDip), &geo)) && geo) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);
        br->SetColor(hdrTint);
        rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, w, hdrH), br);
        br->SetColor(sep);
        rt->DrawLine(D2D1::Point2F(0.0f, hdrH - 0.5f), D2D1::Point2F(w, hdrH - 0.5f), br, 1.0f);
        rt->PopLayer();
    }

    // Minimal note document glyph
    const D2D1_RECT_F docRc = D2D1::RectF(14.0f, 11.5f, 25.0f, 24.5f);
    br->SetColor(accentIcon);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(docRc, 2.0f, 2.0f), br, 1.5f);
    rt->DrawLine(D2D1::Point2F(16.8f, 16.0f), D2D1::Point2F(22.2f, 16.0f), br, 1.2f);
    rt->DrawLine(D2D1::Point2F(16.8f, 19.8f), D2D1::Point2F(20.6f, 19.8f), br, 1.2f);

    br->SetColor(fg);
    rt->DrawTextW(L"速记便签", 4, fontTitle_.Get(), D2D1::RectF(31.0f, 8.0f, 120.0f, 28.0f), br);

    // Color swatches
    static const char* kKeys[4] = {"amber", "white", "mint", "sky"};
    static const D2D1_COLOR_F kCols[4] = {
        Rgba(251, 191, 36), Rgba(226, 232, 240), Rgba(52, 211, 153), Rgba(56, 189, 248)
    };
    if (card.size == WidgetSize::S) {
        int curIdx = 0;
        for (int i = 0; i < 4; ++i) if (noteTheme_ == kKeys[i]) curIdx = i;
        const float cx = w - 20.0f, cy = hdrH * 0.5f;
        br->SetColor(kCols[curIdx]);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.5f, 5.5f), br);
        br->SetColor(Rgba(0, 122, 255, 0.90f));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.2f, 6.2f), br, 1.3f);
        card.hits.push_back({"note-cycle", D2D1::RectF(cx - 10.0f, cy - 10.0f, cx + 10.0f, cy + 10.0f), curIdx});
    } else {
        float dx = w - 18.0f;
        const float cy = hdrH * 0.5f;
        for (int i = 3; i >= 0; --i) {
            const bool active = (noteTheme_ == kKeys[i]);
            br->SetColor(kCols[i]);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, cy), 5.2f, 5.2f), br);
            if (active) {
                br->SetColor(Rgba(0, 122, 255, 0.95f));
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dx, cy), 6.4f, 6.4f), br, 1.4f);
            } else {
                br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.25f) : Rgba(15, 23, 42, 0.16f));
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dx, cy), 5.2f, 5.2f), br, 1.0f);
            }
            card.hits.push_back({"note-dot", D2D1::RectF(dx - 8.0f, cy - 10.0f, dx + 8.0f, cy + 10.0f), i});
            dx -= 17.0f;
        }
    }

    // Body text (clickable to open multi-line Note Editor modal)
    const D2D1_RECT_F bodyRc = D2D1::RectF(14.0f, hdrH + 9.0f, w - 14.0f, h - metaH - 6.0f);
    IDWriteTextFormat* bodyFmt = (card.size == WidgetSize::S) ? fontNoteBodyS_.Get()
                               : (card.size == WidgetSize::L ? fontNoteBodyL_.Get() : fontNoteBody_.Get());
    if (noteText_.empty()) {
        br->SetColor(muted);
        rt->DrawTextW(L"点击输入随手记…", 8, bodyFmt, bodyRc, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    } else {
        br->SetColor(fg);
        rt->DrawTextW(noteText_.c_str(), static_cast<UINT32>(noteText_.size()), bodyFmt, bodyRc, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    card.hits.push_back({"note-edit", D2D1::RectF(10.0f, hdrH + 2.0f, w - 10.0f, h - metaH - 2.0f), 0});

    // Bottom meta strip (locked: noteShowMeta=true)
    const float metaTop = h - metaH;
    br->SetColor(sep);
    rt->DrawLine(D2D1::Point2F(14.0f, metaTop + 0.5f), D2D1::Point2F(w - 14.0f, metaTop + 0.5f), br, 0.8f);
    br->SetColor(muted);
    rt->DrawTextW(noteUpdatedStr_.c_str(), static_cast<UINT32>(noteUpdatedStr_.size()), fontTiny_.Get(),
                  D2D1::RectF(14.0f, metaTop + 2.0f, w * 0.65f, h - 4.0f), br);
    wchar_t cntBuf[24]{};
    swprintf_s(cntBuf, L"%zu 字", noteText_.size());
    rt->DrawTextW(cntBuf, static_cast<UINT32>(wcslen(cntBuf)), fontValRight_.Get(),
                  D2D1::RectF(w * 0.55f, metaTop + 2.0f, w - 14.0f, h - 4.0f), br);
}

void DesktopWidgetsManager::DrawMediaContent(
    ID2D1DCRenderTarget* rt,
    ID2D1SolidColorBrush* br,
    WidgetCard& card,
    float w, float h,
    const MediaSnapshot& media) {
    const D2D1_COLOR_F fg = isDark_ ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F appleBlue = Rgba(0, 122, 255, 1.0f);
    const D2D1_COLOR_F trackBg = isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.11f);
    const D2D1_COLOR_F chipBg = isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.055f);
    const D2D1_COLOR_F chipBorder = isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(15, 23, 42, 0.08f);

    // Locked ambient-tint glow + live Core Audio Music Rhythm Visualizer clipped strictly inside card bounds
    {
        ComPtr<ID2D1RoundedRectangleGeometry> geo;
        if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), kRadiusDip, kRadiusDip), &geo)) && geo) {
            rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);
            if (media.hasSession) {
                D2D1_GRADIENT_STOP stops[2] = {
                    {0.0f, Rgba(media.accentR, media.accentG, media.accentB, isDark_ ? 0.28f : 0.20f)},
                    {1.0f, Rgba(media.accentR, media.accentG, media.accentB, 0.0f)},
                };
                ComPtr<ID2D1GradientStopCollection> sc;
                if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &sc)) && sc) {
                    ComPtr<ID2D1LinearGradientBrush> gb;
                    if (SUCCEEDED(rt->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(w * 0.85f, h * 0.85f)),
                            sc.Get(), &gb)) && gb) {
                        rt->FillRectangle(D2D1::RectF(0, 0, w, h), gb.Get());
                    }
                }

                // Dual translucent aurora sine-wave ribbons + soft frosted rhythm bars (only when playing/energized)
                const float energy = media.isPlaying ? (std::max)(0.16f, mediaVisEnergy_) : 0.06f;
                const float ampBase = (card.size == WidgetSize::L ? 28.0f : (card.size == WidgetSize::S ? 14.0f : 18.0f)) * energy;
                const float waveY1 = h - (card.size == WidgetSize::L ? 66.0f : (card.size == WidgetSize::S ? 32.0f : 38.0f));
                const float waveY2 = h - (card.size == WidgetSize::L ? 44.0f : (card.size == WidgetSize::S ? 20.0f : 22.0f));

                auto drawWave = [&](float baseY, float amp, float freq, float phaseShift, D2D1_COLOR_F col) {
                    ComPtr<ID2D1PathGeometry> wg;
                    if (FAILED(ctx_.D2DFactory()->CreatePathGeometry(&wg)) || !wg) return;
                    ComPtr<ID2D1GeometrySink> sink;
                    if (FAILED(wg->Open(&sink)) || !sink) return;
                    const int steps = 28;
                    sink->BeginFigure(D2D1::Point2F(0.0f, h), D2D1_FIGURE_BEGIN_FILLED);
                    for (int si = 0; si <= steps; ++si) {
                        const float t = static_cast<float>(si) / static_cast<float>(steps);
                        const float x = t * w;
                        const float y = baseY + std::sin(t * freq * kPi + mediaVisPhase_ + phaseShift) * amp
                                              + std::sin(t * (freq * 1.9f) * kPi - mediaVisPhase_ * 0.7f + phaseShift) * (amp * 0.35f);
                        sink->AddLine(D2D1::Point2F(x, y));
                    }
                    sink->AddLine(D2D1::Point2F(w, h));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    br->SetColor(col);
                    rt->FillGeometry(wg.Get(), br);
                };

                drawWave(waveY1, ampBase, 2.2f, 0.0f, Rgba(media.accentR, media.accentG, media.accentB, isDark_ ? 0.16f : 0.13f));
                drawWave(waveY2, ampBase * 0.85f, 2.8f, 1.85f, Rgba(0, 122, 255, isDark_ ? 0.14f : 0.10f));

                if (media.isPlaying) {
                    const int barCount = (card.size == WidgetSize::S) ? 12 : 20;
                    const float sidePad = (card.size == WidgetSize::S) ? 14.0f : 18.0f;
                    const float usableW = w - sidePad * 2.0f;
                    const float step = usableW / static_cast<float>(barCount);
                    const float bw = (std::max)(2.5f, step * 0.44f);
                    const float maxBarH = (card.size == WidgetSize::L ? 34.0f : (card.size == WidgetSize::S ? 22.0f : 16.0f));
                    const float barBot = (card.size == WidgetSize::L)
                        ? (h - 6.0f)
                        : ((media.durationSec > 0.5) ? (h - 42.0f) : (h - 14.0f));
                    br->SetColor(Rgba(media.accentR, media.accentG, media.accentB, isDark_ ? 0.22f : 0.16f));
                    for (int bi = 0; bi < barCount; ++bi) {
                        const int srcIdx = (barCount == 20) ? bi : (bi * 20 / barCount);
                        const float bh = (std::max)(4.0f, mediaVisBars_[srcIdx] * maxBarH);
                        const float bx = sidePad + static_cast<float>(bi) * step + (step - bw) * 0.5f;
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, barBot - bh, bx + bw, barBot), bw * 0.5f, bw * 0.5f), br);
                    }
                }
            }
            rt->PopLayer();
        }
    }

    if (!media.hasSession) {
        const float cx = w * 0.5f, cy = h * 0.5f - (card.size == WidgetSize::S ? 12.0f : 14.0f);
        const D2D1_RECT_F badge = D2D1::RectF(14.0f, 12.0f, 92.0f, 31.0f);
        br->SetColor(chipBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(badge, 9.5f, 9.5f), br);
        br->SetColor(chipBorder);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(badge, 9.5f, 9.5f), br, 0.8f);
        br->SetColor(muted);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(23.0f, 21.5f), 2.8f, 2.8f), br);
        rt->DrawTextW(L"媒体控制", 4, fontTiny_.Get(), D2D1::RectF(30.0f, 12.0f, 88.0f, 31.0f), br);

        const D2D1_RECT_F ico = D2D1::RectF(cx - 21.0f, cy - 21.0f, cx + 21.0f, cy + 21.0f);
        br->SetColor(chipBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(ico, 12.0f, 12.0f), br);
        br->SetColor(chipBorder);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(ico, 12.0f, 12.0f), br, 0.9f);
        // Clean music note glyph
        br->SetColor(muted);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 5.5f, cy + 7.5f), 3.6f, 2.8f), br);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 6.5f, cy + 5.5f), 3.6f, 2.8f), br);
        rt->DrawLine(D2D1::Point2F(cx - 2.3f, cy + 7.0f), D2D1::Point2F(cx - 2.3f, cy - 8.0f), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx + 9.7f, cy + 5.0f), D2D1::Point2F(cx + 9.7f, cy - 10.5f), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx - 2.3f, cy - 8.0f), D2D1::Point2F(cx + 9.7f, cy - 10.5f), br, 2.2f);

        br->SetColor(fg);
        fontMediaTitleCenter_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        rt->DrawTextW(L"当前未播放媒体", 7, fontMediaTitleCenter_.Get(),
                      D2D1::RectF(14.0f, cy + 28.0f, w - 14.0f, cy + 48.0f), br);
        fontMediaTitleCenter_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        if (card.size != WidgetSize::S) {
            br->SetColor(muted);
            const wchar_t* sub = L"打开音乐软件或网页视频后自动同步";
            rt->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), fontMediaArtistCenter_.Get(),
                          D2D1::RectF(16.0f, cy + 50.0f, w - 16.0f, cy + 68.0f), br);
        }
        return;
    }

    auto drawArtwork = [&](const D2D1_RECT_F& rc, float rad) {
        br->SetColor(Rgba(0, 0, 0, isDark_ ? 0.34f : 0.16f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.left, rc.top + 3.0f, rc.right, rc.bottom + 4.0f), rad, rad), br);
        ComPtr<ID2D1RoundedRectangleGeometry> artGeo;
        if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rc, rad, rad), &artGeo)) && artGeo) {
            rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), artGeo.Get()), nullptr);
            if (cachedArtworkBmp_ && cachedArtworkHash_ == media.artworkHash && cachedArtworkRt_ == rt) {
                rt->DrawBitmap(cachedArtworkBmp_.Get(), rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                DrawRoundedGradient(
                    rt, rc, 0.0f,
                    Rgba(media.accentR, media.accentG, media.accentB, 1.0f),
                    Rgba((std::max)(0, media.accentR - 45), (std::max)(0, media.accentG - 35), (std::min)(255, media.accentB + 45), 1.0f),
                    true);
                const float mx = (rc.left + rc.right) * 0.5f;
                const float my = (rc.top + rc.bottom) * 0.5f;
                const float s = (rc.right - rc.left) / 72.0f;
                br->SetColor(Rgba(255, 255, 255, 0.88f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx - 6.0f * s, my + 8.0f * s), 4.2f * s, 3.3f * s), br);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx + 7.5f * s, my + 5.8f * s), 4.2f * s, 3.3f * s), br);
                rt->DrawLine(D2D1::Point2F(mx - 2.3f * s, my + 7.5f * s), D2D1::Point2F(mx - 2.3f * s, my - 9.0f * s), br, 2.0f * s);
                rt->DrawLine(D2D1::Point2F(mx + 11.2f * s, my + 5.2f * s), D2D1::Point2F(mx + 11.2f * s, my - 11.5f * s), br, 2.0f * s);
                rt->DrawLine(D2D1::Point2F(mx - 2.3f * s, my - 9.0f * s), D2D1::Point2F(mx + 11.2f * s, my - 11.5f * s), br, 2.6f * s);
            }
            rt->PopLayer();
        }
        br->SetColor(Rgba(255, 255, 255, isDark_ ? 0.22f : 0.45f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), br, 0.85f);
    };

    auto drawTransport = [&](float cx, float cy, float priR, bool compact) {
        const ULONGLONG nowFb = GetTickCount64();
        const float gap = compact ? 30.0f : 38.0f;
        const float prevX = cx - gap, nextX = cx + gap;
        const bool prevHov = (mediaHoverId_ == "media-prev");
        const bool prevPrs = (mediaPressId_ == "media-prev" && nowFb < mediaFlashUntil_);
        const bool togHov = (mediaHoverId_ == "media-toggle");
        const bool togPrs = (mediaPressId_ == "media-toggle" && nowFb < mediaFlashUntil_);
        const bool nextHov = (mediaHoverId_ == "media-next");
        const bool nextPrs = (mediaPressId_ == "media-next" && nowFb < mediaFlashUntil_);
        const D2D1_COLOR_F hoverBg = isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.085f);

        // Prev hover/press feedback pill
        if (prevPrs) {
            br->SetColor(Rgba(0, 122, 255, 0.24f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(prevX, cy), 13.5f, 13.5f), br);
        } else if (prevHov) {
            br->SetColor(hoverBg);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(prevX, cy), 13.5f, 13.5f), br);
        }
        const float pSc = prevPrs ? 0.88f : 1.0f;
        br->SetColor(prevPrs ? appleBlue : fg);
        rt->FillRectangle(D2D1::RectF(prevX - 6.0f * pSc, cy - 5.5f * pSc, prevX - 4.0f * pSc, cy + 5.5f * pSc), br);
        ComPtr<ID2D1PathGeometry> pGeo;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&pGeo)) && pGeo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(pGeo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(prevX - 3.5f * pSc, cy), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(prevX + 5.5f * pSc, cy - 5.5f * pSc));
                sink->AddLine(D2D1::Point2F(prevX + 5.5f * pSc, cy + 5.5f * pSc));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(pGeo.Get(), br);
            }
        }
        // Primary circle Play/Pause with hover halo & press inset
        if (togHov && !togPrs) {
            br->SetColor(Rgba(0, 122, 255, 0.22f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), priR + 3.2f, priR + 3.2f), br);
        }
        const float effPriR = togPrs ? (priR - 1.4f) : priR;
        br->SetColor(togPrs ? Rgba(0, 94, 196, 1.0f) : appleBlue);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), effPriR, effPriR), br);
        br->SetColor(D2D1::ColorF(1, 1, 1, 1));
        if (media.isPlaying) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.8f, cy - 5.8f, cx - 1.5f, cy + 5.8f), 1.0f, 1.0f), br);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.5f, cy - 5.8f, cx + 4.8f, cy + 5.8f), 1.0f, 1.0f), br);
        } else {
            ComPtr<ID2D1PathGeometry> playGeo;
            if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&playGeo)) && playGeo) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(playGeo->Open(&sink)) && sink) {
                    sink->BeginFigure(D2D1::Point2F(cx - 3.8f, cy - 6.2f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(cx + 6.2f, cy));
                    sink->AddLine(D2D1::Point2F(cx - 3.8f, cy + 6.2f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    rt->FillGeometry(playGeo.Get(), br);
                }
            }
        }
        // Next hover/press feedback pill
        if (nextPrs) {
            br->SetColor(Rgba(0, 122, 255, 0.24f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nextX, cy), 13.5f, 13.5f), br);
        } else if (nextHov) {
            br->SetColor(hoverBg);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nextX, cy), 13.5f, 13.5f), br);
        }
        const float nSc = nextPrs ? 0.88f : 1.0f;
        br->SetColor(nextPrs ? appleBlue : fg);
        rt->FillRectangle(D2D1::RectF(nextX + 4.0f * nSc, cy - 5.5f * nSc, nextX + 6.0f * nSc, cy + 5.5f * nSc), br);
        ComPtr<ID2D1PathGeometry> nGeo;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&nGeo)) && nGeo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(nGeo->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(nextX + 3.5f * nSc, cy), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(nextX - 5.5f * nSc, cy - 5.5f * nSc));
                sink->AddLine(D2D1::Point2F(nextX - 5.5f * nSc, cy + 5.5f * nSc));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(nGeo.Get(), br);
            }
        }
        card.hits.push_back({"media-prev", D2D1::RectF(prevX - 13.5f, cy - 14.0f, prevX + 13.5f, cy + 14.0f), 0});
        card.hits.push_back({"media-toggle", D2D1::RectF(cx - priR - 3.0f, cy - priR - 3.0f, cx + priR + 3.0f, cy + priR + 3.0f), 0});
        card.hits.push_back({"media-next", D2D1::RectF(nextX - 13.5f, cy - 14.0f, nextX + 13.5f, cy + 14.0f), 0});
    };

    auto drawAppVolume = [&](float x0, float yCenter, float barW) {
        const ULONGLONG nowFb = GetTickCount64();
        const bool muteHov = (mediaHoverId_ == "media-mute");
        const bool mutePrs = (mediaPressId_ == "media-mute" && nowFb < mediaFlashUntil_);
        const bool volActive = (card.scrubMode == 2 || mediaHoverId_ == "media-vol");
        const bool showHud = volActive || (nowFb < volHudUntil_);
        const float iconX = x0 + 6.0f;

        if (mutePrs) {
            br->SetColor(Rgba(0, 122, 255, 0.22f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconX + 1.0f, yCenter), 10.5f, 10.5f), br);
        } else if (muteHov) {
            br->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(15, 23, 42, 0.085f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconX + 1.0f, yCenter), 10.5f, 10.5f), br);
        }
        br->SetColor(media.appMuted ? Rgba(239, 68, 68, 0.96f) : (mutePrs ? appleBlue : muted));
        rt->FillRectangle(D2D1::RectF(iconX - 4.8f, yCenter - 2.3f, iconX - 1.8f, yCenter + 2.3f), br);
        ComPtr<ID2D1PathGeometry> sp;
        if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&sp)) && sp) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(sp->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(iconX - 2.0f, yCenter - 2.2f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(iconX + 1.8f, yCenter - 5.0f));
                sink->AddLine(D2D1::Point2F(iconX + 1.8f, yCenter + 5.0f));
                sink->AddLine(D2D1::Point2F(iconX - 2.0f, yCenter + 2.2f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(sp.Get(), br);
            }
        }
        if (media.appMuted) {
            rt->DrawLine(D2D1::Point2F(iconX + 3.2f, yCenter - 3.0f), D2D1::Point2F(iconX + 7.2f, yCenter + 3.0f), br, 1.3f);
            rt->DrawLine(D2D1::Point2F(iconX + 7.2f, yCenter - 3.0f), D2D1::Point2F(iconX + 3.2f, yCenter + 3.0f), br, 1.3f);
        } else {
            rt->DrawLine(D2D1::Point2F(iconX + 4.0f, yCenter - 2.4f), D2D1::Point2F(iconX + 4.0f, yCenter + 2.4f), br, 1.2f);
        }
        card.hits.push_back({"media-mute", D2D1::RectF(x0 - 3.0f, yCenter - 11.0f, x0 + 16.0f, yCenter + 11.0f), 0});

        const float bx = x0 + 18.0f;
        const float effVol = media.appMuted ? 0.0f : std::clamp(media.appVolume, 0.0f, 1.0f);
        const float knobX = bx + barW * effVol;
        const D2D1_RECT_F trRc = D2D1::RectF(bx, yCenter - 2.0f, bx + barW, yCenter + 2.0f);
        br->SetColor(trackBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(trRc, 2.0f, 2.0f), br);
        if (effVol > 0.01f) {
            br->SetColor(volActive ? appleBlue : (isDark_ ? Rgba(147, 197, 253, 0.92f) : Rgba(100, 116, 139, 0.78f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, yCenter - 2.0f, knobX, yCenter + 2.0f), 2.0f, 2.0f), br);
        }
        // Always show crisp thumb knob; enlarge with halo on hover/drag
        if (volActive) {
            br->SetColor(Rgba(0, 122, 255, 0.22f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, yCenter), 8.2f, 8.2f), br);
        }
        const float kr = volActive ? 5.2f : 3.8f;
        br->SetColor(D2D1::ColorF(1, 1, 1, 1));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, yCenter), kr, kr), br);
        br->SetColor(volActive ? appleBlue : (isDark_ ? Rgba(148, 163, 184, 0.9f) : Rgba(100, 116, 139, 0.85f)));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, yCenter), kr, kr), br, volActive ? 1.6f : 1.1f);

        if (showHud) {
            wchar_t vBuf[16]{};
            if (media.appMuted) wcscpy_s(vBuf, L"静音");
            else swprintf_s(vBuf, L"%d%%", static_cast<int>(std::lround(effVol * 100.0f)));
            const float hudW = 36.0f, hudH = 16.0f;
            const float hudCx = std::clamp(knobX, bx + hudW * 0.5f - 6.0f, bx + barW - hudW * 0.5f + 6.0f);
            const D2D1_RECT_F hudRc = D2D1::RectF(hudCx - hudW * 0.5f, yCenter - 23.0f, hudCx + hudW * 0.5f, yCenter - 23.0f + hudH);
            br->SetColor(isDark_ ? Rgba(30, 41, 59, 0.95f) : Rgba(15, 23, 42, 0.86f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(hudRc, 8.0f, 8.0f), br);
            br->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
            rt->DrawTextW(vBuf, static_cast<UINT32>(wcslen(vBuf)), fontTinyCenter_.Get(), hudRc, br);
        }
        card.hits.push_back({"media-vol", D2D1::RectF(bx - 3.0f, yCenter - 11.0f, bx + barW + 3.0f, yCenter + 11.0f), 0});
    };

    const std::wstring titleText = media.title.empty() ? L"正在播放" : media.title;
    const std::wstring artistText = media.artist.empty() ? media.sourceDisplayName : media.artist;
    const double ratio = (media.durationSec > 0.5) ? std::clamp(media.positionSec / media.durationSec, 0.0, 1.0) : 0.0;

    auto drawProgressBar = [&](float x0, float x1, float yCenter) {
        if (media.durationSec <= 0.5) return;
        const float effW = (std::max)(1.0f, x1 - x0);
        const float fillX = x0 + effW * static_cast<float>(ratio);
        const float halfH = media.canSeek ? 2.0f : 1.5f;
        const D2D1_RECT_F pBar = D2D1::RectF(x0, yCenter - halfH, x1, yCenter + halfH);
        br->SetColor(trackBg);
        rt->FillRoundedRectangle(D2D1::RoundedRect(pBar, halfH, halfH), br);
        br->SetColor(appleBlue);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, yCenter - halfH, fillX, yCenter + halfH), halfH, halfH), br);
        if (media.canSeek) {
            const bool seekActive = (card.scrubMode == 1 || mediaHoverId_ == "media-seek");
            const float kr = seekActive ? 6.2f : 5.0f;
            if (seekActive) {
                br->SetColor(Rgba(0, 122, 255, 0.22f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fillX, yCenter), 10.0f, 10.0f), br);
            }
            br->SetColor(D2D1::ColorF(1, 1, 1, 1));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fillX, yCenter), kr, kr), br);
            br->SetColor(appleBlue);
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fillX, yCenter), kr, kr), br, 1.8f);
            if (card.scrubMode == 1) {
                const std::wstring tip = FormatMediaTime(media.positionSec);
                const float tw = 42.0f, th = 17.0f;
                const float tx = std::clamp(fillX, x0 + tw * 0.5f, x1 - tw * 0.5f);
                const D2D1_RECT_F tipRc = D2D1::RectF(tx - tw * 0.5f, yCenter - 25.0f, tx + tw * 0.5f, yCenter - 25.0f + th);
                br->SetColor(isDark_ ? Rgba(30, 41, 59, 0.95f) : Rgba(15, 23, 42, 0.86f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(tipRc, 8.5f, 8.5f), br);
                br->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
                rt->DrawTextW(tip.c_str(), static_cast<UINT32>(tip.size()), fontTinyCenter_.Get(), tipRc, br);
            }
            card.hits.push_back({"media-seek", D2D1::RectF(x0 - 4.0f, yCenter - 10.0f, x1 + 4.0f, yCenter + 10.0f), 0});
        }
        const std::wstring tCur = FormatMediaTime(media.positionSec);
        const std::wstring tDur = FormatMediaTime(media.durationSec);
        br->SetColor(muted);
        rt->DrawTextW(tCur.c_str(), static_cast<UINT32>(tCur.size()), fontTiny_.Get(), D2D1::RectF(x0, yCenter + 6.0f, x0 + 60.0f, yCenter + 22.0f), br);
        if (!media.canSeek) {
            const wchar_t* roTxt = L"当前播放器仅支持显示进度";
            br->SetColor(isDark_ ? Rgba(148, 163, 184, 0.65f) : Rgba(100, 116, 139, 0.72f));
            rt->DrawTextW(roTxt, static_cast<UINT32>(wcslen(roTxt)), fontTinyCenter_.Get(),
                          D2D1::RectF(x0 + 54.0f, yCenter + 6.0f, x1 - 54.0f, yCenter + 22.0f), br);
            br->SetColor(muted);
        }
        rt->DrawTextW(tDur.c_str(), static_cast<UINT32>(tDur.size()), fontValRight_.Get(), D2D1::RectF(x1 - 60.0f, yCenter + 6.0f, x1, yCenter + 22.0f), br);
    };

    if (card.size == WidgetSize::S) {
        drawArtwork(D2D1::RectF(14.0f, 14.0f, 66.0f, 66.0f), 10.0f);
        card.hits.push_back({"media-jump", D2D1::RectF(14.0f, 14.0f, 66.0f, 66.0f), 0});
        const std::wstring srcShort = media.sourceDisplayName;
        br->SetColor(muted);
        rt->DrawTextW(srcShort.c_str(), static_cast<UINT32>(srcShort.size()), fontTiny_.Get(),
                      D2D1::RectF(74.0f, 30.0f, w - 12.0f, 48.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        card.hits.push_back({"media-source", D2D1::RectF(72.0f, 26.0f, w - 10.0f, 52.0f), 0});

        br->SetColor(mediaHoverId_ == "media-jump" ? appleBlue : fg);
        rt->DrawTextW(titleText.c_str(), static_cast<UINT32>(titleText.size()), fontMediaTitleCenter_.Get(),
                      D2D1::RectF(14.0f, 74.0f, w - 14.0f, 94.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        br->SetColor(muted);
        rt->DrawTextW(artistText.c_str(), static_cast<UINT32>(artistText.size()), fontSmall_.Get(),
                      D2D1::RectF(14.0f, 94.0f, w - 14.0f, 111.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        card.hits.push_back({"media-jump", D2D1::RectF(12.0f, 72.0f, w - 12.0f, 112.0f), 0});
        if (GetTickCount64() < volHudUntil_ && media.hasAppVolume) {
            wchar_t vb[16]{};
            if (media.appMuted) wcscpy_s(vb, L"静音");
            else swprintf_s(vb, L"%d%%", static_cast<int>(std::lround(std::clamp(media.appVolume, 0.0f, 1.0f) * 100.0f)));
            const D2D1_RECT_F vr = D2D1::RectF(w - 50.0f, 12.0f, w - 12.0f, 28.0f);
            br->SetColor(isDark_ ? Rgba(30, 41, 59, 0.92f) : Rgba(15, 23, 42, 0.84f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(vr, 8.0f, 8.0f), br);
            br->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
            rt->DrawTextW(vb, static_cast<UINT32>(wcslen(vb)), fontTinyCenter_.Get(), vr, br);
        }
        drawTransport(w * 0.5f, 136.0f, 15.0f, true);
        return;
    }

    // Header badge for M & L (clean — no confusing top-right 3-bar icon)
    std::wstring badgeTxt = media.sourceDisplayName;
    if (media.sessionCount >= 2) badgeTxt += L" · " + std::to_wstring(media.sessionCount) + L"源";
    const float badgeW = (std::min)(148.0f, (std::max)(74.0f, static_cast<float>(badgeTxt.size()) * 10.0f + 26.0f));
    const D2D1_RECT_F badgeRc = D2D1::RectF(14.0f, 12.0f, 14.0f + badgeW, 31.0f);
    br->SetColor(chipBg);
    rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 9.5f, 9.5f), br);
    br->SetColor(chipBorder);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(badgeRc, 9.5f, 9.5f), br, 0.8f);
    br->SetColor(media.isPlaying ? Rgba(16, 185, 129, 1.0f) : Rgba(148, 163, 184, 1.0f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(23.5f, 21.5f), 2.8f, 2.8f), br);
    br->SetColor(muted);
    rt->DrawTextW(badgeTxt.c_str(), static_cast<UINT32>(badgeTxt.size()), fontTiny_.Get(),
                  D2D1::RectF(30.5f, 12.0f, badgeRc.right - 6.0f, 31.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    card.hits.push_back({"media-source", badgeRc, 0});

    if (card.size == WidgetSize::L) {
        const float artSz = 152.0f;
        const float artL = (w - artSz) * 0.5f;
        const D2D1_RECT_F artRc = D2D1::RectF(artL, 42.0f, artL + artSz, 42.0f + artSz);
        drawArtwork(artRc, 16.0f);
        card.hits.push_back({"media-jump", artRc, 0});

        br->SetColor(mediaHoverId_ == "media-jump" ? appleBlue : fg);
        rt->DrawTextW(titleText.c_str(), static_cast<UINT32>(titleText.size()), fontMediaTitleL_.Get(),
                      D2D1::RectF(18.0f, 202.0f, w - 18.0f, 224.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        br->SetColor(muted);
        rt->DrawTextW(artistText.c_str(), static_cast<UINT32>(artistText.size()), fontMediaArtistCenter_.Get(),
                      D2D1::RectF(20.0f, 224.0f, w - 20.0f, 242.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        card.hits.push_back({"media-jump", D2D1::RectF(18.0f, 200.0f, w - 18.0f, 244.0f), 0});

        drawProgressBar(22.0f, w - 22.0f, 256.0f);
        drawTransport(w * 0.5f, 294.0f, 17.5f, false);
        if (media.hasAppVolume) {
            drawAppVolume(w * 0.5f - 62.0f, 328.0f, 106.0f);
        }
        return;
    }

    // M size (350 x 168 DIP)
    const D2D1_RECT_F artRc = D2D1::RectF(14.0f, 39.0f, 88.0f, 113.0f);
    drawArtwork(artRc, 12.0f);
    card.hits.push_back({"media-jump", artRc, 0});

    br->SetColor(mediaHoverId_ == "media-jump" ? appleBlue : fg);
    rt->DrawTextW(titleText.c_str(), static_cast<UINT32>(titleText.size()), fontMediaTitle_.Get(),
                  D2D1::RectF(101.0f, 39.0f, w - 14.0f, 61.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    br->SetColor(muted);
    rt->DrawTextW(artistText.c_str(), static_cast<UINT32>(artistText.size()), fontSmall_.Get(),
                  D2D1::RectF(101.0f, 61.0f, w - 14.0f, 77.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    card.hits.push_back({"media-jump", D2D1::RectF(100.0f, 38.0f, w - 14.0f, 78.0f), 0});

    drawTransport(146.0f, 97.0f, 15.5f, true);
    if (media.hasAppVolume) {
        drawAppVolume(236.0f, 97.0f, 78.0f);
    }
    drawProgressBar(14.0f, w - 14.0f, 130.0f);
}

void DesktopWidgetsManager::RenderCard(WidgetCard& card, bool updateWindow) {
    if (!card.surface.RenderTarget()) return;
    EnsureFonts();
    if (!card.brush) {
        card.surface.RenderTarget()->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &card.brush);
    }
    if (card.kind == WidgetKind::Media) {
        EnsureMediaArtworkBitmap(card, mediaSnap_);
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
        case WidgetKind::Note:    DrawNoteContent(rt, card.brush.Get(), card, w, h); break;
        case WidgetKind::Media:   DrawMediaContent(rt, card.brush.Get(), card, w, h, mediaSnap_); break;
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

    noteText_ = L"今日待办：\n• 核对 Dock 分组抽屉秒切手感\n• 验收便签与媒体控制卡片样式\n• 晚间整理项目发布包";
    noteTheme_ = "amber";
    noteUpdatedStr_ = L"刚刚更新";

    mediaVisPhase_ = 1.4f;
    mediaVisEnergy_ = 0.72f;
    for (int i = 0; i < 20; ++i) {
        const float fi = static_cast<float>(i);
        const float norm = std::sin(mediaVisPhase_ * 1.15f + fi * 0.58f) * 0.42f +
                           std::sin(mediaVisPhase_ * 2.05f - fi * 0.37f) * 0.32f + 0.26f;
        const float bell = 0.45f + 0.55f * std::sin((fi + 0.5f) / 20.0f * kPi);
        mediaVisBars_[i] = std::clamp((0.18f + std::abs(norm) * 0.85f) * 0.78f * bell, 0.10f, 1.0f);
    }

    MediaSnapshot sampleMedia;
    sampleMedia.hasSession = true;
    sampleMedia.isPlaying = true;
    sampleMedia.sessionCount = 2;
    sampleMedia.title = L"夏夜海风与钢琴";
    sampleMedia.artist = L"久石让 · 精选辑";
    sampleMedia.sourceDisplayName = L"QQ音乐";
    sampleMedia.positionSec = 104.0;
    sampleMedia.durationSec = 248.0;
    sampleMedia.canSeek = true;
    sampleMedia.hasAppVolume = true;
    sampleMedia.appVolume = 0.72f;
    sampleMedia.accentR = 14;
    sampleMedia.accentG = 165;
    sampleMedia.accentB = 233;

    MediaSnapshot idleMedia;
    idleMedia.hasSession = false;

    auto drawAt = [&](float x, float y, float w, float h, WidgetKind k, WidgetSize sz, const MediaSnapshot* ms = nullptr) {
        WidgetCard tmp;
        tmp.kind = k;
        tmp.size = sz;
        rt->SetTransform(D2D1::Matrix3x2F::Translation(x, y));
        DrawCardChrome(rt, br.Get(), D2D1::RectF(0, 0, w, h), isDark);
        if (k == WidgetKind::Clock) DrawClockContent(rt, br.Get(), tmp, w, h, true);
        else if (k == WidgetKind::Weather) DrawWeatherContent(rt, br.Get(), tmp, w, h, wx);
        else if (k == WidgetKind::Monitor) DrawMonitorContent(rt, br.Get(), tmp, w, h, mon);
        else if (k == WidgetKind::Todo) DrawTodoContent(rt, br.Get(), tmp, w, h);
        else if (k == WidgetKind::Note) DrawNoteContent(rt, br.Get(), tmp, w, h);
        else if (k == WidgetKind::Media) DrawMediaContent(rt, br.Get(), tmp, w, h, ms ? *ms : sampleMedia);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    };

    // Showcase the 2 new locked v2 cards across L / M / S + idle state
    drawAt(28.0f, 34.0f, 350.0f, 350.0f, WidgetKind::Media, WidgetSize::L, &sampleMedia);
    drawAt(396.0f, 34.0f, 350.0f, 168.0f, WidgetKind::Note, WidgetSize::M);
    drawAt(396.0f, 216.0f, 350.0f, 168.0f, WidgetKind::Media, WidgetSize::M, &sampleMedia);
    drawAt(762.0f, 34.0f, 168.0f, 168.0f, WidgetKind::Note, WidgetSize::S);
    drawAt(762.0f, 216.0f, 168.0f, 168.0f, WidgetKind::Media, WidgetSize::S, &idleMedia);

    surf.EndDrawAndPresent(false);
    const bool ok = SUCCEEDED(surf.SavePng(pngPath));
    surf.Destroy();
    ReleaseFonts();
    return ok;
}

} // namespace dg
