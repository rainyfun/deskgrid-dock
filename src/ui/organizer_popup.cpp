#include "ui/organizer_popup.h"

#include <Shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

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

constexpr UINT kCmdOpen = 1;
constexpr UINT kCmdPin = 2;
constexpr UINT kCmdRestore = 3;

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
    POINT anchorCenterScreen,
    bool isDark,
    OrganizerPopupCallbacks callbacks) {
    if (visible_) {
        Hide();
        return;
    }

    hInstance_ = hInstance;
    isDark_ = isDark;
    callbacks_ = std::move(callbacks);
    previewMode_ = false;
    scrollY_ = 0.0f;
    pressTileIdx_ = -1;
    draggingTile_ = false;

    HMONITOR mon = MonitorFromPoint(anchorCenterScreen, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    const UINT dpi = GetDpiForSystem();
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const int pxW = static_cast<int>(std::ceil((kWinW + kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((kWinH + kPad * 2.0f) * scale));
    // Centered macOS Launchpad presentation on the active monitor's work area.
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
        allEntries_ = DesktopOrganizer::Instance().Entries();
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
    if (GetCapture() == surface_.Handle()) ReleaseCapture();
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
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
    if (allEntries_.empty()) {
        allEntries_ = {
            {"p1",  L"Chrome",        L"", L"", OrganizeCategory::App,      false, 0, 0, true},
            {"p2",  L"VS Code",       L"", L"", OrganizeCategory::App,      false, 0, 0, false},
            {"p3",  L"微信",          L"", L"", OrganizeCategory::App,      false, 0, 0, true},
            {"p4",  L"QQ",            L"", L"", OrganizeCategory::App,      false, 0, 0, false},
            {"p5",  L"Notion",        L"", L"", OrganizeCategory::App,      false, 0, 0, false},
            {"p6",  L"飞书",          L"", L"", OrganizeCategory::App,      false, 0, 0, false},
            {"p7",  L"项目资料",      L"", L"", OrganizeCategory::Folder,   false, 0, 0, false},
            {"p8",  L"工作文档",      L"", L"", OrganizeCategory::Folder,   false, 0, 0, false},
            {"p9",  L"素材库",        L"", L"", OrganizeCategory::Folder,   false, 0, 0, false},
            {"p10", L"季度报告.pdf",  L"", L"", OrganizeCategory::Document, false, 0, 0, false},
            {"p11", L"会议纪要.docx", L"", L"", OrganizeCategory::Document, false, 0, 0, false},
            {"p12", L"预算表.xlsx",   L"", L"", OrganizeCategory::Document, false, 0, 0, false},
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
        if (activeFilter_ == Filter::All ||
            (activeFilter_ == Filter::App && e.category == OrganizeCategory::App) ||
            (activeFilter_ == Filter::Folder && e.category == OrganizeCategory::Folder) ||
            (activeFilter_ == Filter::Document && e.category == OrganizeCategory::Document)) {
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

void OrganizerPopup::ShowTileContextMenu(const OrganizedEntry& entry, POINT screenPt) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, kCmdOpen, L"打开");
    if (!entry.pinnedToDock) {
        AppendMenuW(menu, MF_STRING, kCmdPin, L"固定到 Dock 栏");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdRestore, L"还原到桌面");

    KillTimer(surface_.Handle(), kTimerOutside);
    SetForegroundWindow(surface_.Handle());
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, surface_.Handle(), nullptr);
    DestroyMenu(menu);
    if (visible_) SetTimer(surface_.Handle(), kTimerOutside, 30, nullptr);

    if (cmd == kCmdOpen) {
        if (callbacks_.onLaunchEntry) callbacks_.onLaunchEntry(entry);
        Hide();
    } else if (cmd == kCmdPin) {
        if (callbacks_.onPinToDock) callbacks_.onPinToDock(entry);
        RefreshEntries(true);
    } else if (cmd == kCmdRestore) {
        if (callbacks_.onRestoreSingle) callbacks_.onRestoreSingle(entry.id, std::nullopt);
        RefreshEntries(true);
    }
}

LRESULT OrganizerPopup::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            break;
        case WM_TIMER:
            if (wParam == kTimerOutside && visible_ && !draggingTile_) {
                if (GetForegroundWindow() != hwnd) {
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
            if (pressTileIdx_ >= 0 && pressTileIdx_ < static_cast<int>(filtered_.size())) {
                POINT cur{};
                GetCursorPos(&cur);
                if (!draggingTile_ && (std::abs(cur.x - pressScreenPt_.x) > 8 || std::abs(cur.y - pressScreenPt_.y) > 8)) {
                    draggingTile_ = true;
                    const auto& entry = filtered_[static_cast<size_t>(pressTileIdx_)];
                    const IconPixels px = IconLoader::LoadFromPath(entry.archivedPath, 128);
                    if (!dragGhost_) dragGhost_ = std::make_unique<DragGhostWindow>(ctx_);
                    const bool onDock = callbacks_.isScreenPointOnDock && callbacks_.isScreenPointOnDock(cur);
                    dragGhost_->Show(hInstance_, px, onDock ? L"松手固定到 Dock" : L"松手还原到桌面", cur, isDark_);
                    Render(true);
                }
                if (draggingTile_) {
                    const bool onDock = callbacks_.isScreenPointOnDock && callbacks_.isScreenPointOnDock(cur);
                    if (dragGhost_) {
                        dragGhost_->MoveTo(cur, onDock ? L"松手固定到 Dock" : L"松手还原到桌面");
                    }
                    return 0;
                }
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
                if (it->kind == HitKind::BtnOrganize) {
                    if (callbacks_.onOrganizeAll) callbacks_.onOrganizeAll();
                    RefreshEntries(true);
                    return 0;
                }
                if (it->kind == HitKind::BtnRestoreAll) {
                    if (callbacks_.onRestoreAll) callbacks_.onRestoreAll();
                    RefreshEntries(true);
                    return 0;
                }
                if (it->kind == HitKind::FilterTab) {
                    activeFilter_ = static_cast<Filter>(it->index);
                    scrollY_ = 0.0f;
                    RebuildFilteredList();
                    Render(true);
                    return 0;
                }
                if (it->kind == HitKind::Tile) {
                    pressTileIdx_ = it->index;
                    GetCursorPos(&pressScreenPt_);
                    draggingTile_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const int tileIdx = pressTileIdx_;
            const bool wasDragging = draggingTile_;
            pressTileIdx_ = -1;
            draggingTile_ = false;
            if (dragGhost_) dragGhost_->Hide();
            if (GetCapture() == hwnd) ReleaseCapture();

            if (tileIdx >= 0 && tileIdx < static_cast<int>(filtered_.size())) {
                const OrganizedEntry entry = filtered_[static_cast<size_t>(tileIdx)];
                if (wasDragging) {
                    POINT dropPt{};
                    GetCursorPos(&dropPt);
                    RECT winRc{};
                    GetWindowRect(hwnd, &winRc);
                    if (!PtInRect(&winRc, dropPt)) {
                        if (callbacks_.isScreenPointOnDock && callbacks_.isScreenPointOnDock(dropPt)) {
                            if (callbacks_.onPinToDock) callbacks_.onPinToDock(entry);
                            RefreshEntries(true);
                        } else {
                            if (callbacks_.onRestoreSingle) callbacks_.onRestoreSingle(entry.id, dropPt);
                            RefreshEntries(true);
                        }
                    } else {
                        Render(true);
                    }
                    return 0;
                }
                if (callbacks_.onLaunchEntry) callbacks_.onLaunchEntry(entry);
                Hide();
                return 0;
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (it->kind == HitKind::Tile && PtInRectF(it->rect, dx, dy)) {
                    if (it->index >= 0 && it->index < static_cast<int>(filtered_.size())) {
                        POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                        ClientToScreen(hwnd, &pt);
                        ShowTileContextMenu(filtered_[static_cast<size_t>(it->index)], pt);
                    }
                    return 0;
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (dragGhost_) dragGhost_->Hide();
            pressTileIdx_ = -1;
            draggingTile_ = false;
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

    // Silky 8-pass pure-black shadow (zero dark-mode banding)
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

        // macOS Sequoia Launchpad Liquid Glass backdrop
        brush_->SetColor(isDark_ ? Rgba(20, 25, 36, 0.90f) : Rgba(246, 249, 254, 0.92f));
        rt->FillRectangle(win, brush_.Get());

        // Header (58 DIP)
        const D2D1_RECT_F head = D2D1::RectF(win.left, win.top, win.right, win.top + 58.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.07f) : Rgba(15, 23, 42, 0.06f));
        rt->DrawLine(D2D1::Point2F(head.left + 20.0f, head.bottom), D2D1::Point2F(head.right - 20.0f, head.bottom), brush_.Get(), 1.0f);

        const wchar_t* title = L"桌面收纳箱";
        brush_->SetColor(fg);
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fontTitle_.Get(),
                      D2D1::RectF(head.left + 24.0f, head.top, head.left + 130.0f, head.bottom), brush_.Get());

        wchar_t cntBuf[16]{};
        swprintf_s(cntBuf, L"%zu", allEntries_.size());
        const D2D1_RECT_F cntPill = D2D1::RectF(head.left + 120.0f, head.top + 18.0f, head.left + 152.0f, head.top + 40.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(15, 23, 42, 0.08f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(cntPill, 11.0f, 11.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(cntBuf, static_cast<UINT32>(wcslen(cntBuf)), fontPill_.Get(), cntPill, brush_.Get());

        // Category Filter Pills inside header row
        size_t cApp = 0, cFolder = 0, cDoc = 0;
        for (const auto& e : allEntries_) {
            if (e.category == OrganizeCategory::App) ++cApp;
            else if (e.category == OrganizeCategory::Folder) ++cFolder;
            else ++cDoc;
        }
        wchar_t labels[4][24]{};
        swprintf_s(labels[0], L"全部 %zu", allEntries_.size());
        swprintf_s(labels[1], L"应用 %zu", cApp);
        swprintf_s(labels[2], L"文件夹 %zu", cFolder);
        swprintf_s(labels[3], L"文档 %zu", cDoc);

        float fx = head.left + 174.0f;
        const float fy = head.top + 15.0f;
        const float fw[4] = {74.0f, 74.0f, 88.0f, 74.0f};
        for (int i = 0; i < 4; ++i) {
            const D2D1_RECT_F pill = D2D1::RectF(fx, fy, fx + fw[i], fy + 28.0f);
            const bool active = (static_cast<int>(activeFilter_) == i);
            const bool hov = (hoverKind_ == HitKind::FilterTab && hoverIndex_ == i);
            if (active) {
                brush_->SetColor(Rgba(0, 122, 255, isDark_ ? 0.28f : 0.14f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 14.0f, 14.0f), brush_.Get());
                brush_->SetColor(isDark_ ? Rgba(147, 197, 253) : Rgba(0, 102, 220));
            } else {
                brush_->SetColor(hov ? (isDark_ ? Rgba(255, 255, 255, 0.11f) : Rgba(15, 23, 42, 0.06f))
                                     : (isDark_ ? Rgba(255, 255, 255, 0.05f) : Rgba(15, 23, 42, 0.035f)));
                rt->FillRoundedRectangle(D2D1::RoundedRect(pill, 14.0f, 14.0f), brush_.Get());
                brush_->SetColor(muted);
            }
            rt->DrawTextW(labels[i], static_cast<UINT32>(wcslen(labels[i])), fontPill_.Get(), pill, brush_.Get());
            hits_.push_back({HitKind::FilterTab, pill, i});
            fx += fw[i] + 8.0f;
        }

        // Right-side actions: 一键收纳 / 全部还原 / ×
        const D2D1_RECT_F closeRc = D2D1::RectF(head.right - 44.0f, head.top + 16.0f, head.right - 18.0f, head.top + 42.0f);
        if (hoverKind_ == HitKind::BtnClose) {
            brush_->SetColor(Rgba(255, 59, 48, isDark_ ? 0.24f : 0.14f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(closeRc, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(Rgba(220, 38, 38));
        } else {
            brush_->SetColor(muted);
        }
        rt->DrawTextW(L"×", 1, fontClose_.Get(), closeRc, brush_.Get());
        hits_.push_back({HitKind::BtnClose, closeRc, 0});

        const D2D1_RECT_F btnRestore = D2D1::RectF(closeRc.left - 84.0f, head.top + 14.0f, closeRc.left - 10.0f, head.top + 44.0f);
        const bool rHov = (hoverKind_ == HitKind::BtnRestoreAll);
        brush_->SetColor(rHov ? (isDark_ ? Rgba(255, 255, 255, 0.18f) : Rgba(15, 23, 42, 0.11f))
                              : (isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.06f)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(btnRestore, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(fg);
        const wchar_t* rTxt = L"全部还原";
        rt->DrawTextW(rTxt, static_cast<UINT32>(wcslen(rTxt)), fontBtn_.Get(), btnRestore, brush_.Get());
        hits_.push_back({HitKind::BtnRestoreAll, btnRestore, 0});

        const D2D1_RECT_F btnOrg = D2D1::RectF(btnRestore.left - 86.0f, head.top + 14.0f, btnRestore.left - 10.0f, head.top + 44.0f);
        const bool oHov = (hoverKind_ == HitKind::BtnOrganize);
        brush_->SetColor(oHov ? Rgba(0, 110, 235) : Rgba(0, 122, 255));
        rt->FillRoundedRectangle(D2D1::RoundedRect(btnOrg, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.98f));
        const wchar_t* oTxt = L"一键收纳";
        rt->DrawTextW(oTxt, static_cast<UINT32>(wcslen(oTxt)), fontBtn_.Get(), btnOrg, brush_.Get());
        hits_.push_back({HitKind::BtnOrganize, btnOrg, 0});

        // Spacious 6-column Launchpad grid viewport
        const D2D1_RECT_F gridClip = D2D1::RectF(win.left + 20.0f, head.bottom + 14.0f, win.right - 20.0f, win.bottom - 38.0f);
        if (filtered_.empty()) {
            const wchar_t* emptyTxt = L"当前分类为空 · 点击右上角「一键收纳」整理桌面（含公共桌面），或将图标拖入收纳箱";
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
                const bool isDragged = (draggingTile_ && pressTileIdx_ == static_cast<int>(i));
                if (hov && !isDragged) {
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

            // Subtle scrollbar thumb when content exceeds viewport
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

        // Bottom hint bar
        const wchar_t* footHint = L"左键打开 · 右键固定到 Dock 或还原 · 直接拖出图标可移至 Dock 栏或桌面松手位置";
        brush_->SetColor(muted);
        rt->DrawTextW(footHint, static_cast<UINT32>(wcslen(footHint)), fontHint_.Get(),
                      D2D1::RectF(win.left + 20.0f, win.bottom - 30.0f, win.right - 20.0f, win.bottom - 8.0f), brush_.Get());

        rt->PopLayer();
    }

    // Outer specular & crisp hairline
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.14f) : Rgba(255, 255, 255, 0.88f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(win.left + 0.8f, win.top + 0.8f, win.right - 0.8f, win.bottom - 0.8f), kWinRadius - 0.8f, kWinRadius - 0.8f), brush_.Get(), 1.0f);
    brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(win, kWinRadius, kWinRadius), brush_.Get(), 0.9f);

    surface_.EndDrawAndPresent(updateWindow);
}

} // namespace dg
