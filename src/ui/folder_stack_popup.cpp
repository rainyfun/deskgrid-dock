#include "ui/folder_stack_popup.h"

#include <shellapi.h>

#include <algorithm>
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
    if (s.size() > n && s.compare(s.size() - n, n, suf) == 0) {
        s.resize(s.size() - n);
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
        for (const auto& org : DesktopOrganizer::Instance().Entries()) {
            if (org.category != OrganizeCategory::Folder && org.category != OrganizeCategory::Document) {
                continue;
            }
            const std::wstring effectivePath = IconLoader::ResolveExistingOrFallbackPath(org.archivedPath);
            const std::wstring resolvedDir = ResolveDirFromPath(effectivePath);
            const bool isDir = (org.category == OrganizeCategory::Folder) || !resolvedDir.empty();
            const std::wstring key = ToLowerW(!resolvedDir.empty() ? resolvedDir : effectivePath);
            if (!seen.insert(key).second) continue;

            StackEntry e;
            e.name = StripShortcutSuffix(org.displayName);
            e.fullPath = effectivePath;
            e.openDirPath = resolvedDir;
            e.isDir = isDir;
            e.kind = ClassifyPath(isDir ? e.name : effectivePath, isDir);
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
                const std::wstring key = ToLowerW(!resolvedDir.empty() ? resolvedDir : effectivePath);
                if (!seen.insert(key).second) continue;

                StackEntry e;
                e.name = StripShortcutSuffix(pin.name);
                e.fullPath = effectivePath;
                e.openDirPath = resolvedDir;
                e.isDir = isDir;
                e.kind = ClassifyPath(isDir ? e.name : effectivePath, isDir);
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

void FolderStackPopup::Hide() {
    if (!created_ || !visible_) return;
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
    hoverId_.clear();
    hoverIndex_ = -1;
}

void FolderStackPopup::Destroy() {
    visible_ = false;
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
    hubFileCount_ = 6;
    navStack_ = {{L"", L"文件夹", true}};
    entries_ = {
        {L"Development", L"", L"", L"文件夹", L"今天 00:45", FileKind::Folder, true, 10, "", ""},
        {L"设计素材包", L"", L"", L"文件夹", L"今天 00:30", FileKind::Folder, true, 9, "", ""},
        {L"Q4 复盘报告终版.pdf", L"", L"", L"2.4 MB", L"今天 00:20", FileKind::Pdf, false, 8, "", ""},
        {L"DeskGrid-Setup.zip", L"", L"", L"8.6 MB", L"昨天", FileKind::Archive, false, 7, "", ""},
        {L"财务预算表_2027.xlsx", L"", L"", L"412 KB", L"昨天", FileKind::Sheet, false, 6, "", ""},
        {L"接口设计规范.docx", L"", L"", L"186 KB", L"昨天", FileKind::Doc, false, 5, "", ""},
        {L"会议白板截图.png", L"", L"", L"1.3 MB", L"12-24", FileKind::Image, false, 4, "", ""},
        {L"开发日志汇总.md", L"", L"", L"28 KB", L"12-23", FileKind::Code, false, 3, "", ""},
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

void FolderStackPopup::ShowItemContextMenu(size_t idx, POINT screenPt) {
    if (idx >= entries_.size() || !surface_.Handle()) return;
    const StackEntry item = entries_[idx];

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    constexpr UINT kCmdOpen = 1;
    constexpr UINT kCmdLocate = 2;
    constexpr UINT kCmdRestore = 3;
    constexpr UINT kCmdRemove = 4;

    AppendMenuW(menu, MF_STRING, kCmdOpen, item.isDir ? L"浏览文件夹" : L"打开文件");
    AppendMenuW(menu, MF_STRING, kCmdLocate, L"在资源管理器中定位");
    if (!item.organizerEntryId.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdRestore, L"还原到桌面");
    } else if (!item.pinnedItemId.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdRemove, L"从文件夹中移出");
    }

    menuOpen_ = true;
    SetForegroundWindow(surface_.Handle());
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, surface_.Handle(), nullptr);
    PostMessageW(surface_.Handle(), WM_NULL, 0, 0);
    DestroyMenu(menu);
    menuOpen_ = false;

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
    }
}

LRESULT FolderStackPopup::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && visible_ && !previewMode_ && !menuOpen_) {
                Hide();
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            if (wParam == VK_BACK && navStack_.size() > 1) {
                navStack_.pop_back();
                LoadCurrentDirectory();
                PositionWindow(lastAnchorPx_, scale);
                Render(true);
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
        case WM_LBUTTONUP: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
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
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void FolderStackPopup::DrawFileKindIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, FileKind kind) {
    const float w = rc.right - rc.left;
    const float h = rc.bottom - rc.top;
    const float cx = (rc.left + rc.right) * 0.5f;
    const float cy = (rc.top + rc.bottom) * 0.5f;

    if (kind == FileKind::Folder) {
        // Classic normal macOS soft sky-to-azure blue folder (no purple/electric tint!)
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

    D2D1_COLOR_F c0 = Rgba(56, 189, 248), c1 = Rgba(2, 132, 199);
    const wchar_t* tag = nullptr;
    switch (kind) {
        case FileKind::Pdf:     c0 = Rgba(248, 113, 113); c1 = Rgba(220, 38, 38);  tag = L"PDF"; break;
        case FileKind::Doc:     c0 = Rgba(96, 165, 250);  c1 = Rgba(37, 99, 235);  break;
        case FileKind::Sheet:   c0 = Rgba(52, 211, 153);  c1 = Rgba(5, 150, 105);  break;
        case FileKind::Slide:   c0 = Rgba(251, 146, 60);  c1 = Rgba(234, 88, 12);  break;
        case FileKind::Image:   c0 = Rgba(192, 132, 252); c1 = Rgba(124, 58, 237); break;
        case FileKind::Archive: c0 = Rgba(148, 163, 184); c1 = Rgba(71, 85, 105);  tag = L"ZIP"; break;
        case FileKind::Code:    c0 = Rgba(56, 189, 248);  c1 = Rgba(2, 132, 199);  break;
        case FileKind::Media:   c0 = Rgba(244, 114, 182); c1 = Rgba(219, 39, 119); break;
        default:                c0 = Rgba(148, 163, 184); c1 = Rgba(100, 116, 139); break;
    }

    const D2D1_RECT_F doc = (kind == FileKind::Image)
        ? D2D1::RectF(rc.left + w * 0.08f, rc.top + h * 0.14f, rc.right - w * 0.08f, rc.bottom - h * 0.14f)
        : D2D1::RectF(rc.left + w * 0.16f, rc.top + h * 0.08f, rc.right - w * 0.16f, rc.bottom - h * 0.08f);
    FillGradRect(rt, doc, w * 0.12f, c0, c1);

    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.94f));
    if (tag && w >= 28.0f) {
        rt->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), fontIconTag_.Get(), doc, brush_.Get());
    } else if (kind == FileKind::Image) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(doc.left + (doc.right - doc.left) * 0.30f, doc.top + (doc.bottom - doc.top) * 0.32f), w * 0.08f, w * 0.08f), brush_.Get());
        rt->DrawLine(D2D1::Point2F(doc.left + w * 0.12f, doc.bottom - h * 0.18f), D2D1::Point2F(cx - w * 0.04f, cy + h * 0.02f), brush_.Get(), 1.8f);
        rt->DrawLine(D2D1::Point2F(cx - w * 0.04f, cy + h * 0.02f), D2D1::Point2F(doc.right - w * 0.14f, doc.bottom - h * 0.18f), brush_.Get(), 1.8f);
    } else if (kind == FileKind::Sheet) {
        const D2D1_RECT_F g = D2D1::RectF(cx - w * 0.18f, cy - h * 0.18f, cx + w * 0.18f, cy + h * 0.18f);
        rt->DrawRectangle(g, brush_.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(g.left, cy), D2D1::Point2F(g.right, cy), brush_.Get(), 1.1f);
        rt->DrawLine(D2D1::Point2F(cx, g.top), D2D1::Point2F(cx, g.bottom), brush_.Get(), 1.1f);
    } else if (kind == FileKind::Media) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), w * 0.18f, w * 0.18f), brush_.Get(), 1.5f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 1.0f, cy), w * 0.06f, w * 0.06f), brush_.Get());
    } else {
        rt->DrawLine(D2D1::Point2F(cx - w * 0.16f, cy - h * 0.10f), D2D1::Point2F(cx + w * 0.16f, cy - h * 0.10f), brush_.Get(), 1.6f);
        rt->DrawLine(D2D1::Point2F(cx - w * 0.16f, cy + h * 0.02f), D2D1::Point2F(cx + w * 0.12f, cy + h * 0.02f), brush_.Get(), 1.6f);
        rt->DrawLine(D2D1::Point2F(cx - w * 0.16f, cy + h * 0.14f), D2D1::Point2F(cx + w * 0.04f, cy + h * 0.14f), brush_.Get(), 1.6f);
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
                      D2D1::RectF(tx, hdr.top, hdr.right - 190.0f, hdr.bottom), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        wchar_t cntBuf[32]{};
        swprintf_s(cntBuf, L"%zu 项", entries_.size());
        const D2D1_RECT_F badgeRc = D2D1::RectF(hdr.right - 182.0f, hdr.top + 13.0f, hdr.right - 134.0f, hdr.top + 33.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(15, 23, 42, 0.06f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 10.0f, 10.0f), brush_.Get());
        brush_->SetColor(muted);
        rt->DrawTextW(cntBuf, static_cast<UINT32>(wcslen(cntBuf)), fontBadge_.Get(), badgeRc, brush_.Get());

        // Sort toggle pill
        const D2D1_RECT_F sortRc = D2D1::RectF(hdr.right - 126.0f, hdr.top + 11.0f, hdr.right - 72.0f, hdr.top + 35.0f);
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
        const D2D1_RECT_F segBg = D2D1::RectF(hdr.right - 64.0f, hdr.top + 11.0f, hdr.right - 14.0f, hdr.top + 35.0f);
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
                if (hov) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.24f : 0.12f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), brush_.Get());
                }
                DrawFileKindIcon(rt, D2D1::RectF(row.left + 6.0f, row.top + 5.0f, row.left + 30.0f, row.bottom - 5.0f), entries_[i].kind);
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
                if (hov) {
                    brush_->SetColor(AccentBlue(isDark_ ? 0.24f : 0.12f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(cell, 12.0f, 12.0f), brush_.Get());
                }
                const float icSz = 40.0f;
                const float icL = (cell.left + cell.right - icSz) * 0.5f;
                DrawFileKindIcon(rt, D2D1::RectF(icL, cell.top + 6.0f, icL + icSz, cell.top + 6.0f + icSz), entries_[i].kind);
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

        rt->PopLayer();
    }

    // Specular & hairline borders
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.92f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.8f, card.top + 0.8f, card.right - 0.8f, card.bottom - 0.8f), kRadius - 0.8f, kRadius - 0.8f), brush_.Get(), 1.0f);
    brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.42f) : Rgba(15, 23, 42, 0.08f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(card, kRadius, kRadius), brush_.Get(), 0.9f);

    surface_.EndDrawAndPresent(updateWindow);
}

} // namespace dg
