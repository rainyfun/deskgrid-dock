#include "ui/folder_stack_popup.h"

#include <ole2.h>
#include <shellapi.h>
#include <ShlObj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <unordered_set>

#include "sys/desktop_organizer.h"
#include "sys/icon_loader.h"

using Microsoft::WRL::ComPtr;

namespace dg {

namespace {

inline D2D1_COLOR_F Rgba(int r, int g, int b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline D2D1_COLOR_F AccentBlue(float a = 1.0f) {
    // Classic normal macOS system blue (#007AFF)
    return Rgba(0, 122, 255, a);
}

inline bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

std::wstring ResolveDirFromPath(const std::wstring& rawPath) {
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
        if (radius > 0.0f) rt->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), gb.Get());
        else rt->FillRectangle(rc, gb.Get());
    }
}

std::wstring StripShortcutSuffix(std::wstring s) {
    const wchar_t* suf = L" - 快捷方式";
    const size_t n = wcslen(suf);
    size_t pos = s.find(suf);
    while (pos != std::wstring::npos) {
        s.erase(pos, n);
        pos = s.find(suf, pos);
    }
    return s;
}

class FolderHubDropTarget final : public IDropTarget {
public:
    explicit FolderHubDropTarget(FolderStackPopup* popup) : popup_(popup) {}

    void Detach() { popup_ = nullptr; }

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
        return static_cast<ULONG>(++refCount_);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const long c = --refCount_;
        if (c == 0) delete this;
        return static_cast<ULONG>(c);
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;
        cachedEffect_ = DROPEFFECT_NONE;
        if (!popup_ || popup_->IsInSelfOleDrag() || !pDataObj) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        FORMATETC fmt{};
        fmt.cfFormat = CF_HDROP;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;
        STGMEDIUM stg{};
        if (SUCCEEDED(pDataObj->GetData(&fmt, &stg))) {
            HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            if (hDrop) {
                const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                if (count > 0) {
                    const UINT len = DragQueryFileW(hDrop, 0, nullptr, 0);
                    std::wstring first(len, L'\0');
                    DragQueryFileW(hDrop, 0, first.data(), len + 1);
                    cachedEffect_ = DesktopOrganizer::IsPathOnDesktop(first)
                        ? DROPEFFECT_MOVE
                        : DROPEFFECT_COPY;
                }
                GlobalUnlock(stg.hGlobal);
            }
            ReleaseStgMedium(&stg);
        }
        *pdwEffect = cachedEffect_;
        popup_->UpdateDropHover(cachedEffect_ != DROPEFFECT_NONE, POINT{pt.x, pt.y});
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;
        if (!popup_ || popup_->IsInSelfOleDrag()) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        DWORD eff = cachedEffect_;
        if (eff != DROPEFFECT_NONE) {
            if ((grfKeyState & MK_CONTROL) != 0) eff = DROPEFFECT_COPY;
            else if ((grfKeyState & MK_SHIFT) != 0) eff = DROPEFFECT_MOVE;
        }
        *pdwEffect = eff;
        popup_->UpdateDropHover(eff != DROPEFFECT_NONE, POINT{pt.x, pt.y});
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        cachedEffect_ = DROPEFFECT_NONE;
        if (popup_) popup_->UpdateDropHover(false, POINT{});
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;
        *pdwEffect = DROPEFFECT_NONE;
        if (!popup_ || popup_->IsInSelfOleDrag() || !pDataObj) return S_OK;
        const bool shiftDown = (grfKeyState & MK_SHIFT) != 0;
        const bool ctrlDown = (grfKeyState & MK_CONTROL) != 0;
        popup_->UpdateDropHover(false, POINT{});

        FORMATETC fmt{};
        fmt.cfFormat = CF_HDROP;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;
        STGMEDIUM stg{};
        if (SUCCEEDED(pDataObj->GetData(&fmt, &stg))) {
            HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            if (hDrop) {
                const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                std::vector<std::wstring> paths;
                paths.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring buf(len, L'\0');
                    DragQueryFileW(hDrop, i, buf.data(), len + 1);
                    paths.push_back(std::move(buf));
                }
                GlobalUnlock(stg.hGlobal);
                if (!paths.empty()) {
                    *pdwEffect = ctrlDown ? DROPEFFECT_COPY : (shiftDown ? DROPEFFECT_MOVE : (cachedEffect_ != DROPEFFECT_NONE ? cachedEffect_ : DROPEFFECT_COPY));
                    popup_->HandleDroppedFiles(paths, POINT{pt.x, pt.y}, shiftDown, ctrlDown);
                }
            }
            ReleaseStgMedium(&stg);
        }
        cachedEffect_ = DROPEFFECT_NONE;
        return S_OK;
    }

private:
    std::atomic<long> refCount_{1};
    FolderStackPopup* popup_ = nullptr;
    DWORD cachedEffect_ = DROPEFFECT_NONE;
};

struct FolderMenuEntry {
    UINT id = 0;
    std::wstring label;
    bool isSeparator = false;
    bool isDanger = false;
};

struct FolderGlassMenuState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    std::vector<FolderMenuEntry> items;
    std::vector<D2D1_RECT_F> itemRects;
    int hoveredIdx = -1;
    UINT selectedId = 0;
    bool done = false;
    ULONGLONG openedAt = 0;
    bool wasOutsideDown = false;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> font;

    static constexpr float kPad = 14.0f;
    static constexpr float kMenuW = 196.0f;
    static constexpr float kRowH = 30.0f;
    static constexpr float kSepH = 9.0f;
    static constexpr float kPadV = 6.0f;
    static constexpr UINT_PTR kTimerOutside = 821;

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

LRESULT CALLBACK FolderGlassMenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FolderGlassMenuState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<FolderGlassMenuState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<FolderGlassMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_TIMER:
            if (wParam == FolderGlassMenuState::kTimerOutside) {
                const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                                  (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                if (down && !st->wasOutsideDown && (GetTickCount64() - st->openedAt > 120)) {
                    POINT cur{};
                    GetCursorPos(&cur);
                    RECT rc{};
                    GetWindowRect(hwnd, &rc);
                    if (!PtInRect(&rc, cur)) {
                        st->done = true;
                        return 0;
                    }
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
            if (hov != st->hoveredIdx) {
                st->hoveredIdx = hov;
                st->Render();
            }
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

UINT RunFolderGlassMenu(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    POINT screenPt,
    std::vector<FolderMenuEntry> items) {
    FolderGlassMenuState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.items = std::move(items);
    st.openedAt = GetTickCount64();

    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    const int pxW = static_cast<int>(std::ceil((FolderGlassMenuState::kMenuW + FolderGlassMenuState::kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((st.ContentHeight() + FolderGlassMenuState::kPad * 2.0f) * scale));

    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    int x = screenPt.x - static_cast<int>(std::round(FolderGlassMenuState::kPad * scale));
    int y = screenPt.y - static_cast<int>(std::round(FolderGlassMenuState::kPad * scale));
    if (x + pxW > mi.rcWork.right) x = mi.rcWork.right - pxW;
    if (y + pxH > mi.rcWork.bottom) y = screenPt.y - pxH + static_cast<int>(std::round(FolderGlassMenuState::kPad * scale));
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;

    if (FAILED(st.surface.Create(
            ctx, hInstance,
            L"DeskGridNativeV2_FolderGlassMenu",
            L"FolderGlassMenu",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &FolderGlassMenuWndProc,
            &st))) {
        return 0;
    }
    st.surface.SetDpi(dpi > 0.0f ? dpi : 96.0f);
    st.Render();
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetTimer(st.surface.Handle(), FolderGlassMenuState::kTimerOutside, 20, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(st.surface.Handle(), FolderGlassMenuState::kTimerOutside);
    const UINT sel = st.selectedId;
    st.brush.Reset();
    st.font.Reset();
    st.surface.Destroy();
    return sel;
}

struct FolderRenameModalState {
    D2DContext* ctx = nullptr;
    LayeredSurface surface;
    bool isDark = false;
    std::wstring text;
    std::wstring errorMsg;
    std::function<std::wstring(const std::wstring&)> validate;
    bool caretVisible = true;
    bool accepted = false;
    bool done = false;
    int hoverBtn = 0; // 1 = OK, 2 = Cancel
    D2D1_RECT_F inputRc{};
    D2D1_RECT_F okRc{};
    D2D1_RECT_F cancelRc{};
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontInput;
    ComPtr<IDWriteTextFormat> fontErr;
    ComPtr<IDWriteTextFormat> fontBtn;

    static constexpr float kPad = 16.0f;
    static constexpr float kW = 340.0f;
    static constexpr float kH = 162.0f;
    static constexpr UINT_PTR kTimerCaret = 831;

    void TryConfirm() {
        if (validate) {
            const std::wstring err = validate(text);
            if (!err.empty()) {
                errorMsg = err;
                caretVisible = true;
                Render();
                return;
            }
        }
        accepted = true;
        done = true;
    }

    void Render() {
        ID2D1DCRenderTarget* rt = surface.RenderTarget();
        if (!rt || !ctx) return;
        if (!brush) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        if (ctx->DWriteFactory()) {
            auto mk = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ha) {
                if (out) return;
                ctx->DWriteFactory()->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out);
                if (out) {
                    out->SetTextAlignment(ha);
                    out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                }
            };
            mk(fontTitle, 13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
            mk(fontInput, 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
            mk(fontErr, 11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
            mk(fontBtn, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        rt = surface.BeginDraw();
        if (!rt) return;
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const D2D1_RECT_F card = D2D1::RectF(kPad, kPad - 2.0f, kPad + kW, kPad - 2.0f + kH);
        const float r = 16.0f;
        struct Sh { float ex; float ey; float oy; float a; };
        const Sh shs[] = {
            {9.0f, 8.0f, 6.0f, isDark ? 0.045f : 0.020f},
            {5.8f, 5.2f, 3.8f, isDark ? 0.055f : 0.024f},
            {3.0f, 2.8f, 2.0f, isDark ? 0.065f : 0.028f},
        };
        for (const auto& s : shs) {
            brush->SetColor(D2D1::ColorF(0.01f, 0.03f, 0.08f, s.a));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left - s.ex, card.top + s.oy - s.ey * 0.35f, card.right + s.ex, card.bottom + s.oy + s.ey * 0.65f), r + s.ex * 0.35f, r + s.ey * 0.35f), brush.Get());
        }
        brush->SetColor(isDark ? Rgba(28, 34, 48, 0.96f) : Rgba(252, 253, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get());

        const D2D1_COLOR_F fg = isDark ? Rgba(248, 250, 252, 0.96f) : Rgba(15, 23, 42, 0.96f);
        const D2D1_COLOR_F muted = isDark ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
        const D2D1_COLOR_F errCol = isDark ? Rgba(251, 113, 133, 0.98f) : Rgba(239, 68, 68, 0.98f);

        brush->SetColor(fg);
        rt->DrawTextW(L"重命名", 3, fontTitle.Get(), D2D1::RectF(card.left + 18.0f, card.top + 14.0f, card.right - 18.0f, card.top + 38.0f), brush.Get());

        inputRc = D2D1::RectF(card.left + 18.0f, card.top + 46.0f, card.right - 18.0f, card.top + 80.0f);
        brush->SetColor(isDark ? Rgba(15, 23, 42, 0.62f) : Rgba(255, 255, 255, 0.96f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(inputRc, 9.0f, 9.0f), brush.Get());
        brush->SetColor(!errorMsg.empty() ? errCol : AccentBlue(0.75f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inputRc, 9.0f, 9.0f), brush.Get(), 1.3f);

        const D2D1_RECT_F txtRc = D2D1::RectF(inputRc.left + 10.0f, inputRc.top, inputRc.right - 10.0f, inputRc.bottom);
        rt->PushAxisAlignedClip(txtRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        brush->SetColor(fg);
        rt->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fontInput.Get(), txtRc, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        if (caretVisible && ctx->DWriteFactory() && fontInput) {
            float textW = 0.0f;
            if (!text.empty()) {
                ComPtr<IDWriteTextLayout> lay;
                if (SUCCEEDED(ctx->DWriteFactory()->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fontInput.Get(), 2000.0f, 28.0f, &lay)) && lay) {
                    DWRITE_TEXT_METRICS tm{};
                    lay->GetMetrics(&tm);
                    textW = tm.widthIncludingTrailingWhitespace;
                }
            }
            const float cx = (std::min)(txtRc.right - 2.0f, txtRc.left + textW + 1.0f);
            brush->SetColor(AccentBlue());
            rt->DrawLine(D2D1::Point2F(cx, inputRc.top + 8.0f), D2D1::Point2F(cx, inputRc.bottom - 8.0f), brush.Get(), 1.6f);
        }
        rt->PopAxisAlignedClip();

        if (!errorMsg.empty() && fontErr) {
            brush->SetColor(errCol);
            rt->DrawTextW(errorMsg.c_str(), static_cast<UINT32>(errorMsg.size()), fontErr.Get(),
                          D2D1::RectF(inputRc.left + 2.0f, inputRc.bottom + 4.0f, inputRc.right, inputRc.bottom + 24.0f),
                          brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        cancelRc = D2D1::RectF(card.right - 164.0f, card.bottom - 42.0f, card.right - 96.0f, card.bottom - 14.0f);
        okRc = D2D1::RectF(card.right - 88.0f, card.bottom - 42.0f, card.right - 18.0f, card.bottom - 14.0f);

        brush->SetColor(hoverBtn == 2 ? (isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.11f)) : (isDark ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cancelRc, 8.0f, 8.0f), brush.Get());
        brush->SetColor(muted);
        rt->DrawTextW(L"取消", 2, fontBtn.Get(), cancelRc, brush.Get());

        brush->SetColor(hoverBtn == 1 ? Rgba(0, 108, 232) : AccentBlue());
        rt->FillRoundedRectangle(D2D1::RoundedRect(okRc, 8.0f, 8.0f), brush.Get());
        brush->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        rt->DrawTextW(L"确定", 2, fontBtn.Get(), okRc, brush.Get());

        brush->SetColor(isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.92f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.8f, card.top + 0.8f, card.right - 0.8f, card.bottom - 0.8f), r - 0.8f, r - 0.8f), brush.Get(), 1.0f);
        brush->SetColor(isDark ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.10f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.Get(), 0.9f);
        surface.EndDrawAndPresent(true);
    }
};

LRESULT CALLBACK FolderRenameModalWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FolderRenameModalState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<FolderRenameModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<FolderRenameModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);
    const float scale = st->surface.Scale() > 0.0f ? st->surface.Scale() : 1.0f;
    switch (msg) {
        case WM_TIMER:
            if (wParam == FolderRenameModalState::kTimerCaret) {
                st->caretVisible = !st->caretVisible;
                st->Render();
            }
            return 0;
        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == L'\b') {
                if (!st->text.empty()) {
                    st->text.pop_back();
                    st->errorMsg.clear();
                    st->caretVisible = true;
                    st->Render();
                }
            } else if (ch == L'\r') {
                st->TryConfirm();
            } else if (ch == 27) {
                st->done = true;
            } else if (ch >= 32) {
                st->text.push_back(ch);
                st->errorMsg.clear();
                st->caretVisible = true;
                st->Render();
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) { st->done = true; return 0; }
            if (wParam == VK_RETURN) { st->TryConfirm(); return 0; }
            break;
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            int hb = 0;
            if (PtInRectF(st->okRc, dx, dy)) hb = 1;
            else if (PtInRectF(st->cancelRc, dx, dy)) hb = 2;
            if (hb != st->hoverBtn) { st->hoverBtn = hb; st->Render(); }
            return 0;
        }
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (PtInRectF(st->okRc, dx, dy)) { st->TryConfirm(); }
            else if (PtInRectF(st->cancelRc, dx, dy)) { st->done = true; }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowFolderRenameModal(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    const std::wstring& initialName,
    std::wstring& outName,
    std::function<std::wstring(const std::wstring&)> validate = nullptr) {
    FolderRenameModalState st;
    st.ctx = &ctx;
    st.isDark = isDark;
    st.text = initialName;
    st.validate = std::move(validate);

    const float scale = dpi > 0.0f ? dpi / 96.0f : 1.0f;
    const int pxW = static_cast<int>(std::ceil((FolderRenameModalState::kW + FolderRenameModalState::kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((FolderRenameModalState::kH + FolderRenameModalState::kPad * 2.0f) * scale));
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
            L"DeskGridNativeV2_FolderRenameModal",
            L"FolderRename",
            x, y, pxW, pxH,
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            &FolderRenameModalWndProc,
            &st))) {
        return false;
    }
    st.surface.SetDpi(dpi > 0.0f ? dpi : 96.0f);
    st.Render();
    st.surface.Show(SW_SHOW);
    SetForegroundWindow(st.surface.Handle());
    SetFocus(st.surface.Handle());
    SetTimer(st.surface.Handle(), FolderRenameModalState::kTimerCaret, 530, nullptr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(st.surface.Handle(), FolderRenameModalState::kTimerCaret);
    const bool ok = st.accepted;
    outName = st.text;
    st.brush.Reset();
    st.fontTitle.Reset();
    st.fontInput.Reset();
    st.fontErr.Reset();
    st.fontBtn.Reset();
    st.surface.Destroy();
    return ok;
}

std::wstring TrimAndValidateFileName(std::wstring s) {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    if (s.empty() || s == L"." || s == L"..") return {};
    for (wchar_t ch : s) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            return {};
        }
    }
    return s;
}

} // namespace

FolderStackPopup::FolderStackPopup(D2DContext& ctx)
    : ctx_(ctx) {}

FolderStackPopup::~FolderStackPopup() {
    Destroy();
}

LRESULT CALLBACK FolderStackPopup::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FolderStackPopup* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<FolderStackPopup*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<FolderStackPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

FolderStackPopup::FileKind FolderStackPopup::ClassifyPath(const std::wstring& name, bool isDir) {
    if (isDir) return FileKind::Folder;
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return FileKind::Generic;
    const std::wstring ext = ToLowerW(name.substr(dot));
    if (ext == L".pdf") return FileKind::Pdf;
    if (ext == L".doc" || ext == L".docx" || ext == L".rtf" || ext == L".odt") return FileKind::Doc;
    if (ext == L".xls" || ext == L".xlsx" || ext == L".csv" || ext == L".ods") return FileKind::Sheet;
    if (ext == L".ppt" || ext == L".pptx" || ext == L".key") return FileKind::Slide;
    if (ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".webp" ||
        ext == L".gif" || ext == L".bmp" || ext == L".svg" || ext == L".ico" || ext == L".heic") return FileKind::Image;
    if (ext == L".zip" || ext == L".rar" || ext == L".7z" || ext == L".tar" || ext == L".gz") return FileKind::Archive;
    if (ext == L".md" || ext == L".txt" || ext == L".json" || ext == L".xml" || ext == L".yaml" ||
        ext == L".yml" || ext == L".cpp" || ext == L".h" || ext == L".py" || ext == L".js" ||
        ext == L".ts" || ext == L".html" || ext == L".css" || ext == L".log") return FileKind::Code;
    if (ext == L".mp4" || ext == L".mkv" || ext == L".mov" || ext == L".avi" ||
        ext == L".mp3" || ext == L".wav" || ext == L".flac" || ext == L".m4a") return FileKind::Media;
    return FileKind::Generic;
}

std::wstring FolderStackPopup::ExtractExtBadge(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring fileName = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    const size_t dot = fileName.rfind(L'.');
    if (dot == std::wstring::npos || dot + 1 >= fileName.size()) {
        return L"FILE";
    }
    std::wstring badge;
    for (size_t i = dot + 1; i < fileName.size() && badge.size() < 4; ++i) {
        const wchar_t ch = fileName[i];
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) {
            badge.push_back(static_cast<wchar_t>(std::towupper(ch)));
        }
    }
    return badge.empty() ? L"FILE" : badge;
}

std::wstring FolderStackPopup::FormatFileSize(uint64_t bytes) {
    wchar_t buf[32]{};
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        swprintf_s(buf, L"%.0f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::wstring FolderStackPopup::FormatFileTimeShort(const FILETIME& ft) {
    FILETIME localFt{};
    SYSTEMTIME st{};
    SYSTEMTIME now{};
    if (!FileTimeToLocalFileTime(&ft, &localFt) || !FileTimeToSystemTime(&localFt, &st)) {
        return {};
    }
    GetLocalTime(&now);
    wchar_t buf[32]{};
    if (st.wYear == now.wYear && st.wMonth == now.wMonth && st.wDay == now.wDay) {
        swprintf_s(buf, L"今天 %02d:%02d", st.wHour, st.wMinute);
    } else if (st.wYear == now.wYear) {
        swprintf_s(buf, L"%02d-%02d", st.wMonth, st.wDay);
    } else {
        swprintf_s(buf, L"%04d-%02d", st.wYear, st.wMonth);
    }
    return buf;
}

void FolderStackPopup::LoadCurrentDirectory() {
    entries_.clear();
    scrollY_ = 0.0f;
    hubFolderCount_ = 0;
    hubFileCount_ = 0;
    if (navStack_.empty()) return;

    if (navStack_.back().isHubRoot) {
        std::unordered_set<std::wstring> seen;
        auto fillMeta = [](StackEntry& e, const std::wstring& pathForStat) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(pathForStat.c_str(), GetFileExInfoStandard, &fad)) {
                ULARGE_INTEGER uli{};
                uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
                uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
                e.mtimeFiletime = uli.QuadPart;
                e.timeLabel = FormatFileTimeShort(fad.ftLastWriteTime);
                if (!e.isDir) {
                    const uint64_t bytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    e.sizeLabel = FormatFileSize(bytes);
                }
            }
            if (e.isDir) e.sizeLabel = L"文件夹";
            else if (e.sizeLabel.empty()) e.sizeLabel = L"文件";
        };

        // 1. All archived folders & documents from DesktopOrganizer
        // Deduplicate strictly by actual archived path so copied folder shortcuts (e.g. Development (2).lnk) remain visible!
        std::unordered_set<std::wstring> seenPinnedDirs;
        for (const auto& org : DesktopOrganizer::Instance().Entries()) {
            if (org.category != OrganizeCategory::Folder && org.category != OrganizeCategory::Document) {
                continue;
            }
            const std::wstring effectivePath = IconLoader::ResolveExistingOrFallbackPath(org.archivedPath);
            const std::wstring resolvedDir = ResolveDirFromPath(effectivePath);
            const bool isDir = (org.category == OrganizeCategory::Folder) || !resolvedDir.empty();
            const std::wstring key = ToLowerW(effectivePath);
            if (!seen.insert(key).second) continue;
            if (!resolvedDir.empty()) {
                seenPinnedDirs.insert(ToLowerW(resolvedDir));
            }

            StackEntry e;
            e.name = StripShortcutSuffix(org.displayName);
            e.fullPath = effectivePath;
            e.openDirPath = resolvedDir;
            e.isDir = isDir;
            e.kind = ClassifyPath(isDir ? e.name : effectivePath, isDir);
            e.extBadge = isDir ? L"" : ExtractExtBadge(effectivePath);
            e.organizerEntryId = org.id;
            fillMeta(e, !resolvedDir.empty() ? resolvedDir : effectivePath);
            if (e.isDir) ++hubFolderCount_;
            else ++hubFileCount_;
            entries_.push_back(std::move(e));
        }

        // 2. All manually pinned folders/files from Dock config
        if (callbacks_.getPinnedItems) {
            for (const auto& pin : callbacks_.getPinnedItems()) {
                const std::wstring effectivePath = IconLoader::ResolveExistingOrFallbackPath(pin.path);
                const std::wstring resolvedDir = !pin.resolvedDir.empty() ? pin.resolvedDir : ResolveDirFromPath(effectivePath);
                const bool isDir = pin.isDir || !resolvedDir.empty();
                const std::wstring pathKey = ToLowerW(effectivePath);
                const std::wstring dirKey = ToLowerW(resolvedDir);
                if (!seen.insert(pathKey).second) continue;
                if (!dirKey.empty() && seenPinnedDirs.count(dirKey) > 0) continue;

                StackEntry e;
                e.name = StripShortcutSuffix(pin.name);
                e.fullPath = effectivePath;
                e.openDirPath = resolvedDir;
                e.isDir = isDir;
                e.kind = ClassifyPath(isDir ? e.name : effectivePath, isDir);
                e.extBadge = isDir ? L"" : ExtractExtBadge(effectivePath);
                e.pinnedItemId = pin.id;
                fillMeta(e, !resolvedDir.empty() ? resolvedDir : effectivePath);
                if (e.isDir) ++hubFolderCount_;
                else ++hubFileCount_;
                entries_.push_back(std::move(e));
            }
        }

        SortEntries();
        return;
    }

    std::wstring dir = navStack_.back().path;
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    const std::wstring pattern = (dir.back() == L'\\') ? (dir + L"*") : (dir + L"\\*");

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return;

    int count = 0;
    do {
        if (fd.cFileName[0] == L'.') {
            if (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')) continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0) continue;
        const std::wstring name(fd.cFileName);
        if (_wcsicmp(name.c_str(), L"desktop.ini") == 0) continue;

        const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        StackEntry e;
        e.name = name;
        e.fullPath = (dir.back() == L'\\') ? (dir + name) : (dir + L"\\" + name);
        e.openDirPath = isDir ? e.fullPath : L"";
        e.isDir = isDir;
        e.kind = ClassifyPath(name, isDir);
        e.extBadge = isDir ? L"" : ExtractExtBadge(name);
        ULARGE_INTEGER uli{};
        uli.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        uli.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        e.mtimeFiletime = uli.QuadPart;
        e.timeLabel = FormatFileTimeShort(fd.ftLastWriteTime);
        if (isDir) {
            e.sizeLabel = L"文件夹";
        } else {
            const uint64_t bytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            e.sizeLabel = FormatFileSize(bytes);
        }
        entries_.push_back(std::move(e));
        ++count;
    } while (FindNextFileW(hFind, &fd) && count < 120);
    FindClose(hFind);

    SortEntries();
}

void FolderStackPopup::SortEntries() {
    std::sort(entries_.begin(), entries_.end(), [&](const StackEntry& a, const StackEntry& b) {
        if (a.isDir != b.isDir) return a.isDir > b.isDir;
        if (sortMode_ == SortMode::Modified) {
            if (a.mtimeFiletime != b.mtimeFiletime) return a.mtimeFiletime > b.mtimeFiletime;
        }
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
}

void FolderStackPopup::ComputeWindowBounds(float* outContentH) {
    float contentH = 0.0f;
    if (entries_.empty()) {
        contentH = 124.0f;
    } else if (listView_) {
        contentH = static_cast<float>(entries_.size()) * 36.0f + 16.0f;
    } else {
        const int rows = (static_cast<int>(entries_.size()) + kColumns - 1) / kColumns;
        contentH = static_cast<float>(rows) * 86.0f + 18.0f;
    }
    const float bodyH = std::clamp(contentH, 118.0f, kMaxBodyH);
    maxScrollY_ = (std::max)(0.0f, contentH - bodyH);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);
    if (outContentH) *outContentH = bodyH;
}

void FolderStackPopup::PositionWindow(POINT anchorPx, float scale) {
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

void FolderStackPopup::ToggleOrShowHub(
    HINSTANCE hInstance,
    POINT anchorBottomCenterPx,
    bool isDark,
    FolderStackCallbacks callbacks) {
    if (visible_) {
        Hide();
        return;
    }

    hInstance_ = hInstance;
    isDark_ = isDark;
    previewMode_ = false;
    callbacks_ = std::move(callbacks);
    lastAnchorPx_ = anchorBottomCenterPx;
    navStack_.clear();
    navStack_.push_back({L"", L"文件夹", true});
    LoadCurrentDirectory();

    HMONITOR mon = MonitorFromPoint(anchorBottomCenterPx, MONITOR_DEFAULTTOPRIMARY);
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;

    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_FolderStack",
                L"DeskGrid 文件夹",
                anchorBottomCenterPx.x, anchorBottomCenterPx.y, 480, 340,
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                &FolderStackPopup::WndProc,
                this))) {
            return;
        }
        created_ = true;
        if (!previewMode_) {
            auto* dt = new FolderHubDropTarget(this);
            dropTarget_.Attach(dt);
            dropRegistered_ = SUCCEEDED(RegisterDragDrop(surface_.Handle(), dropTarget_.Get()));
        }
    }

    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
    PositionWindow(anchorBottomCenterPx, scale);
    Render(true);
    surface_.Show(SW_SHOW);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(surface_.Handle());
    SetFocus(surface_.Handle());
    visible_ = true;
}

void FolderStackPopup::RefreshIfVisible() {
    if (!created_ || !visible_ || previewMode_) return;
    LoadCurrentDirectory();
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    PositionWindow(lastAnchorPx_, scale);
    Render(true);
}

void FolderStackPopup::SetDropHover(bool hovering) {
    UpdateDropHover(hovering, POINT{});
}

void FolderStackPopup::UpdateDropHover(bool hovering, POINT screenPt) {
    const int hitFolder = hovering ? HitTestDropFolderIndex(screenPt) : -1;
    if (dropHover_ == hovering && dropTargetFolderIndex_ == hitFolder) return;
    dropHover_ = hovering;
    dropTargetFolderIndex_ = hitFolder;
    if (created_ && visible_) Render(true);
}

int FolderStackPopup::HitTestDropFolderIndex(POINT screenPt) const {
    if (!created_ || !surface_.Handle()) return -1;
    POINT pt = screenPt;
    ScreenToClient(surface_.Handle(), &pt);
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const float dx = static_cast<float>(pt.x) / scale;
    const float dy = static_cast<float>(pt.y) / scale;
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (it->id == "item" && PtInRectF(it->rect, dx, dy) &&
            it->index >= 0 && static_cast<size_t>(it->index) < entries_.size()) {
            const auto& e = entries_[static_cast<size_t>(it->index)];
            if (e.isDir && !e.openDirPath.empty()) {
                return it->index;
            }
        }
    }
    return -1;
}

bool FolderStackPopup::ExecuteFileOp(const PendingDropOp& op, bool replaceExisting, bool autoRename, std::wstring* outDstPath) {
    if (outDstPath) outDstPath->clear();
    std::error_code ec;
    const std::filesystem::path src(op.srcPath);
    const std::filesystem::path dstDir(op.targetDir);
    if (!std::filesystem::exists(src, ec) || !std::filesystem::is_directory(dstDir, ec)) {
        return false;
    }

    std::filesystem::path dst = dstDir / op.fileName;
    if (autoRename && std::filesystem::exists(dst, ec)) {
        const std::filesystem::path base(op.fileName);
        const std::wstring stem = op.isDir ? base.filename().wstring() : base.stem().wstring();
        const std::wstring ext = op.isDir ? L"" : base.extension().wstring();
        for (int n = 2; n < 500; ++n) {
            const auto cand = dstDir / (stem + L" (" + std::to_wstring(n) + L")" + ext);
            if (!std::filesystem::exists(cand, ec)) {
                dst = cand;
                break;
            }
        }
    }

    // Check if source and destination resolve to the exact same path
    if (ToLowerW(src.wstring()) == ToLowerW(dst.wstring())) {
        if (outDstPath) *outDstPath = dst.wstring();
        return true;
    }

    if (replaceExisting && std::filesystem::exists(dst, ec)) {
        std::filesystem::remove_all(dst, ec);
    }

    bool ok = false;
    if (op.isMove) {
        if (!op.isDir) {
            ok = (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING) != FALSE);
        } else {
            ok = (MoveFileW(src.c_str(), dst.c_str()) != FALSE);
            if (!ok) {
                std::filesystem::copy(src, dst, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
                if (!ec) {
                    std::filesystem::remove_all(src, ec);
                    ok = !ec;
                }
            }
        }
        if (ok && DesktopOrganizer::IsPathOnDesktop(op.srcPath)) {
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, DesktopOrganizer::UserDesktopDir().c_str(), nullptr);
        }
    } else {
        std::filesystem::copy(src, dst, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
        ok = !ec;
    }
    if (ok && outDstPath) *outDstPath = dst.wstring();
    return ok;
}

bool FolderStackPopup::HasUnconsumedPaste() const {
    if (!pendingPastePaths_.empty()) return true;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
    return GetClipboardSequenceNumber() != consumedClipboardSeq_;
}

void FolderStackPopup::PerformPasteFromClipboard() {
    std::vector<std::wstring> paths;
    if (!pendingPastePaths_.empty()) {
        paths = pendingPastePaths_;
    } else {
        ReadPathsFromClipboard(surface_.Handle(), paths);
    }
    // Consume immediately so right-clicking again won't keep showing "粘贴"
    pendingPastePaths_.clear();
    consumedClipboardSeq_ = GetClipboardSequenceNumber();
    if (paths.empty()) return;

    const bool isHub = navStack_.empty() || navStack_.back().isHubRoot;
    std::wstring targetDir = isHub
        ? (callbacks_.getStorageDir ? callbacks_.getStorageDir() : L"")
        : navStack_.back().path;
    if (targetDir.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(targetDir, ec);

    const std::wstring targetLower = ToLowerW(targetDir);
    for (const auto& srcPath : paths) {
        const std::filesystem::path src(srcPath);
        if (!std::filesystem::exists(src, ec)) continue;
        const std::wstring srcLower = ToLowerW(src.wstring());
        // Prevent pasting a real folder into itself or its own descendant
        if (std::filesystem::is_directory(src, ec)) {
            if (srcLower == targetLower) continue;
            if (targetLower.size() > srcLower.size() &&
                targetLower.compare(0, srcLower.size(), srcLower) == 0 &&
                (targetLower[srcLower.size()] == L'\\' || targetLower[srcLower.size()] == L'/')) {
                continue;
            }
        }
        const std::wstring fname = src.filename().wstring();
        const std::filesystem::path dst = std::filesystem::path(targetDir) / fname;
        PendingDropOp op{srcPath, targetDir, fname, /*isMove=*/false, std::filesystem::is_directory(src, ec)};
        if (ToLowerW(dst.wstring()) == ToLowerW(src.wstring())) {
            std::wstring createdDst;
            if (ExecuteFileOp(op, /*replaceExisting=*/false, /*autoRename=*/true, &createdDst) && isHub && !createdDst.empty()) {
                DesktopOrganizer::Instance().RegisterExistingArchivedPath(createdDst);
            }
        } else if (std::filesystem::exists(dst, ec)) {
            pendingConflicts_.push_back(std::move(op));
        } else {
            std::wstring createdDst;
            if (ExecuteFileOp(op, /*replaceExisting=*/false, /*autoRename=*/false, &createdDst) && isHub && !createdDst.empty()) {
                DesktopOrganizer::Instance().RegisterExistingArchivedPath(createdDst);
            }
        }
    }

    if (created_ && visible_) {
        LoadCurrentDirectory();
        const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
        PositionWindow(lastAnchorPx_, scale);
        Render(true);
        if (IsConflictActive()) {
            SetForegroundWindow(surface_.Handle());
            SetFocus(surface_.Handle());
        }
    }
}

void FolderStackPopup::ResolveCurrentConflict(int action) {
    if (pendingConflicts_.empty()) return;
    const PendingDropOp op = pendingConflicts_.front();
    pendingConflicts_.erase(pendingConflicts_.begin());
    if (action == 1) {
        ExecuteFileOp(op, /*replaceExisting=*/true, /*autoRename=*/false);
    } else if (action == 2) {
        ExecuteFileOp(op, /*replaceExisting=*/false, /*autoRename=*/true);
    }
    if (created_ && visible_) {
        LoadCurrentDirectory();
        const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
        PositionWindow(lastAnchorPx_, scale);
        Render(true);
    }
}

void FolderStackPopup::HandleDroppedFiles(const std::vector<std::wstring>& paths) {
    HandleDroppedFiles(paths, POINT{}, false, false);
}

void FolderStackPopup::HandleDroppedFiles(const std::vector<std::wstring>& paths, POINT screenPt, bool shiftDown, bool ctrlDown) {
    if (paths.empty()) return;
    dropJustFinishedMs_ = GetTickCount64();

    std::wstring targetDir;
    const int hitFolder = HitTestDropFolderIndex(screenPt);
    if (hitFolder >= 0 && static_cast<size_t>(hitFolder) < entries_.size() && !entries_[static_cast<size_t>(hitFolder)].openDirPath.empty()) {
        targetDir = entries_[static_cast<size_t>(hitFolder)].openDirPath;
    } else if (!navStack_.empty() && !navStack_.back().isHubRoot && !navStack_.back().path.empty()) {
        targetDir = navStack_.back().path;
    }

    if (targetDir.empty()) {
        if (callbacks_.onDropFiles) {
            callbacks_.onDropFiles(paths);
        }
    } else {
        std::error_code ec;
        const std::wstring targetLower = ToLowerW(targetDir);
        for (const auto& srcPath : paths) {
            const std::filesystem::path src(srcPath);
            if (!std::filesystem::exists(src, ec)) continue;
            const std::wstring srcLower = ToLowerW(src.wstring());
            // Prevent dropping a folder onto itself or into its own descendant
            if (srcLower == targetLower) continue;
            if (targetLower.size() > srcLower.size() &&
                targetLower.compare(0, srcLower.size(), srcLower) == 0 &&
                (targetLower[srcLower.size()] == L'\\' || targetLower[srcLower.size()] == L'/')) {
                continue;
            }
            const bool fromDesktop = DesktopOrganizer::IsPathOnDesktop(srcPath);
            const bool isMove = ctrlDown ? false : (shiftDown ? true : fromDesktop);
            const std::wstring fname = src.filename().wstring();
            const std::filesystem::path dst = std::filesystem::path(targetDir) / fname;
            PendingDropOp op{srcPath, targetDir, fname, isMove, std::filesystem::is_directory(src, ec)};
            if (std::filesystem::exists(dst, ec) && ToLowerW(dst.wstring()) != srcLower) {
                pendingConflicts_.push_back(std::move(op));
            } else {
                ExecuteFileOp(op, /*replaceExisting=*/false, /*autoRename=*/false);
            }
        }
    }

    if (created_ && visible_) {
        LoadCurrentDirectory();
        const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
        PositionWindow(lastAnchorPx_, scale);
        Render(true);
        if (IsConflictActive()) {
            SetForegroundWindow(surface_.Handle());
            SetFocus(surface_.Handle());
        }
    }
}

void FolderStackPopup::Hide() {
    if (!created_ || !visible_) return;
    KillTimer(surface_.Handle(), kTimerDeactivateCheck);
    waitingDeactivateCheck_ = false;
    if (GetCapture() == surface_.Handle()) ReleaseCapture();
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
    hoverId_.clear();
    hoverIndex_ = -1;
    pressItemIndex_ = -1;
    dropHover_ = false;
    dropTargetFolderIndex_ = -1;
    pendingConflicts_.clear();
    entries_.clear();
    ReleaseResources();
    surface_.ReleaseTransientBuffers();
}

void FolderStackPopup::Destroy() {
    visible_ = false;
    dropHover_ = false;
    dropTargetFolderIndex_ = -1;
    pressItemIndex_ = -1;
    waitingDeactivateCheck_ = false;
    pendingConflicts_.clear();
    if (created_ && surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerDeactivateCheck);
    }
    if (dropTarget_) {
        static_cast<FolderHubDropTarget*>(dropTarget_.Get())->Detach();
    }
    if (created_ && dropRegistered_ && surface_.Handle()) {
        RevokeDragDrop(surface_.Handle());
        dropRegistered_ = false;
    }
    dropTarget_.Reset();
    ReleaseResources();
    if (created_) {
        surface_.Destroy();
        created_ = false;
    }
}

void FolderStackPopup::UpdateTheme(bool isDark) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (created_ && visible_) Render(true);
}

bool FolderStackPopup::RenderPreview(HINSTANCE hInstance, bool isDark, const std::wstring& pngPath) {
    hInstance_ = hInstance;
    isDark_ = isDark;
    previewMode_ = true;
    listView_ = false;
    sortMode_ = SortMode::Modified;
    hubFolderCount_ = 2;
    hubFileCount_ = 8;
    navStack_ = {{L"", L"文件夹", true}};
    entries_ = {
        {L"Development", L"", L"", L"文件夹", L"今天 00:45", L"", FileKind::Folder, true, 10, "", ""},
        {L"设计素材包", L"", L"", L"文件夹", L"今天 00:30", L"", FileKind::Folder, true, 9, "", ""},
        {L"Q4 复盘报告终版.pdf", L"", L"", L"2.4 MB", L"今天 00:20", L"PDF", FileKind::Pdf, false, 8, "", ""},
        {L"DeskGrid-Setup.zip", L"", L"", L"8.6 MB", L"昨天", L"ZIP", FileKind::Archive, false, 7, "", ""},
        {L"财务预算表_2027.xlsx", L"", L"", L"412 KB", L"昨天", L"XLSX", FileKind::Sheet, false, 6, "", ""},
        {L"接口设计规范.docx", L"", L"", L"186 KB", L"昨天", L"DOCX", FileKind::Doc, false, 5, "", ""},
        {L"会议白板截图.png", L"", L"", L"1.3 MB", L"12-24", L"PNG", FileKind::Image, false, 4, "", ""},
        {L"开发日志汇总.md", L"", L"", L"28 KB", L"12-23", L"MD", FileKind::Code, false, 3, "", ""},
        {L"品牌规范.psd", L"", L"", L"14.2 MB", L"12-22", L"PSD", FileKind::Generic, false, 2, "", ""},
        {L"配置备份.bak", L"", L"", L"92 KB", L"12-21", L"BAK", FileKind::Generic, false, 1, "", ""},
    };

    float bodyH = 180.0f;
    ComputeWindowBounds(&bodyH);
    const int pxW = static_cast<int>(kPopW + kShadowPad * 2.0f);
    const int pxH = static_cast<int>(kHeaderH + bodyH + kFooterH + kShadowPad * 2.0f);

    if (!created_) {
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_FolderStackPreview",
                L"FolderStackPreview",
                -32000, -32000, pxW, pxH,
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                &FolderStackPopup::WndProc,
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

void FolderStackPopup::EnsureResources() {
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
    mk(fontItemLabel_, L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true, true);
    if (fontItemLabel_) fontItemLabel_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    mk(fontListName_, L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);
    mk(fontListMeta_, L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, false, false);
    mk(fontFooterPath_, L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);
    mk(fontFooterBtn_, L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, false, false);
    mk(fontEmpty_, L"Segoe UI", 11.8f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true, false);
    mk(fontIconTag_, L"Segoe UI", 9.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false, false);
}

void FolderStackPopup::ReleaseResources() {
    brush_.Reset();
    fontTitle_.Reset();
    fontBadge_.Reset();
    fontItemLabel_.Reset();
    fontListName_.Reset();
    fontListMeta_.Reset();
    fontFooterPath_.Reset();
    fontFooterBtn_.Reset();
    fontEmpty_.Reset();
    fontIconTag_.Reset();
}

bool FolderStackPopup::CopyPathToClipboard(HWND ownerHwnd, const std::wstring& path) {
    if (path.empty()) return false;
    if (!OpenClipboard(ownerHwnd)) return false;
    EmptyClipboard();

    const size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL hDrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!hDrop) {
        CloseClipboard();
        return false;
    }
    auto* df = static_cast<DROPFILES*>(GlobalLock(hDrop));
    if (df) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
        wmemcpy(dst, path.c_str(), path.size());
        GlobalUnlock(hDrop);
        if (!SetClipboardData(CF_HDROP, hDrop)) {
            GlobalFree(hDrop);
            CloseClipboard();
            return false;
        }
    } else {
        GlobalFree(hDrop);
        CloseClipboard();
        return false;
    }

    HGLOBAL hEff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (hEff) {
        if (auto* pe = static_cast<DWORD*>(GlobalLock(hEff))) {
            *pe = DROPEFFECT_COPY;
            GlobalUnlock(hEff);
            const UINT cfEff = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
            if (!SetClipboardData(cfEff, hEff)) {
                GlobalFree(hEff);
            }
        } else {
            GlobalFree(hEff);
        }
    }
    CloseClipboard();
    return true;
}

bool FolderStackPopup::ReadPathsFromClipboard(HWND ownerHwnd, std::vector<std::wstring>& outPaths) {
    outPaths.clear();
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
    if (!OpenClipboard(ownerHwnd)) return false;
    HANDLE hData = GetClipboardData(CF_HDROP);
    if (hData) {
        HDROP hDrop = static_cast<HDROP>(GlobalLock(hData));
        if (hDrop) {
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (len == 0) continue;
                std::wstring p(len, L'\0');
                DragQueryFileW(hDrop, i, p.data(), len + 1);
                outPaths.push_back(std::move(p));
            }
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    return !outPaths.empty();
}

bool FolderStackPopup::DeletePathToRecycleBin(HWND ownerHwnd, const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring from = path;
    from.push_back(L'\0');
    from.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.hwnd = ownerHwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    const int rc = SHFileOperationW(&op);
    std::error_code ec;
    return rc == 0 || !std::filesystem::exists(path, ec);
}

void FolderStackPopup::ShowItemContextMenu(size_t idx, POINT screenPt) {
    if (idx >= entries_.size() || !surface_.Handle()) return;
    const StackEntry item = entries_[idx];
    const std::wstring targetPath = !item.fullPath.empty() ? item.fullPath : item.openDirPath;
    const bool inSubdir = !navStack_.empty() && !navStack_.back().isHubRoot;

    constexpr UINT kCmdOpen = 1;
    constexpr UINT kCmdLocate = 2;
    constexpr UINT kCmdCopy = 3;
    constexpr UINT kCmdDuplicate = 4;
    constexpr UINT kCmdRename = 8;
    constexpr UINT kCmdRestore = 5;
    constexpr UINT kCmdRemove = 6;
    constexpr UINT kCmdDelete = 7;

    std::vector<FolderMenuEntry> items;
    items.push_back({kCmdOpen, item.isDir ? L"浏览文件夹" : L"打开文件", false, false});
    items.push_back({kCmdLocate, L"在资源管理器中定位", false, false});
    items.push_back({0, L"", true, false});
    if (!targetPath.empty()) {
        items.push_back({kCmdCopy, L"复制", false, false});
        if (inSubdir) {
            items.push_back({kCmdDuplicate, L"创建副本", false, false});
        }
    }
    items.push_back({kCmdRename, L"重命名", false, false});
    items.push_back({0, L"", true, false});
    if (!item.organizerEntryId.empty()) {
        items.push_back({kCmdRestore, L"还原到桌面", false, false});
    } else if (!item.pinnedItemId.empty()) {
        items.push_back({kCmdRemove, L"从文件夹中移出", false, false});
    }
    if (!targetPath.empty()) {
        items.push_back({kCmdDelete, L"移入回收站", false, true});
    }

    menuOpen_ = true;
    const UINT cmd = RunFolderGlassMenu(ctx_, hInstance_, isDark_, surface_.Dpi(), screenPt, std::move(items));
    menuOpen_ = false;
    if (visible_ && surface_.Handle()) {
        SetForegroundWindow(surface_.Handle());
    }

    if (cmd == kCmdOpen) {
        if (item.isDir && !item.openDirPath.empty()) {
            navStack_.push_back({item.openDirPath, item.name, false});
            LoadCurrentDirectory();
            PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
            Render(true);
        } else if (!item.fullPath.empty()) {
            Hide();
            ShellExecuteW(nullptr, L"open", item.fullPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (cmd == kCmdLocate) {
        const std::wstring target = !item.openDirPath.empty() ? item.openDirPath : item.fullPath;
        Hide();
        if (!target.empty()) {
            const std::wstring arg = L"/select,\"" + target + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        }
    } else if (cmd == kCmdCopy) {
        if (CopyPathToClipboard(surface_.Handle(), targetPath)) {
            pendingPastePaths_ = {targetPath};
            consumedClipboardSeq_ = 0;
        }
    } else if (cmd == kCmdDuplicate && inSubdir && !targetPath.empty()) {
        std::filesystem::path src(targetPath);
        PendingDropOp op{targetPath, src.parent_path().wstring(), src.filename().wstring(), false, item.isDir};
        ExecuteFileOp(op, /*replaceExisting=*/false, /*autoRename=*/true);
        LoadCurrentDirectory();
        PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
        Render(true);
    } else if (cmd == kCmdRename) {
        std::wstring initial = inSubdir && !targetPath.empty()
            ? std::filesystem::path(targetPath).filename().wstring()
            : item.name;
        auto computeFinalName = [&](const std::wstring& clean) -> std::wstring {
            if (targetPath.empty()) return clean;
            std::error_code ec;
            const std::filesystem::path oldP(targetPath);
            if (std::filesystem::is_directory(oldP, ec)) return clean;
            const std::wstring oldExt = oldP.extension().wstring();
            const std::wstring oldExtLower = ToLowerW(oldExt);
            std::wstring res = clean;
            if (!oldExt.empty()) {
                if (oldExtLower == L".lnk" || oldExtLower == L".url") {
                    const std::wstring resExtLower = ToLowerW(std::filesystem::path(res).extension().wstring());
                    if (resExtLower != oldExtLower) res += oldExt;
                } else if (std::filesystem::path(res).extension().empty()) {
                    res += oldExt;
                }
            }
            return res;
        };
        auto validateName = [&](const std::wstring& raw) -> std::wstring {
            const std::wstring clean = TrimAndValidateFileName(raw);
            if (clean.empty()) {
                return L"名称不能为空，且不能包含 \\ / : * ? \" < > |";
            }
            std::error_code ec;
            if (!targetPath.empty()) {
                const std::filesystem::path oldP(targetPath);
                const std::wstring finalName = computeFinalName(clean);
                const std::filesystem::path newP = oldP.parent_path() / finalName;
                if (ToLowerW(oldP.wstring()) != ToLowerW(newP.wstring()) && std::filesystem::exists(newP, ec)) {
                    return item.isDir ? L"已存在同名文件夹，请更换名称" : L"已存在同名文件，请更换名称";
                }
            }
            const std::wstring candDisplay = ToLowerW(StripShortcutSuffix(clean));
            const std::wstring candStem = ToLowerW(StripShortcutSuffix(std::filesystem::path(clean).stem().wstring()));
            for (size_t j = 0; j < entries_.size(); ++j) {
                if (j == idx) continue;
                const auto& other = entries_[j];
                if (other.isDir != item.isDir) continue;
                const std::wstring otherName = ToLowerW(StripShortcutSuffix(other.name));
                const std::wstring otherStem = ToLowerW(StripShortcutSuffix(std::filesystem::path(other.name).stem().wstring()));
                if (otherName == candDisplay || (!inSubdir && !candStem.empty() && otherStem == candStem)) {
                    return item.isDir ? L"已存在同名文件夹，请更换名称" : L"已存在同名文件，请更换名称";
                }
            }
            return {};
        };

        std::wstring entered;
        menuOpen_ = true;
        const bool ok = ShowFolderRenameModal(ctx_, hInstance_, isDark_, surface_.Dpi(), initial, entered, validateName);
        menuOpen_ = false;
        if (visible_ && surface_.Handle()) {
            SetForegroundWindow(surface_.Handle());
        }
        if (ok) {
            const std::wstring clean = TrimAndValidateFileName(entered);
            if (!clean.empty()) {
                if (inSubdir && !targetPath.empty()) {
                    const std::filesystem::path oldP(targetPath);
                    const std::filesystem::path newP = oldP.parent_path() / computeFinalName(clean);
                    std::error_code ec;
                    if (ToLowerW(oldP.wstring()) != ToLowerW(newP.wstring()) && !std::filesystem::exists(newP, ec)) {
                        MoveFileW(oldP.c_str(), newP.c_str());
                    }
                } else if (!item.organizerEntryId.empty()) {
                    DesktopOrganizer::Instance().RenameEntryById(item.organizerEntryId, clean);
                    if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
                } else if (!item.pinnedItemId.empty()) {
                    if (callbacks_.onRenamePinnedItem) callbacks_.onRenamePinnedItem(item.pinnedItemId, clean);
                }
                LoadCurrentDirectory();
                PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
                Render(true);
            }
        }
    } else if (cmd == kCmdRestore && !item.organizerEntryId.empty()) {
        DesktopOrganizer::Instance().RestoreEntryById(item.organizerEntryId);
        if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
        LoadCurrentDirectory();
        PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
        Render(true);
    } else if (cmd == kCmdRemove && !item.pinnedItemId.empty()) {
        if (callbacks_.onRemovePinnedItem) callbacks_.onRemovePinnedItem(item.pinnedItemId);
        LoadCurrentDirectory();
        PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
        Render(true);
    } else if (cmd == kCmdDelete && !targetPath.empty()) {
        if (DeletePathToRecycleBin(surface_.Handle(), targetPath)) {
            if (!item.organizerEntryId.empty()) {
                DesktopOrganizer::Instance().RemoveEntryById(item.organizerEntryId);
            } else if (!item.pinnedItemId.empty() && callbacks_.onRemovePinnedItem) {
                callbacks_.onRemovePinnedItem(item.pinnedItemId);
            }
            if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
            LoadCurrentDirectory();
            PositionWindow(lastAnchorPx_, surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f);
            Render(true);
        }
    }
}

void FolderStackPopup::ShowBlankContextMenu(POINT screenPt) {
    if (!surface_.Handle()) return;
    constexpr UINT kCmdPaste = 10;
    constexpr UINT kCmdOpenDir = 11;
    const bool isHub = navStack_.empty() || navStack_.back().isHubRoot;
    const bool hasClip = HasUnconsumedPaste();

    std::vector<FolderMenuEntry> items;
    if (hasClip) {
        items.push_back({kCmdPaste, L"粘贴", false, false});
        items.push_back({0, L"", true, false});
    }
    items.push_back({kCmdOpenDir, isHub ? L"打开收纳目录" : L"在资源管理器中打开", false, false});

    menuOpen_ = true;
    const UINT cmd = RunFolderGlassMenu(ctx_, hInstance_, isDark_, surface_.Dpi(), screenPt, std::move(items));
    menuOpen_ = false;
    if (visible_ && surface_.Handle()) {
        SetForegroundWindow(surface_.Handle());
    }

    if (cmd == kCmdPaste) {
        PerformPasteFromClipboard();
    } else if (cmd == kCmdOpenDir) {
        const std::wstring dir = isHub
            ? (callbacks_.getStorageDir ? callbacks_.getStorageDir() : L"")
            : navStack_.back().path;
        Hide();
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
}

LRESULT FolderStackPopup::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                if (!visible_ || previewMode_ || menuOpen_ || oleDragging_ || pinned_ || IsConflictActive() || dropHover_) {
                    return 0;
                }
                if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                    GetCursorPos(&deactivateDownPt_);
                    waitingDeactivateCheck_ = true;
                    SetTimer(hwnd, kTimerDeactivateCheck, 50, nullptr);
                    return 0;
                }
                Hide();
                return 0;
            } else {
                KillTimer(hwnd, kTimerDeactivateCheck);
                waitingDeactivateCheck_ = false;
            }
            break;
        case WM_TIMER:
            if (wParam == kTimerDeactivateCheck) {
                if (!visible_ || pinned_ || oleDragging_ || IsConflictActive()) {
                    KillTimer(hwnd, kTimerDeactivateCheck);
                    waitingDeactivateCheck_ = false;
                    return 0;
                }
                if (dropHover_ || (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                    return 0;
                }
                KillTimer(hwnd, kTimerDeactivateCheck);
                waitingDeactivateCheck_ = false;
                if (GetTickCount64() - dropJustFinishedMs_ < 500ULL) {
                    return 0;
                }
                if (GetForegroundWindow() != hwnd) {
                    Hide();
                }
                return 0;
            }
            break;
        case WM_CAPTURECHANGED:
            pressItemIndex_ = -1;
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (IsConflictActive()) {
                    ResolveCurrentConflict(0);
                    return 0;
                }
                Hide();
                return 0;
            }
            if (wParam == VK_BACK && !IsConflictActive() && navStack_.size() > 1) {
                navStack_.pop_back();
                LoadCurrentDirectory();
                PositionWindow(lastAnchorPx_, scale);
                Render(true);
                return 0;
            }
            if (wParam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000) != 0 && !IsConflictActive()) {
                PerformPasteFromClipboard();
                return 0;
            }
            break;
        case WM_MOUSEWHEEL: {
            if (maxScrollY_ > 0.0f) {
                const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                scrollY_ = std::clamp(scrollY_ - (delta / 120.0f) * 44.0f, 0.0f, maxScrollY_);
                Render(true);
            }
            return 0;
        }
        case WM_DPICHANGED: {
            if (visible_) {
                const UINT newDpi = HIWORD(wParam) ? HIWORD(wParam) : LayeredSurface::QueryWindowDpi(hwnd);
                const float ns = static_cast<float>(newDpi > 0 ? newDpi : 96) / 96.0f;
                surface_.SetDpi(static_cast<float>(newDpi > 0 ? newDpi : 96));
                PositionWindow(lastAnchorPx_, ns);
                Render(true);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            if (pressItemIndex_ >= 0 && static_cast<size_t>(pressItemIndex_) < entries_.size()) {
                POINT cur{};
                GetCursorPos(&cur);
                if (std::abs(cur.x - pressScreenPt_.x) > 7 || std::abs(cur.y - pressScreenPt_.y) > 7) {
                    const StackEntry item = entries_[static_cast<size_t>(pressItemIndex_)];
                    pressItemIndex_ = -1;
                    if (GetCapture() == hwnd) ReleaseCapture();

                    const std::wstring dragPath = !item.fullPath.empty() ? item.fullPath : item.openDirPath;
                    if (!dragPath.empty()) {
                        const bool isArchivedDesktop = !item.organizerEntryId.empty();
                        const DWORD allowed = DROPEFFECT_MOVE | DROPEFFECT_COPY;
                        const DWORD preferred = isArchivedDesktop ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
                        DWORD effect = DROPEFFECT_NONE;
                        oleDragging_ = true;
                        DesktopOrganizer::RunOleDragToShell(hwnd, dragPath, allowed, preferred, &effect);
                        oleDragging_ = false;

                        std::error_code ec;
                        const bool srcGone = !std::filesystem::exists(dragPath, ec);
                        if (srcGone) {
                            if (!item.organizerEntryId.empty()) {
                                DesktopOrganizer::Instance().RemoveEntryById(item.organizerEntryId);
                                if (callbacks_.onEntriesChanged) callbacks_.onEntriesChanged();
                            } else if (!item.pinnedItemId.empty()) {
                                if (callbacks_.onRemovePinnedItem) callbacks_.onRemovePinnedItem(item.pinnedItemId);
                            }
                        }
                        if (visible_) {
                            LoadCurrentDirectory();
                            PositionWindow(lastAnchorPx_, scale);
                            Render(true);
                        }
                    }
                    return 0;
                }
            }
            std::string hid;
            int hi = -1;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (PtInRectF(it->rect, dx, dy)) {
                    hid = it->id;
                    hi = it->index;
                    break;
                }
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
                    pressItemIndex_ = it->index;
                    GetCursorPos(&pressScreenPt_);
                    SetCapture(hwnd);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            pressItemIndex_ = -1;
            if (GetCapture() == hwnd) ReleaseCapture();
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
                if (it->id == "conflict_replace") { ResolveCurrentConflict(1); return 0; }
                if (it->id == "conflict_rename")  { ResolveCurrentConflict(2); return 0; }
                if (it->id == "conflict_cancel")  { ResolveCurrentConflict(0); return 0; }
                if (it->id == "pin") {
                    pinned_ = !pinned_;
                    Render(true);
                    return 0;
                }
                if (it->id == "back" && navStack_.size() > 1) {
                    navStack_.pop_back();
                    LoadCurrentDirectory();
                    PositionWindow(lastAnchorPx_, scale);
                    Render(true);
                    return 0;
                }
                if (it->id == "sort") {
                    sortMode_ = (sortMode_ == SortMode::Modified) ? SortMode::Name : SortMode::Modified;
                    SortEntries();
                    Render(true);
                    return 0;
                }
                if (it->id == "view_grid") {
                    if (listView_) {
                        listView_ = false;
                        PositionWindow(lastAnchorPx_, scale);
                        Render(true);
                    }
                    return 0;
                }
                if (it->id == "view_list") {
                    if (!listView_) {
                        listView_ = true;
                        PositionWindow(lastAnchorPx_, scale);
                        Render(true);
                    }
                    return 0;
                }
                if (it->id == "open_dir" && !navStack_.empty()) {
                    const std::wstring dir = navStack_.back().isHubRoot
                        ? (callbacks_.getStorageDir ? callbacks_.getStorageDir() : L"")
                        : navStack_.back().path;
                    Hide();
                    if (!dir.empty()) {
                        std::error_code ec;
                        std::filesystem::create_directories(dir, ec);
                        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                    return 0;
                }
                if (it->id == "item" && it->index >= 0 && static_cast<size_t>(it->index) < entries_.size()) {
                    const StackEntry e = entries_[static_cast<size_t>(it->index)];
                    if (e.isDir && !previewMode_ && !e.openDirPath.empty()) {
                        navStack_.push_back({e.openDirPath, e.name, false});
                        LoadCurrentDirectory();
                        PositionWindow(lastAnchorPx_, scale);
                        Render(true);
                    } else if (!previewMode_ && !e.fullPath.empty()) {
                        Hide();
                        ShellExecuteW(nullptr, L"open", e.fullPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                    return 0;
                }
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (IsConflictActive()) return 0;
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            POINT sp{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ClientToScreen(hwnd, &sp);
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (it->id == "item" && PtInRectF(it->rect, dx, dy) &&
                    it->index >= 0 && static_cast<size_t>(it->index) < entries_.size()) {
                    ShowItemContextMenu(static_cast<size_t>(it->index), sp);
                    return 0;
                }
            }
            ShowBlankContextMenu(sp);
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void FolderStackPopup::DrawFileKindIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, FileKind kind, const std::wstring& extBadge) {
    const float w = rc.right - rc.left;
    const float h = rc.bottom - rc.top;
    const float cx = (rc.left + rc.right) * 0.5f;

    if (kind == FileKind::Folder) {
        // Classic normal macOS soft sky-to-azure blue folder (ONLY folders use classic blue!)
        const D2D1_RECT_F tab = D2D1::RectF(rc.left + w * 0.06f, rc.top + h * 0.16f, rc.left + w * 0.44f, rc.top + h * 0.36f);
        brush_->SetColor(Rgba(24, 132, 224, 0.98f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(tab, h * 0.08f, h * 0.08f), brush_.Get());

        const D2D1_RECT_F back = D2D1::RectF(rc.left + w * 0.06f, rc.top + h * 0.24f, rc.right - w * 0.06f, rc.bottom - h * 0.10f);
        FillGradRect(rt, back, h * 0.13f, Rgba(74, 178, 250), Rgba(24, 132, 224));

        const D2D1_RECT_F front = D2D1::RectF(rc.left + w * 0.06f, rc.top + h * 0.34f, rc.right - w * 0.06f, rc.bottom - h * 0.10f);
        FillGradRect(rt, front, h * 0.12f, Rgba(124, 206, 255, 0.98f), Rgba(46, 152, 240, 0.99f));

        brush_->SetColor(Rgba(255, 255, 255, 0.52f));
        rt->DrawLine(D2D1::Point2F(front.left + w * 0.10f, front.top + 1.0f),
                     D2D1::Point2F(front.right - w * 0.10f, front.top + 1.0f), brush_.Get(), 1.0f);
        return;
    }

    // All non-folder files: folded-corner paper document + distinct non-blue colored extension badge
    D2D1_COLOR_F badgeCol = Rgba(120, 113, 108); // Warm stone fallback for Generic/unknown extensions
    switch (kind) {
        case FileKind::Pdf:     badgeCol = Rgba(239, 68, 68);   break; // Coral Red
        case FileKind::Doc:     badgeCol = Rgba(79, 70, 229);   break; // Deep Indigo (distinct from folder blue)
        case FileKind::Sheet:   badgeCol = Rgba(16, 185, 129);  break; // Emerald Green
        case FileKind::Slide:   badgeCol = Rgba(249, 115, 22);  break; // Vivid Orange
        case FileKind::Image:   badgeCol = Rgba(147, 51, 234);  break; // Violet
        case FileKind::Archive: badgeCol = Rgba(71, 85, 105);   break; // Cool Slate
        case FileKind::Code:    badgeCol = Rgba(13, 148, 136);  break; // Teal
        case FileKind::Media:   badgeCol = Rgba(236, 72, 153);  break; // Rose Pink
        default:                badgeCol = Rgba(120, 113, 108); break; // Warm Stone
    }

    const D2D1_RECT_F doc = D2D1::RectF(rc.left + w * 0.14f, rc.top + h * 0.06f, rc.right - w * 0.14f, rc.bottom - h * 0.06f);
    const float dw = doc.right - doc.left;
    const float dh = doc.bottom - doc.top;
    const float fold = (std::max)(4.5f, dw * 0.28f);
    const float rad = (std::max)(2.5f, dw * 0.11f);

    const D2D1_COLOR_F paperTop = isDark_ ? Rgba(51, 65, 85) : Rgba(255, 255, 255);
    const D2D1_COLOR_F paperBot = isDark_ ? Rgba(30, 41, 59) : Rgba(241, 245, 249);
    const D2D1_COLOR_F paperBorder = isDark_ ? Rgba(71, 85, 105, 0.92f) : Rgba(203, 213, 225, 0.96f);
    const D2D1_COLOR_F dogEarCol = isDark_ ? Rgba(71, 85, 105) : Rgba(226, 232, 240);

    // Folded paper body via path geometry
    ComPtr<ID2D1PathGeometry> paperGeo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&paperGeo))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(paperGeo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(doc.left + rad, doc.top), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(doc.right - fold, doc.top));
            sink->AddLine(D2D1::Point2F(doc.right, doc.top + fold));
            sink->AddLine(D2D1::Point2F(doc.right, doc.bottom - rad));
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(doc.right - rad, doc.bottom), D2D1::SizeF(rad, rad), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->AddLine(D2D1::Point2F(doc.left + rad, doc.bottom));
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(doc.left, doc.bottom - rad), D2D1::SizeF(rad, rad), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->AddLine(D2D1::Point2F(doc.left, doc.top + rad));
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(doc.left + rad, doc.top), D2D1::SizeF(rad, rad), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }
        D2D1_GRADIENT_STOP stops[2] = {{0.0f, paperTop}, {1.0f, paperBot}};
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1LinearGradientBrush> gb;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &sc)) && sc &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(doc.left, doc.top), D2D1::Point2F(doc.left, doc.bottom)),
                sc.Get(), &gb)) && gb) {
            rt->FillGeometry(paperGeo.Get(), gb.Get());
        } else {
            brush_->SetColor(paperTop);
            rt->FillGeometry(paperGeo.Get(), brush_.Get());
        }
        brush_->SetColor(paperBorder);
        rt->DrawGeometry(paperGeo.Get(), brush_.Get(), 0.9f);
    }

    // Top-right dog-ear fold triangle
    ComPtr<ID2D1PathGeometry> earGeo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&earGeo))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(earGeo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(doc.right - fold, doc.top), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(doc.right - fold, doc.top + fold));
            sink->AddLine(D2D1::Point2F(doc.right, doc.top + fold));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }
        brush_->SetColor(dogEarCol);
        rt->FillGeometry(earGeo.Get(), brush_.Get());
    }

    if (w >= 28.0f) {
        // Subtle content glyph in upper paper area
        const D2D1_COLOR_F glyphCol = isDark_ ? Rgba(148, 163, 184, 0.72f) : Rgba(148, 163, 184, 0.85f);
        if (kind == FileKind::Image) {
            brush_->SetColor(Rgba(147, 51, 234, 0.78f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(doc.left + dw * 0.30f, doc.top + dh * 0.30f), 2.3f, 2.3f), brush_.Get());
            rt->DrawLine(D2D1::Point2F(doc.left + dw * 0.22f, doc.top + dh * 0.50f), D2D1::Point2F(doc.left + dw * 0.44f, doc.top + dh * 0.34f), brush_.Get(), 1.5f);
            rt->DrawLine(D2D1::Point2F(doc.left + dw * 0.44f, doc.top + dh * 0.34f), D2D1::Point2F(doc.right - dw * 0.22f, doc.top + dh * 0.50f), brush_.Get(), 1.5f);
        } else if (kind == FileKind::Media) {
            ComPtr<ID2D1PathGeometry> playGeo;
            if (SUCCEEDED(ctx_.D2DFactory()->CreatePathGeometry(&playGeo))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(playGeo->Open(&sink))) {
                    const float px = cx - 2.5f, py = doc.top + dh * 0.34f;
                    sink->BeginFigure(D2D1::Point2F(px, py - 4.0f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(px + 6.5f, py));
                    sink->AddLine(D2D1::Point2F(px, py + 4.0f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                }
                brush_->SetColor(Rgba(236, 72, 153, 0.85f));
                rt->FillGeometry(playGeo.Get(), brush_.Get());
            }
        } else if (kind == FileKind::Sheet) {
            brush_->SetColor(Rgba(16, 185, 129, 0.72f));
            const D2D1_RECT_F g = D2D1::RectF(doc.left + dw * 0.24f, doc.top + dh * 0.24f, doc.right - dw * 0.30f, doc.top + dh * 0.48f);
            rt->DrawRectangle(g, brush_.Get(), 1.0f);
            rt->DrawLine(D2D1::Point2F(g.left, (g.top + g.bottom) * 0.5f), D2D1::Point2F(g.right, (g.top + g.bottom) * 0.5f), brush_.Get(), 0.9f);
            rt->DrawLine(D2D1::Point2F((g.left + g.right) * 0.5f, g.top), D2D1::Point2F((g.left + g.right) * 0.5f, g.bottom), brush_.Get(), 0.9f);
        } else {
            brush_->SetColor(glyphCol);
            rt->DrawLine(D2D1::Point2F(doc.left + dw * 0.20f, doc.top + dh * 0.28f), D2D1::Point2F(doc.right - fold - 2.0f, doc.top + dh * 0.28f), brush_.Get(), 1.3f);
            rt->DrawLine(D2D1::Point2F(doc.left + dw * 0.20f, doc.top + dh * 0.41f), D2D1::Point2F(doc.right - dw * 0.24f, doc.top + dh * 0.41f), brush_.Get(), 1.3f);
        }

        // Bottom colored extension badge pill
        const D2D1_RECT_F pill = D2D1::RectF(doc.left - 1.5f, doc.bottom - dh * 0.38f, doc.right + 1.5f, doc.bottom - dh * 0.08f);
        brush_->SetColor(badgeCol);
        rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 3.5f, 3.5f), brush_.Get());

        const std::wstring label = extBadge.empty() ? L"FILE" : extBadge;
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        rt->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), fontIconTag_.Get(), pill, brush_.Get());
    } else {
        // List view 24px compact icon: crisp colored bottom strip on folded paper
        const D2D1_RECT_F strip = D2D1::RectF(doc.left, doc.bottom - dh * 0.34f, doc.right, doc.bottom);
        brush_->SetColor(badgeCol);
        rt->FillRoundedRectangle(D2D1::RoundedRect(strip, 2.0f, 2.0f), brush_.Get());
    }
}

void FolderStackPopup::Render(bool updateWindow) {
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
    const bool isHub = !navStack_.empty() && navStack_.back().isHubRoot;

    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(card, kRadius, kRadius), &geo))) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);

        brush_->SetColor(isDark_ ? Rgba(26, 31, 44, kBgOpacity) : Rgba(250, 252, 255, kBgOpacity));
        rt->FillRectangle(card, brush_.Get());

        // Header
        const D2D1_RECT_F hdr = D2D1::RectF(card.left, card.top, card.right, card.top + kHeaderH);
        float tx = hdr.left + 16.0f;
        if (navStack_.size() > 1) {
            const D2D1_RECT_F backRc = D2D1::RectF(tx - 2.0f, hdr.top + 11.0f, tx + 22.0f, hdr.top + 35.0f);
            const bool hBack = (hoverId_ == "back");
            brush_->SetColor(hBack ? AccentBlue(0.18f) : (isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.06f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(backRc, 7.0f, 7.0f), brush_.Get());
            brush_->SetColor(hBack ? AccentBlue() : fg);
            const float bx = (backRc.left + backRc.right) * 0.5f, by = (backRc.top + backRc.bottom) * 0.5f;
            rt->DrawLine(D2D1::Point2F(bx + 2.5f, by - 4.5f), D2D1::Point2F(bx - 2.5f, by), brush_.Get(), 1.8f);
            rt->DrawLine(D2D1::Point2F(bx - 2.5f, by), D2D1::Point2F(bx + 2.5f, by + 4.5f), brush_.Get(), 1.8f);
            hits_.push_back({"back", backRc, -1});
            tx += 28.0f;
        }

        const std::wstring curTitle = navStack_.empty() ? L"文件夹" : navStack_.back().title;
        brush_->SetColor(fg);
        rt->DrawTextW(curTitle.c_str(), static_cast<UINT32>(curTitle.size()), fontTitle_.Get(),
                      D2D1::RectF(tx, hdr.top, hdr.right - 218.0f, hdr.bottom), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        wchar_t cntBuf[32]{};
        swprintf_s(cntBuf, L"%zu 项", entries_.size());
        const D2D1_RECT_F badgeRc = D2D1::RectF(hdr.right - 210.0f, hdr.top + 13.0f, hdr.right - 162.0f, hdr.top + 33.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.06f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 10.0f, 10.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(cntBuf, static_cast<UINT32>(wcslen(cntBuf)), fontBadge_.Get(), badgeRc, brush_.Get());

        // Sort toggle pill
        const D2D1_RECT_F sortRc = D2D1::RectF(hdr.right - 154.0f, hdr.top + 11.0f, hdr.right - 100.0f, hdr.top + 35.0f);
        const bool hSort = (hoverId_ == "sort");
        brush_->SetColor(hSort ? AccentBlue(0.14f) : (isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(255, 255, 255, 0.72f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(sortRc, 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(hSort ? AccentBlue(0.45f) : sep);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(sortRc, 7.0f, 7.0f), brush_.Get(), 1.0f);
        brush_->SetColor(hSort ? AccentBlue() : fg);
        const wchar_t* sortLbl = (sortMode_ == SortMode::Modified) ? L"按时间" : L"按名称";
        rt->DrawTextW(sortLbl, static_cast<UINT32>(wcslen(sortLbl)), fontBadge_.Get(), sortRc, brush_.Get());
        hits_.push_back({"sort", sortRc, -1});

        // Grid / List segmented buttons
        const D2D1_RECT_F segBg = D2D1::RectF(hdr.right - 92.0f, hdr.top + 11.0f, hdr.right - 42.0f, hdr.top + 35.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(segBg, 7.0f, 7.0f), brush_.Get());

        const D2D1_RECT_F gBtn = D2D1::RectF(segBg.left + 2.0f, segBg.top + 2.0f, segBg.left + 24.0f, segBg.bottom - 2.0f);
        const D2D1_RECT_F lBtn = D2D1::RectF(segBg.left + 26.0f, segBg.top + 2.0f, segBg.right - 2.0f, segBg.bottom - 2.0f);
        brush_->SetColor(AccentBlue());
        rt->FillRoundedRectangle(D2D1::RoundedRect(!listView_ ? gBtn : lBtn, 5.5f, 5.5f), brush_.Get());

        brush_->SetColor(!listView_ ? D2D1::ColorF(1, 1, 1, 1) : muted);
        const float gx = (gBtn.left + gBtn.right) * 0.5f, gy = (gBtn.top + gBtn.bottom) * 0.5f;
        rt->DrawRectangle(D2D1::RectF(gx - 4.5f, gy - 4.5f, gx - 1.0f, gy - 1.0f), brush_.Get(), 1.2f);
        rt->DrawRectangle(D2D1::RectF(gx + 1.0f, gy - 4.5f, gx + 4.5f, gy - 1.0f), brush_.Get(), 1.2f);
        rt->DrawRectangle(D2D1::RectF(gx - 4.5f, gy + 1.0f, gx - 1.0f, gy + 4.5f), brush_.Get(), 1.2f);
        rt->DrawRectangle(D2D1::RectF(gx + 1.0f, gy + 1.0f, gx + 4.5f, gy + 4.5f), brush_.Get(), 1.2f);

        brush_->SetColor(listView_ ? D2D1::ColorF(1, 1, 1, 1) : muted);
        const float lx = (lBtn.left + lBtn.right) * 0.5f, ly = (lBtn.top + lBtn.bottom) * 0.5f;
        rt->DrawLine(D2D1::Point2F(lx - 4.5f, ly - 3.5f), D2D1::Point2F(lx + 4.5f, ly - 3.5f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(lx - 4.5f, ly), D2D1::Point2F(lx + 4.5f, ly), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(lx - 4.5f, ly + 3.5f), D2D1::Point2F(lx + 4.5f, ly + 3.5f), brush_.Get(), 1.4f);
        hits_.push_back({"view_grid", gBtn, -1});
        hits_.push_back({"view_list", lBtn, -1});

        // Pin toggle button (keep Folder Hub open during batch organizing)
        const D2D1_RECT_F pinRc = D2D1::RectF(hdr.right - 38.0f, hdr.top + 11.0f, hdr.right - 14.0f, hdr.top + 35.0f);
        const bool hPin = (hoverId_ == "pin");
        if (pinned_) {
            brush_->SetColor(AccentBlue());
        } else if (hPin) {
            brush_->SetColor(AccentBlue(0.16f));
        } else {
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(15, 23, 42, 0.06f));
        }
        rt->FillRoundedRectangle(D2D1::RoundedRect(pinRc, 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(pinned_ ? D2D1::ColorF(1, 1, 1, 0.98f) : (hPin ? AccentBlue() : muted));
        const float px = (pinRc.left + pinRc.right) * 0.5f;
        const float py = (pinRc.top + pinRc.bottom) * 0.5f;
        // Crisp minimalist pushpin glyph
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px - 3.6f, py - 5.2f, px + 3.6f, py - 3.4f), 0.8f, 0.8f), brush_.Get());
        rt->DrawLine(D2D1::Point2F(px - 2.3f, py - 3.4f), D2D1::Point2F(px - 3.0f, py + 0.6f), brush_.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(px + 2.3f, py - 3.4f), D2D1::Point2F(px + 3.0f, py + 0.6f), brush_.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(px - 4.6f, py + 0.8f), D2D1::Point2F(px + 4.6f, py + 0.8f), brush_.Get(), 1.5f);
        rt->DrawLine(D2D1::Point2F(px, py + 1.0f), D2D1::Point2F(px, py + 5.6f), brush_.Get(), 1.4f);
        hits_.push_back({"pin", pinRc, -1});

        brush_->SetColor(sep);
        rt->DrawLine(D2D1::Point2F(card.left, hdr.bottom - 0.5f), D2D1::Point2F(card.right, hdr.bottom - 0.5f), brush_.Get(), 1.0f);

        // Body
        const D2D1_RECT_F body = D2D1::RectF(card.left, hdr.bottom, card.right, hdr.bottom + bodyH);
        rt->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        if (entries_.empty()) {
            brush_->SetColor(muted);
            const wchar_t* emptyTxt = isHub
                ? L"暂无归集的文件夹或文档\n拖入文件夹/文件到 Dock，或点击收纳箱一键收纳后自动归集到这里"
                : L"此文件夹为空";
            rt->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), fontEmpty_.Get(),
                          D2D1::RectF(body.left + 26.0f, body.top, body.right - 26.0f, body.bottom), brush_.Get());
        } else if (listView_) {
            for (size_t i = 0; i < entries_.size(); ++i) {
                const float y0 = body.top + 8.0f + static_cast<float>(i) * 36.0f - scrollY_;
                const D2D1_RECT_F row = D2D1::RectF(body.left + 10.0f, y0, body.right - 10.0f, y0 + 34.0f);
                if (row.bottom < body.top || row.top > body.bottom) continue;
                const bool hov = (hoverId_ == "item" && hoverIndex_ == static_cast<int>(i));
                const bool isDropTarget = (dropHover_ && dropTargetFolderIndex_ == static_cast<int>(i));
                if (isDropTarget) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.34f : 0.22f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), brush_.Get());
                    brush_->SetColor(AccentBlue(0.85f));
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), brush_.Get(), 1.6f);
                } else if (hov) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.24f : 0.12f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), brush_.Get());
                }
                DrawFileKindIcon(rt, D2D1::RectF(row.left + 6.0f, row.top + 5.0f, row.left + 30.0f, row.bottom - 5.0f), entries_[i].kind, entries_[i].extBadge);
                brush_->SetColor(fg);
                rt->DrawTextW(entries_[i].name.c_str(), static_cast<UINT32>(entries_[i].name.size()), fontListName_.Get(),
                              D2D1::RectF(row.left + 38.0f, row.top, row.right - 118.0f, row.bottom), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                const std::wstring meta = entries_[i].timeLabel.empty()
                    ? entries_[i].sizeLabel
                    : (entries_[i].sizeLabel + L" · " + entries_[i].timeLabel);
                brush_->SetColor(muted);
                rt->DrawTextW(meta.c_str(), static_cast<UINT32>(meta.size()), fontListMeta_.Get(),
                              D2D1::RectF(row.right - 116.0f, row.top, row.right - 8.0f, row.bottom), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                hits_.push_back({"item", row, static_cast<int>(i)});
            }
        } else {
            const float padX = 12.0f;
            const float gapX = 6.0f;
            const float cellW = (kPopW - padX * 2.0f - gapX * (kColumns - 1)) / static_cast<float>(kColumns);
            const float cellH = 82.0f;
            for (size_t i = 0; i < entries_.size(); ++i) {
                const int col = static_cast<int>(i) % kColumns;
                const int rIdx = static_cast<int>(i) / kColumns;
                const float x0 = body.left + padX + static_cast<float>(col) * (cellW + gapX);
                const float y0 = body.top + 9.0f + static_cast<float>(rIdx) * (cellH + 4.0f) - scrollY_;
                const D2D1_RECT_F cell = D2D1::RectF(x0, y0, x0 + cellW, y0 + cellH);
                if (cell.bottom < body.top || cell.top > body.bottom) continue;
                const bool hov = (hoverId_ == "item" && hoverIndex_ == static_cast<int>(i));
                const bool isDropTarget = (dropHover_ && dropTargetFolderIndex_ == static_cast<int>(i));
                if (isDropTarget) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.34f : 0.22f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(cell, 12.0f, 12.0f), brush_.Get());
                    brush_->SetColor(AccentBlue(0.88f));
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(cell, 12.0f, 12.0f), brush_.Get(), 1.8f);
                } else if (hov) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.24f : 0.12f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(cell, 12.0f, 12.0f), brush_.Get());
                }
                const float icSz = 40.0f;
                const float icL = (cell.left + cell.right - icSz) * 0.5f;
                DrawFileKindIcon(rt, D2D1::RectF(icL, cell.top + 6.0f, icL + icSz, cell.top + 6.0f + icSz), entries_[i].kind, entries_[i].extBadge);
                brush_->SetColor(fg);
                rt->DrawTextW(entries_[i].name.c_str(), static_cast<UINT32>(entries_[i].name.size()), fontItemLabel_.Get(),
                              D2D1::RectF(cell.left + 2.0f, cell.top + 49.0f, cell.right - 2.0f, cell.bottom - 3.0f),
                              brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                hits_.push_back({"item", cell, static_cast<int>(i)});
            }
        }
        rt->PopAxisAlignedClip();

        // Scrollbar
        if (maxScrollY_ > 0.5f) {
            const float trackTop = body.top + 6.0f;
            const float trackBot = body.bottom - 6.0f;
            const float trackH = trackBot - trackTop;
            const float thumbH = (std::max)(24.0f, trackH * (bodyH / (bodyH + maxScrollY_)));
            const float thumbY = trackTop + (trackH - thumbH) * (scrollY_ / maxScrollY_);
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.22f) : Rgba(15, 23, 42, 0.18f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.right - 6.5f, thumbY, card.right - 3.0f, thumbY + thumbH), 2.0f, 2.0f), brush_.Get());
        }

        // Footer
        const D2D1_RECT_F ftr = D2D1::RectF(card.left, body.bottom, card.right, card.bottom);
        brush_->SetColor(sep);
        rt->DrawLine(D2D1::Point2F(card.left, ftr.top + 0.5f), D2D1::Point2F(card.right, ftr.top + 0.5f), brush_.Get(), 1.0f);

        std::wstring footerLeft;
        if (isHub) {
            wchar_t fBuf[64]{};
            swprintf_s(fBuf, L"汇总 %zu 个文件夹 · %zu 个文件", hubFolderCount_, hubFileCount_);
            footerLeft = fBuf;
        } else {
            footerLeft = navStack_.back().path;
        }
        brush_->SetColor(muted);
        rt->DrawTextW(footerLeft.c_str(), static_cast<UINT32>(footerLeft.size()), fontFooterPath_.Get(),
                      D2D1::RectF(ftr.left + 16.0f, ftr.top, ftr.right - 144.0f, ftr.bottom), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const D2D1_RECT_F openBtn = D2D1::RectF(ftr.right - 138.0f, ftr.top + 6.0f, ftr.right - 14.0f, ftr.bottom - 6.0f);
        if (hoverId_ == "open_dir") {
            brush_->SetColor(AccentBlue(0.12f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(openBtn, 7.0f, 7.0f), brush_.Get());
        }
        brush_->SetColor(AccentBlue());
        const wchar_t* openLbl = isHub ? L"打开收纳目录 ↗" : L"在资源管理器中打开 ↗";
        rt->DrawTextW(openLbl, static_cast<UINT32>(wcslen(openLbl)), fontFooterBtn_.Get(),
                      D2D1::RectF(openBtn.left + 4.0f, openBtn.top, openBtn.right - 4.0f, openBtn.bottom), brush_.Get());
        hits_.push_back({"open_dir", openBtn, -1});

        // Inline Liquid Glass same-name conflict dialog (replaces native MessageBoxW)
        if (IsConflictActive()) {
            hits_.clear();
            brush_->SetColor(Rgba(15, 23, 42, isDark_ ? 0.56f : 0.30f));
            rt->FillRectangle(card, brush_.Get());

            const float cw = 340.0f;
            const float ch = 148.0f;
            const float cx0 = (card.left + card.right - cw) * 0.5f;
            const float cy0 = (card.top + card.bottom - ch) * 0.5f;
            const D2D1_RECT_F dlg = D2D1::RectF(cx0, cy0, cx0 + cw, cy0 + ch);

            brush_->SetColor(isDark_ ? Rgba(30, 38, 54, 0.96f) : Rgba(255, 255, 255, 0.96f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(dlg, 16.0f, 16.0f), brush_.Get());
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.10f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(dlg, 16.0f, 16.0f), brush_.Get(), 1.0f);

            const auto& op = pendingConflicts_.front();
            const wchar_t* dTitle = op.isDir ? L"发现同名文件夹" : L"发现同名文件";
            brush_->SetColor(fg);
            rt->DrawTextW(dTitle, static_cast<UINT32>(wcslen(dTitle)), fontTitle_.Get(),
                          D2D1::RectF(dlg.left + 18.0f, dlg.top + 14.0f, dlg.right - 18.0f, dlg.top + 40.0f),
                          brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

            const std::wstring dBody = L"「" + op.fileName + L"」已存在于目标文件夹中，请选择处理方式：";
            brush_->SetColor(muted);
            rt->DrawTextW(dBody.c_str(), static_cast<UINT32>(dBody.size()), fontEmpty_.Get(),
                          D2D1::RectF(dlg.left + 18.0f, dlg.top + 42.0f, dlg.right - 18.0f, dlg.top + 92.0f),
                          brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

            const D2D1_RECT_F bReplace = D2D1::RectF(dlg.left + 18.0f, dlg.bottom - 44.0f, dlg.left + 126.0f, dlg.bottom - 14.0f);
            const D2D1_RECT_F bRename  = D2D1::RectF(dlg.left + 136.0f, dlg.bottom - 44.0f, dlg.left + 236.0f, dlg.bottom - 14.0f);
            const D2D1_RECT_F bCancel  = D2D1::RectF(dlg.left + 246.0f, dlg.bottom - 44.0f, dlg.right - 18.0f, dlg.bottom - 14.0f);

            brush_->SetColor(hoverId_ == "conflict_replace" ? Rgba(0, 108, 232) : AccentBlue());
            rt->FillRoundedRectangle(D2D1::RoundedRect(bReplace, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
            rt->DrawTextW(L"替换原文件", 5, fontBadge_.Get(), bReplace, brush_.Get());

            brush_->SetColor(hoverId_ == "conflict_rename" ? AccentBlue(0.18f) : (isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(15, 23, 42, 0.07f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(bRename, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(fg);
            rt->DrawTextW(L"保留两者", 4, fontBadge_.Get(), bRename, brush_.Get());

            brush_->SetColor(hoverId_ == "conflict_cancel" ? (isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.12f)) : (isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.04f)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(bCancel, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(muted);
            rt->DrawTextW(L"取消", 2, fontBadge_.Get(), bCancel, brush_.Get());

            hits_.push_back({"conflict_replace", bReplace, -1});
            hits_.push_back({"conflict_rename", bRename, -1});
            hits_.push_back({"conflict_cancel", bCancel, -1});
        }

        rt->PopLayer();
    }

    // Specular & hairline borders (+ blue drop ring while dragging external files over Hub)
    if (dropHover_) {
        brush_->SetColor(AccentBlue(0.58f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f), kRadius - 1.0f, kRadius - 1.0f), brush_.Get(), 2.2f);
    } else {
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.92f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.8f, card.top + 0.8f, card.right - 0.8f, card.bottom - 0.8f), kRadius - 0.8f, kRadius - 0.8f), brush_.Get(), 1.0f);
        brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.08f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(card, kRadius, kRadius), brush_.Get(), 0.9f);
    }

    surface_.EndDrawAndPresent(updateWindow);
}

} // namespace dg
