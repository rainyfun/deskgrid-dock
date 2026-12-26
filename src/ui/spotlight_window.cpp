#include "ui/spotlight_window.h"

#include <ShlObj.h>
#include <imm.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <unordered_set>

#include "sys/app_launcher.h"
#include "sys/desktop_organizer.h"
#include "sys/file_index.h"
#include "sys/icon_loader.h"
#include "sys/system_status.h"

using Microsoft::WRL::ComPtr;

namespace dg {

namespace {

inline D2D1_COLOR_F Rgba(int r, int g, int b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

bool LooksLikeUrl(const std::wstring& trimmedRaw, const std::wstring& trimmedLower, std::wstring& outFullUrl) {
    if (trimmedRaw.empty() || trimmedRaw.find_first_of(L" \t\r\n\\") != std::wstring::npos) {
        return false;
    }
    if (trimmedLower.rfind(L"http://", 0) == 0 || trimmedLower.rfind(L"https://", 0) == 0) {
        outFullUrl = trimmedRaw;
        return trimmedRaw.size() > 8;
    }
    if (trimmedLower == L"localhost" ||
        trimmedLower.rfind(L"localhost:", 0) == 0 ||
        trimmedLower.rfind(L"localhost/", 0) == 0 ||
        trimmedLower == L"127.0.0.1" ||
        trimmedLower.rfind(L"127.0.0.1:", 0) == 0 ||
        trimmedLower.rfind(L"127.0.0.1/", 0) == 0) {
        outFullUrl = L"http://" + trimmedRaw;
        return true;
    }
    const size_t slashPos = trimmedLower.find(L'/');
    const std::wstring hostPort = (slashPos == std::wstring::npos) ? trimmedLower : trimmedLower.substr(0, slashPos);
    const size_t colonPos = hostPort.find(L':');
    const std::wstring host = (colonPos == std::wstring::npos) ? hostPort : hostPort.substr(0, colonPos);
    const size_t dotPos = host.rfind(L'.');
    if (dotPos == std::wstring::npos || dotPos == 0 || dotPos + 1 >= host.size()) {
        return false;
    }
    const std::wstring tld = host.substr(dotPos);
    static const wchar_t* kTlds[] = {
        L".com", L".cn", L".net", L".org", L".io", L".dev", L".ai", L".gov", L".edu",
        L".cc", L".tv", L".me", L".app", L".gg", L".xyz", L".top", L".co", L".jp",
        L".uk", L".hk", L".tw", L".info", L".vip",
    };
    for (const wchar_t* t : kTlds) {
        if (tld == t) {
            outFullUrl = L"https://" + trimmedRaw;
            return true;
        }
    }
    return false;
}

std::wstring UrlEncodeUtf8W(const std::wstring& text) {
    const std::string utf8 = AppLauncher::WideToUtf8(text);
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 2);
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else if (c == ' ') {
            out.append(L"%20");
        } else {
            out.push_back(L'%');
            out.push_back(static_cast<wchar_t>(kHex[(c >> 4) & 0x0F]));
            out.push_back(static_cast<wchar_t>(kHex[c & 0x0F]));
        }
    }
    return out;
}

void TriggerSystemSleep() {
    HMODULE hPowr = LoadLibraryW(L"PowrProf.dll");
    if (!hPowr) return;
    using SetSuspendStateFn = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
    auto fn = reinterpret_cast<SetSuspendStateFn>(GetProcAddress(hPowr, "SetSuspendState"));
    if (fn) {
        fn(FALSE, FALSE, FALSE);
    }
    FreeLibrary(hPowr);
}

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::wstring FormatFileSize(uintmax_t bytes) {
    wchar_t buf[64]{};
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

// Safe recursive-descent arithmetic evaluator (+, -, *, /, %, parentheses, decimals)
struct MathParser {
    const std::string& s;
    size_t pos = 0;
    bool ok = true;
    bool hasOp = false;

    void SkipWs() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
    }

    double ParseExpr() {
        double v = ParseTerm();
        while (ok) {
            SkipWs();
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
                hasOp = true;
                const char op = s[pos++];
                const double rhs = ParseTerm();
                v = (op == '+') ? (v + rhs) : (v - rhs);
            } else {
                break;
            }
        }
        return v;
    }

    double ParseTerm() {
        double v = ParseFactor();
        while (ok) {
            SkipWs();
            if (pos < s.size() && (s[pos] == '*' || s[pos] == '/' || s[pos] == '%')) {
                hasOp = true;
                const char op = s[pos++];
                const double rhs = ParseFactor();
                if (op == '*') v *= rhs;
                else if (op == '/') {
                    if (std::abs(rhs) < 1e-15) { ok = false; return 0.0; }
                    v /= rhs;
                } else {
                    if (std::abs(rhs) < 1e-15) { ok = false; return 0.0; }
                    v = std::fmod(v, rhs);
                }
            } else {
                break;
            }
        }
        return v;
    }

    double ParseFactor() {
        SkipWs();
        if (pos >= s.size()) { ok = false; return 0.0; }
        if (s[pos] == '+') { ++pos; return ParseFactor(); }
        if (s[pos] == '-') { ++pos; return -ParseFactor(); }
        if (s[pos] == '(') {
            ++pos;
            const double v = ParseExpr();
            SkipWs();
            if (pos >= s.size() || s[pos] != ')') { ok = false; return 0.0; }
            ++pos;
            return v;
        }
        const size_t start = pos;
        bool dot = false;
        while (pos < s.size() && (isdigit(static_cast<unsigned char>(s[pos])) || (!dot && s[pos] == '.'))) {
            if (s[pos] == '.') dot = true;
            ++pos;
        }
        if (pos == start) { ok = false; return 0.0; }
        return std::strtod(s.substr(start, pos - start).c_str(), nullptr);
    }
};

bool TryEvalMath(const std::wstring& raw, std::wstring& outExpr, std::wstring& outVal) {
    std::string ascii;
    for (wchar_t ch : raw) {
        if (ch == L'×') ascii.push_back('*');
        else if (ch == L'÷') ascii.push_back('/');
        else if (ch == L'，' || ch == L',') continue;
        else if (ch < 128) ascii.push_back(static_cast<char>(ch));
        else return false;
    }
    while (!ascii.empty() && (ascii.front() == ' ' || ascii.front() == '\t')) ascii.erase(ascii.begin());
    while (!ascii.empty() && (ascii.back() == ' ' || ascii.back() == '\t')) ascii.pop_back();
    if (ascii.empty()) return false;

    MathParser p{ascii};
    const double val = p.ParseExpr();
    p.SkipWs();
    if (!p.ok || !p.hasOp || p.pos != ascii.size() || !std::isfinite(val)) return false;

    wchar_t buf[64]{};
    if (std::abs(val) >= 1e12) {
        swprintf_s(buf, L"%.4g", val);
    } else if (std::abs(val - std::round(val)) < 1e-9) {
        swprintf_s(buf, L"%.0f", std::round(val));
    } else {
        swprintf_s(buf, L"%.6f", val);
        std::wstring trimmed(buf);
        while (!trimmed.empty() && trimmed.back() == L'0') trimmed.pop_back();
        if (!trimmed.empty() && trimmed.back() == L'.') trimmed.pop_back();
        outExpr = AppLauncher::Utf8ToWide(ascii);
        outVal = trimmed;
        return true;
    }
    outExpr = AppLauncher::Utf8ToWide(ascii);
    outVal = buf;
    return true;
}

std::wstring GetKnownDir(REFKNOWNFOLDERID fid) {
    PWSTR p = nullptr;
    std::wstring res;
    if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
        res = p;
        CoTaskMemFree(p);
    }
    return res;
}

std::wstring StripExtIfLnk(const std::filesystem::path& p) {
    const std::wstring ext = ToLowerW(p.extension().wstring());
    if (ext == L".lnk" || ext == L".url") {
        return p.stem().wstring();
    }
    return p.filename().wstring();
}

} // namespace

SpotlightWindow::SpotlightWindow(D2DContext& ctx)
    : ctx_(ctx) {}

SpotlightWindow::~SpotlightWindow() {
    Destroy();
}

LRESULT CALLBACK SpotlightWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SpotlightWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SpotlightWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SpotlightWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void SpotlightWindow::EnsureResources() {
    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    IDWriteFactory* dw = ctx_.DWriteFactory();
    if (!rt || !dw) return;
    if (!brush_) rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush_);

    auto mk = [&](ComPtr<IDWriteTextFormat>& out, float sz, DWRITE_FONT_WEIGHT w,
                  DWRITE_TEXT_ALIGNMENT ha = DWRITE_TEXT_ALIGNMENT_LEADING,
                  bool ellipsis = true) {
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
    mk(fontSearch_, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    mk(fontSection_, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fontTitle_, 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fontSub_, 11.0f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fontBadge_, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    mk(fontBadgeCenter_, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    mk(fontCalcExpr_, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
    mk(fontCalcVal_, 25.0f, DWRITE_FONT_WEIGHT_BOLD);
    mk(fontFooter_, 11.0f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fontKbd_, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    mk(fontEmptyTitle_, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    mk(fontPaneTitle_, 13.5f, DWRITE_FONT_WEIGHT_BOLD);
    mk(fontChildName_, 12.5f, DWRITE_FONT_WEIGHT_MEDIUM);
    mk(fontChildSub_, 10.5f, DWRITE_FONT_WEIGHT_NORMAL);
}

void SpotlightWindow::ReleaseResources() {
    ClearIconCache();
    brush_.Reset();
    fontSearch_.Reset();
    fontSection_.Reset();
    fontTitle_.Reset();
    fontSub_.Reset();
    fontBadge_.Reset();
    fontBadgeCenter_.Reset();
    fontCalcExpr_.Reset();
    fontCalcVal_.Reset();
    fontFooter_.Reset();
    fontKbd_.Reset();
    fontEmptyTitle_.Reset();
    fontPaneTitle_.Reset();
    fontChildName_.Reset();
    fontChildSub_.Reset();
}

void SpotlightWindow::ClearIconCache() {
    iconCache_.clear();
}

void SpotlightWindow::PreloadVisibleIcons() {
    if (previewMode_ || preloadingIcons_ || !surface_.RenderTarget()) return;
    preloadingIcons_ = true;
    suppressDeactivate_ = true;
    const size_t limit = (std::min)(filteredIndices_.size(), size_t{12});
    for (size_t i = 0; i < limit; ++i) {
        const auto& it = ItemAtFiltered(static_cast<int>(i));
        if (it.kind == ItemKind::Action || it.kind == ItemKind::OrganizerGroup || it.path.empty()) continue;
        if (iconCache_.find(it.path) != iconCache_.end()) continue;
        try {
            GetOrLoadBitmap(it.path);
        } catch (...) {
            iconCache_.emplace(it.path, ComPtr<ID2D1Bitmap>{});
        }
    }
    preloadingIcons_ = false;
    suppressDeactivate_ = false;
}

ID2D1Bitmap* SpotlightWindow::GetOrLoadBitmap(const std::wstring& path) {
    if (previewMode_ || path.empty()) return nullptr;
    auto it = iconCache_.find(path);
    if (it != iconCache_.end()) return it->second.Get();

    ID2D1DCRenderTarget* rt = surface_.RenderTarget();
    if (!rt) return nullptr;
    const IconPixels px = IconLoader::LoadFromPath(path, 64);
    if (!px.HasVisiblePixels()) {
        iconCache_.emplace(path, ComPtr<ID2D1Bitmap>{});
        return nullptr;
    }
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(rt->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(px.width), static_cast<UINT32>(px.height)),
            px.bgra.data(),
            static_cast<UINT32>(px.width * 4),
            &props,
            &bmp)) && bmp) {
        ID2D1Bitmap* raw = bmp.Get();
        iconCache_.emplace(path, std::move(bmp));
        return raw;
    }
    iconCache_.emplace(path, ComPtr<ID2D1Bitmap>{});
    return nullptr;
}

void SpotlightWindow::RebuildCatalog() {
    catalog_.clear();
    std::unordered_set<std::wstring> seenPaths;

    auto addItem = [&](CatalogItem it) {
        const std::wstring key = !it.path.empty() ? ToLowerW(it.path) : (L"__act__" + ToLowerW(it.title));
        if (seenPaths.count(key)) return;
        seenPaths.insert(key);
        it.searchKeysLower = ToLowerW(it.title + L" " + it.subtitle + L" " + it.groupName + L" " + it.path + L" " + it.searchKeysLower);
        catalog_.push_back(std::move(it));
    };

    // 1. Dock pinned items
    if (callbacks_.getDockItems) {
        const auto dockItems = callbacks_.getDockItems();
        for (const auto& di : dockItems) {
            if (di.type == "organizer" || di.type == "settings" || di.type == "trash") continue;
            const std::wstring name = AppLauncher::Utf8ToWide(di.name);
            const std::wstring path = AppLauncher::Utf8ToWide(di.path);
            if (name.empty()) continue;
            std::error_code ec;
            const bool isDir = !path.empty() && std::filesystem::is_directory(path, ec);
            CatalogItem ci;
            ci.kind = isDir ? ItemKind::Folder : ItemKind::App;
            ci.title = name;
            ci.subtitle = path.empty() ? L"Dock 应用" : path;
            ci.path = path;
            ci.sectionLabel = "常用应用";
            addItem(std::move(ci));
        }
    }

    // 2. Organizer custom groups & archived entries
    auto& org = DesktopOrganizer::Instance();
    for (const auto& grpUtf8 : org.CustomGroups()) {
        const std::wstring grpW = AppLauncher::Utf8ToWide(grpUtf8);
        const size_t cnt = org.CountByCustomGroup(grpUtf8);
        CatalogItem ci;
        ci.kind = ItemKind::OrganizerGroup;
        ci.title = grpW;
        ci.groupName = grpW;
        ci.subtitle = L"桌面收纳箱分组 · " + std::to_wstring(cnt) + L" 项内容";
        ci.sectionLabel = "桌面收纳箱";
        ci.searchKeysLower = L"收纳箱 分组 organizer group";
        addItem(std::move(ci));
    }
    for (const auto& e : org.Entries()) {
        CatalogItem ci;
        if (e.category == OrganizeCategory::Folder) ci.kind = ItemKind::Folder;
        else if (e.category == OrganizeCategory::Document) ci.kind = ItemKind::Document;
        else ci.kind = ItemKind::App;
        ci.title = e.displayName;
        ci.path = e.archivedPath;
        ci.subtitle = e.customGroup.empty()
            ? (L"桌面收纳箱 · " + e.archivedPath)
            : (L"收纳箱[" + AppLauncher::Utf8ToWide(e.customGroup) + L"] · " + e.archivedPath);
        ci.sectionLabel = "桌面收纳箱";
        ci.searchKeysLower = L"收纳箱";
        addItem(std::move(ci));
    }

    // 3. Scan User/Public Desktop (folders & files so user can preview folder contents!)
    const std::filesystem::path desktopDirs[2] = {
        DesktopOrganizer::UserDesktopDir(),
        DesktopOrganizer::PublicDesktopDir(),
    };
    for (const auto& d : desktopDirs) {
        std::error_code ec;
        if (d.empty() || !std::filesystem::exists(d, ec)) continue;
        int count = 0;
        for (const auto& ent : std::filesystem::directory_iterator(d, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (count++ >= 120) break;
            const std::wstring fname = ent.path().filename().wstring();
            if (fname.empty() || fname[0] == L'.') continue;
            if (ToLowerW(fname) == L"desktop.ini") continue;
            const bool isDir = ent.is_directory(ec);
            CatalogItem ci;
            ci.title = StripExtIfLnk(ent.path());
            ci.path = ent.path().wstring();
            if (isDir) {
                ci.kind = ItemKind::Folder;
                ci.subtitle = L"桌面文件夹 · " + ci.path;
                ci.sectionLabel = "文件夹与文档";
                ci.searchKeysLower = L"文件夹 folder 目录";
            } else {
                const std::wstring ext = ToLowerW(ent.path().extension().wstring());
                if (ext == L".lnk" || ext == L".url" || ext == L".exe") {
                    ci.kind = ItemKind::App;
                    ci.subtitle = ci.path;
                    ci.sectionLabel = "常用应用";
                } else {
                    ci.kind = ItemKind::Document;
                    ci.subtitle = L"桌面文件 · " + ci.path;
                    ci.sectionLabel = "文件夹与文档";
                }
            }
            addItem(std::move(ci));
        }
    }

    // 4. Common system folders & Start Menu apps
    const std::wstring docsDir = GetKnownDir(FOLDERID_Documents);
    if (!docsDir.empty()) {
        addItem({ItemKind::Folder, ActionId::None, L"文档", docsDir, docsDir, L"", L"documents 文件夹 目录", "文件夹与文档"});
    }
    const std::wstring dlDir = GetKnownDir(FOLDERID_Downloads);
    if (!dlDir.empty()) {
        addItem({ItemKind::Folder, ActionId::None, L"下载", dlDir, dlDir, L"", L"downloads 文件夹 目录", "文件夹与文档"});
    }
    const std::wstring deskDir = DesktopOrganizer::UserDesktopDir().wstring();
    if (!deskDir.empty()) {
        addItem({ItemKind::Folder, ActionId::None, L"桌面", deskDir, deskDir, L"", L"desktop 文件夹 目录", "文件夹与文档"});
    }

    const std::wstring startDirs[2] = {
        GetKnownDir(FOLDERID_Programs),
        GetKnownDir(FOLDERID_CommonPrograms),
    };
    for (const auto& sd : startDirs) {
        std::error_code ec;
        if (sd.empty() || !std::filesystem::exists(sd, ec)) continue;
        int count = 0;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 sd, std::filesystem::directory_options::skip_permission_denied, ec);
             it != std::filesystem::recursive_directory_iterator() && count < 220;
             it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it.depth() > 3) { it.disable_recursion_pending(); continue; }
            if (it->is_directory(ec)) continue;
            const std::wstring ext = ToLowerW(it->path().extension().wstring());
            if (ext != L".lnk") continue;
            const std::wstring stem = it->path().stem().wstring();
            const std::wstring stemLo = ToLowerW(stem);
            if (stemLo.find(L"uninstall") != std::wstring::npos ||
                stemLo.find(L"卸载") != std::wstring::npos ||
                stemLo.find(L"readme") != std::wstring::npos) {
                continue;
            }
            ++count;
            CatalogItem ci;
            ci.kind = ItemKind::App;
            ci.title = stem;
            ci.path = it->path().wstring();
            ci.subtitle = ci.path;
            ci.sectionLabel = "应用程序";
            addItem(std::move(ci));
        }
    }

    // 5. Built-in Quick Actions
    addItem({ItemKind::Action, ActionId::OpenSettings, L"打开 DeskGrid 设置", L"打开原生设置中心", L"", L"", L"settings 设置 deskgrid 偏好", "快捷操作"});
    addItem({ItemKind::Action, ActionId::ToggleTheme, L"切换浅色 / 深色主题", L"同步切换顶栏、Dock 与小组件外观", L"", L"", L"theme dark light 主题 深色 浅色", "快捷操作"});
    addItem({ItemKind::Action, ActionId::ResetWidgets, L"重置桌面小组件位置", L"自动避开桌面图标并恢复默认对齐", L"", L"", L"widget 小组件 卡片 重置", "快捷操作"});
    addItem({ItemKind::Action, ActionId::OpenOrganizer, L"打开桌面收纳箱", L"浏览与管理已收纳的分组和应用", L"", L"", L"organizer 收纳箱", "快捷操作"});
    addItem({ItemKind::Action, ActionId::LockScreen, L"锁定屏幕", L"立即锁定当前 Windows 会话", L"", L"", L"lock 锁屏 锁定", "快捷操作"});
    addItem({ItemKind::Action, ActionId::EmptyTrash, L"清空回收站", L"弹出确认框后清理回收站", L"", L"", L"trash 回收站 清空", "快捷操作"});
    addItem({ItemKind::Action, ActionId::SleepSystem, L"睡眠 / 待机", L"让电脑立即进入低功耗睡眠状态", L"", L"", L"sleep suspend 睡眠 待机 休眠", "快捷操作"});
    addItem({ItemKind::Action, ActionId::RestartSystem, L"重启电脑", L"确认后立即重新启动 Windows", L"", L"", L"restart reboot 重启 重新启动", "快捷操作"});
    addItem({ItemKind::Action, ActionId::ShutdownSystem, L"关闭电脑 / 关机", L"确认后立即关闭计算机", L"", L"", L"shutdown poweroff 关机 电源", "快捷操作"});
    addItem({ItemKind::Action, ActionId::OpenTaskManager, L"任务管理器", L"查看进程、CPU 与内存占用", L"", L"", L"taskmgr task manager 任务管理器 进程 cpu 内存", "快捷操作"});
    addItem({ItemKind::Action, ActionId::OpenControlPanel, L"控制面板", L"打开传统 Windows 控制面板", L"", L"", L"control panel 控制面板", "快捷操作"});
    addItem({ItemKind::Action, ActionId::OpenWinSettings, L"Windows 系统设置", L"打开系统显示、网络与蓝牙设置", L"", L"", L"win settings ms-settings 系统设置 控制中心", "快捷操作"});
    addItem({ItemKind::Action, ActionId::ToggleMute, L"静音 / 取消静音", L"一键切换当前系统音频静音状态", L"", L"", L"mute audio volume 静音 声音 音量", "快捷操作"});
}

void SpotlightWindow::RefreshFiltered() {
    hasCalc_ = TryEvalMath(query_, calcExpr_, calcValue_);
    filteredIndices_.clear();
    dynamicItems_.clear();
    size_t rStart = 0, rEnd = query_.size();
    while (rStart < rEnd && query_[rStart] == L' ') ++rStart;
    while (rEnd > rStart && query_[rEnd - 1] == L' ') --rEnd;
    const std::wstring rawTrimmed = query_.substr(rStart, rEnd - rStart);
    const std::wstring qt = ToLowerW(rawTrimmed);

    if (qt.empty()) {
        // Pure search-bar-only default state: zero clutter!
        hasCalc_ = false;
        splitActive_ = false;
        focusRightPane_ = false;
        activeIdx_ = 0;
        scrollLeft_ = 0.0f;
        UpdateFolderChildrenForActive();
        return;
    }

    std::wstring normalizedUrl;
    const bool isUrl = LooksLikeUrl(rawTrimmed, qt, normalizedUrl);
    if (isUrl) {
        hasCalc_ = false;
    }

    struct Scored { int enc; int tier; int score; };
    std::vector<Scored> matches;
    std::unordered_set<std::wstring> seen;

    if (isUrl) {
        CatalogItem urlItem;
        urlItem.kind = ItemKind::Action;
        urlItem.action = ActionId::OpenUrl;
        urlItem.title = L"打开网址：" + rawTrimmed;
        urlItem.subtitle = normalizedUrl;
        urlItem.path = normalizedUrl;
        urlItem.sectionLabel = "网址直达";
        const int enc = -static_cast<int>(dynamicItems_.size()) - 1;
        dynamicItems_.push_back(std::move(urlItem));
        matches.push_back({enc, -1, 999});
    }

    auto tierOf = [](ItemKind k) -> int {
        switch (k) {
            case ItemKind::App:            return 0; // 应用
            case ItemKind::Folder:
            case ItemKind::OrganizerGroup: return 1; // 文件夹
            case ItemKind::Document:       return 2; // 文件
            case ItemKind::Action:         return 3; // 快捷操作 (always after 3 tiers)
        }
        return 2;
    };

    auto labelOfTier = [](int tier) -> const char* {
        switch (tier) {
            case 0:  return "应用";
            case 1:  return "文件夹";
            case 2:  return "文件";
            default: return "快捷操作";
        }
    };

    // 1. Fast in-memory catalog (Dock items, Desktop/Start Menu shortcuts, Organizer groups, Quick Actions)
    for (int i = 0; i < static_cast<int>(catalog_.size()); ++i) {
        const auto& it = catalog_[static_cast<size_t>(i)];
        const std::wstring titleLo = ToLowerW(it.title);
        int score = 0;
        if (titleLo == qt) score = 120;
        else if (titleLo.rfind(qt, 0) == 0) score = 100;
        else if (titleLo.find(qt) != std::wstring::npos) score = 80;
        else if (it.searchKeysLower.find(qt) != std::wstring::npos) score = 42;
        else continue;

        const int tier = tierOf(it.kind);
        if (tier == 0) {
            // Boost primary App shortcuts (Dock/Desktop/Start Menu) so main App is always #1
            score += (it.sectionLabel == "常用应用") ? 30 : 22;
        } else if (tier == 1) {
            score += 8;
        }
        const std::wstring key = !it.path.empty() ? ToLowerW(it.path) : (L"__act__" + titleLo);
        if (seen.insert(key).second) {
            matches.push_back({i, tier, score});
        }
    }

    // 2. Everything-style background disk index search (files & folders across all fixed drives!)
    const auto fileHits = FileIndex::Instance().Search(qt, 64);
    for (const auto& fh : fileHits) {
        const std::wstring key = ToLowerW(fh.fullPath);
        if (!seen.insert(key).second) continue;
        CatalogItem ci;
        const std::wstring ext = fh.isDir ? L"" : ToLowerW(std::filesystem::path(fh.fullPath).extension().wstring());
        if (fh.isDir) {
            ci.kind = ItemKind::Folder;
            ci.sectionLabel = "文件夹";
        } else if (ext == L".exe" || ext == L".lnk" || ext == L".url") {
            ci.kind = ItemKind::App;
            ci.sectionLabel = "应用";
        } else {
            ci.kind = ItemKind::Document;
            ci.sectionLabel = "文件";
        }
        ci.title = fh.name;
        ci.path = fh.fullPath;
        ci.subtitle = fh.fullPath;
        const int tier = tierOf(ci.kind);
        const int enc = -static_cast<int>(dynamicItems_.size()) - 1;
        dynamicItems_.push_back(std::move(ci));
        matches.push_back({enc, tier, fh.score});
    }

    // Strict 3-tier ordering: 应用 (0) -> 文件夹 (1) -> 文件 (2) -> 快捷操作 (3)
    std::sort(matches.begin(), matches.end(), [](const Scored& a, const Scored& b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.score != b.score) return a.score > b.score;
        return a.enc > b.enc;
    });

    int tierCounts[4] = {0, 0, 0, 0};
    const int tierCaps[4] = {8, 8, 12, 4};
    for (const auto& m : matches) {
        if (m.tier >= 0 && m.tier < 4 && tierCounts[m.tier] >= tierCaps[m.tier]) continue;
        if (m.tier == 0 && m.enc >= 0) {
            catalog_[static_cast<size_t>(m.enc)].sectionLabel = labelOfTier(0);
        } else if (m.enc >= 0) {
            catalog_[static_cast<size_t>(m.enc)].sectionLabel = labelOfTier(m.tier);
        }
        filteredIndices_.push_back(m.enc);
        if (m.tier >= 0 && m.tier < 4) ++tierCounts[m.tier];
        if (filteredIndices_.size() >= 30) break;
    }

    if (!hasCalc_ && !isUrl) {
        CatalogItem webItem;
        webItem.kind = ItemKind::Action;
        webItem.action = ActionId::WebSearch;
        webItem.title = L"网页搜索：" + rawTrimmed;
        webItem.subtitle = L"使用默认浏览器打开网页搜索";
        webItem.path = L"https://www.bing.com/search?q=" + UrlEncodeUtf8W(rawTrimmed);
        webItem.sectionLabel = "网页搜索";
        const int enc = -static_cast<int>(dynamicItems_.size()) - 1;
        dynamicItems_.push_back(std::move(webItem));
        filteredIndices_.push_back(enc);
    }

    activeIdx_ = 0;
    scrollLeft_ = 0.0f;
    focusRightPane_ = false;
    UpdateFolderChildrenForActive();
}

void SpotlightWindow::UpdateFolderChildrenForActive() {
    folderChildren_.clear();
    activeFolderPath_.clear();
    activeFolderTitle_.clear();
    childActiveIdx_ = 0;
    scrollRight_ = 0.0f;

    if (activeIdx_ < 0 || activeIdx_ >= static_cast<int>(filteredIndices_.size())) {
        splitActive_ = false;
        focusRightPane_ = false;
        return;
    }
    const auto& it = ItemAtFiltered(activeIdx_);
    if (it.kind != ItemKind::Folder && it.kind != ItemKind::OrganizerGroup) {
        splitActive_ = false;
        focusRightPane_ = false;
        return;
    }

    splitActive_ = true;
    activeFolderTitle_ = it.title;
    activeFolderPath_ = it.path;

    if (previewMode_) {
        folderChildren_ = {
            {L"2026 产品路线图", L"文件夹", L"", true},
            {L"Q4 复盘报告.pdf", L"PDF · 2.4 MB", L"", false},
            {L"接口设计规范.docx", L"DOCX · 186 KB", L"", false},
            {L"财务预算汇总.xlsx", L"XLSX · 412 KB", L"", false},
            {L"演示文稿终版.pptx", L"PPTX · 5.8 MB", L"", false},
            {L"会议纪要_1226.md", L"MD · 18 KB", L"", false},
        };
        return;
    }

    if (it.kind == ItemKind::OrganizerGroup) {
        const std::string grpUtf8 = AppLauncher::WideToUtf8(it.groupName);
        for (const auto& e : DesktopOrganizer::Instance().Entries()) {
            if (e.customGroup != grpUtf8) continue;
            FolderChild ch;
            ch.name = e.displayName;
            ch.path = e.archivedPath;
            ch.isDir = (e.category == OrganizeCategory::Folder);
            ch.sub = ch.isDir ? L"文件夹" : (e.category == OrganizeCategory::Document ? L"文档" : L"应用");
            folderChildren_.push_back(std::move(ch));
            if (folderChildren_.size() >= 40) break;
        }
        return;
    }

    std::error_code ec;
    if (it.path.empty() || !std::filesystem::exists(it.path, ec) || !std::filesystem::is_directory(it.path, ec)) {
        return;
    }

    std::vector<FolderChild> dirs;
    std::vector<FolderChild> files;
    for (const auto& ent : std::filesystem::directory_iterator(
             it.path, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) { ec.clear(); continue; }
        const std::wstring fn = ent.path().filename().wstring();
        if (fn.empty() || fn[0] == L'.') continue;
        if (ToLowerW(fn) == L"desktop.ini") continue;
        const DWORD attr = GetFileAttributesW(ent.path().c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_SYSTEM)) continue;

        FolderChild ch;
        ch.path = ent.path().wstring();
        ch.isDir = ent.is_directory(ec);
        if (ch.isDir) {
            ch.name = fn;
            ch.sub = L"文件夹";
            dirs.push_back(std::move(ch));
        } else {
            ch.name = StripExtIfLnk(ent.path());
            std::wstring ext = ent.path().extension().wstring();
            if (!ext.empty() && ext[0] == L'.') ext = ext.substr(1);
            for (auto& c : ext) c = static_cast<wchar_t>(std::towupper(c));
            const uintmax_t sz = ent.file_size(ec);
            ch.sub = ext.empty() ? FormatFileSize(sz) : (ext + L" · " + FormatFileSize(sz));
            files.push_back(std::move(ch));
        }
        if (dirs.size() + files.size() >= 80) break;
    }

    for (auto& d : dirs) {
        if (folderChildren_.size() >= 40) break;
        folderChildren_.push_back(std::move(d));
    }
    for (auto& f : files) {
        if (folderChildren_.size() >= 40) break;
        folderChildren_.push_back(std::move(f));
    }
}

void SpotlightWindow::ResizeForCurrentMode(bool centerOnShow) {
    const float panelW = kPanelWidthDip;
    const bool emptyBarOnly = (!previewMode_ && query_.find_first_not_of(L" \t") == std::wstring::npos);
    float bodyH = 0.0f;
    float footerH = 0.0f;
    if (!emptyBarOnly) {
        footerH = kFooterHeightDip;
        if (filteredIndices_.empty() && !hasCalc_) {
            bodyH = 112.0f;
        } else if (!filteredIndices_.empty()) {
            bodyH = kBodyMaxHeightDip;
        }
    }
    const float panelH = kSearchHeightDip + (hasCalc_ ? kCalcHeightDip : 0.0f) + bodyH + footerH;

    POINT pt{};
    if (surface_.Handle() && !centerOnShow) {
        pt.x = surface_.X() + surface_.Width() / 2;
        pt.y = surface_.Y() + surface_.Height() / 2;
    } else {
        GetCursorPos(&pt);
    }
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const UINT dpi = LayeredSurface::QueryMonitorDpi(mon);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const int pxW = static_cast<int>(std::ceil((panelW + kPad * 2.0f) * scale));
    const int pxH = static_cast<int>(std::ceil((panelH + kPad * 2.0f) * scale));

    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - pxW) / 2;
    int y = mi.rcWork.top + static_cast<int>(((mi.rcWork.bottom - mi.rcWork.top) * 0.20f));
    if (!centerOnShow && surface_.Handle()) {
        y = surface_.Y();
        const int maxY = (std::max)(static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom) - pxH);
        y = std::clamp(y, static_cast<int>(mi.rcWork.top), maxY);
    }

    if (!created_) {
        const bool prevSup = suppressDeactivate_;
        suppressDeactivate_ = true;
        if (FAILED(surface_.Create(
                ctx_, hInstance_,
                L"DeskGridNativeV2_Spotlight",
                L"DeskGrid Spotlight",
                x, y, pxW, pxH,
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                &SpotlightWindow::WndProc,
                this))) {
            suppressDeactivate_ = prevSup;
            return;
        }
        suppressDeactivate_ = prevSup;
        created_ = true;
    } else {
        const bool prevSup = suppressDeactivate_;
        suppressDeactivate_ = true;
        surface_.SetBounds(x, y, pxW, pxH);
        suppressDeactivate_ = prevSup;
    }
    surface_.SetDpi(static_cast<float>(dpi > 0 ? dpi : 96));
}

void SpotlightWindow::ShowOrToggle(
    HINSTANCE hInstance,
    bool isDark,
    const std::string& hotkeyLabel,
    SpotlightCallbacks callbacks) {
    if (visible_) {
        Hide();
        return;
    }
    suppressDeactivate_ = true;
    hInstance_ = hInstance;
    isDark_ = isDark;
    hotkeyLabel_ = hotkeyLabel.empty() ? "Alt+Space" : hotkeyLabel;
    callbacks_ = std::move(callbacks);
    previewMode_ = false;
    query_.clear();
    caretVisible_ = true;
    ClearIconCache();

    RebuildCatalog();
    RefreshFiltered();
    ResizeForCurrentMode(true);
    if (!created_) {
        suppressDeactivate_ = false;
        return;
    }

    EnsureResources();
    Render(true);
    surface_.Show(SW_SHOW);
    SetWindowPos(surface_.Handle(), HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(surface_.Handle());
    SetForegroundWindow(surface_.Handle());
    SetFocus(surface_.Handle());
    SetTimer(surface_.Handle(), kTimerCaret, 530, nullptr);
    visible_ = true;
    suppressDeactivate_ = false;
}

void SpotlightWindow::Hide() {
    if (!created_ || !visible_) return;
    KillTimer(surface_.Handle(), kTimerCaret);
    ShowWindow(surface_.Handle(), SW_HIDE);
    visible_ = false;
}

void SpotlightWindow::Destroy() {
    visible_ = false;
    if (created_ && surface_.Handle()) {
        KillTimer(surface_.Handle(), kTimerCaret);
    }
    ReleaseResources();
    if (created_) {
        surface_.Destroy();
        created_ = false;
    }
}

void SpotlightWindow::UpdateTheme(bool isDark) {
    if (isDark_ == isDark) return;
    isDark_ = isDark;
    if (visible_ && created_) Render(true);
}

float SpotlightWindow::MeasureQueryWidthDip() const {
    if (query_.empty() || !fontSearch_ || !ctx_.DWriteFactory()) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(ctx_.DWriteFactory()->CreateTextLayout(
            query_.c_str(), static_cast<UINT32>(query_.size()),
            fontSearch_.Get(), 900.0f, 40.0f, &tl)) || !tl) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS tm{};
    tl->GetMetrics(&tm);
    return tm.widthIncludingTrailingWhitespace;
}

void SpotlightWindow::SyncImePos(HWND hwnd) {
    if (!hwnd || syncingIme_) return;
    syncingIme_ = true;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) {
        syncingIme_ = false;
        return;
    }
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    const float qW = MeasureQueryWidthDip();
    const float caretX = kPad + 50.0f + qW;
    const float caretY = kPad + 44.0f;
    const LONG pxX = static_cast<LONG>(std::lround(caretX * scale));
    const LONG pxY = static_cast<LONG>(std::lround(caretY * scale));

    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = POINT{pxX, static_cast<LONG>(std::lround((kPad + 19.0f) * scale))};
    ImmSetCompositionWindow(himc, &cf);

    CANDIDATEFORM cdf{};
    cdf.dwIndex = 0;
    cdf.dwStyle = CFS_EXCLUDE;
    cdf.ptCurrentPos = POINT{pxX, pxY};
    cdf.rcArea = RECT{pxX, static_cast<LONG>(std::lround((kPad + 16.0f) * scale)), pxX + 4, pxY + 4};
    ImmSetCandidateWindow(himc, &cdf);

    ImmReleaseContext(hwnd, himc);
    syncingIme_ = false;
}

void SpotlightWindow::CopyCalcResultToClipboard() {
    if (!hasCalc_ || calcValue_.empty()) return;
    if (OpenClipboard(surface_.Handle())) {
        EmptyClipboard();
        const size_t bytes = (calcValue_.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hMem) {
            void* dst = GlobalLock(hMem);
            if (dst) {
                memcpy(dst, calcValue_.c_str(), bytes);
                GlobalUnlock(hMem);
                SetClipboardData(CF_UNICODETEXT, hMem);
            } else {
                GlobalFree(hMem);
            }
        }
        CloseClipboard();
    }
    Hide();
}

void SpotlightWindow::ExecuteChild(int childIdx) {
    if (childIdx < 0 || childIdx >= static_cast<int>(folderChildren_.size())) return;
    const std::wstring target = folderChildren_[static_cast<size_t>(childIdx)].path;
    Hide();
    if (!target.empty()) {
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void SpotlightWindow::ExecuteActive(bool openLocation) {
    if (focusRightPane_ && splitActive_ && !folderChildren_.empty()) {
        ExecuteChild(childActiveIdx_);
        return;
    }
    if (hasCalc_ && (filteredIndices_.empty() || query_.find_first_of(L"+-*/%×÷") != std::wstring::npos)) {
        CopyCalcResultToClipboard();
        return;
    }
    if (activeIdx_ < 0 || activeIdx_ >= static_cast<int>(filteredIndices_.size())) return;
    const CatalogItem item = ItemAtFiltered(activeIdx_);
    Hide();

    if (item.kind == ItemKind::Action) {
        switch (item.action) {
            case ActionId::OpenSettings:  if (callbacks_.onOpenSettings) callbacks_.onOpenSettings(); break;
            case ActionId::ToggleTheme:   if (callbacks_.onToggleTheme) callbacks_.onToggleTheme(); break;
            case ActionId::ResetWidgets:  if (callbacks_.onResetWidgets) callbacks_.onResetWidgets(); break;
            case ActionId::OpenOrganizer: if (callbacks_.onOpenOrganizer) callbacks_.onOpenOrganizer(); break;
            case ActionId::LockScreen:       LockWorkStation(); break;
            case ActionId::EmptyTrash:       if (callbacks_.onEmptyTrash) callbacks_.onEmptyTrash(); break;
            case ActionId::SleepSystem:      TriggerSystemSleep(); break;
            case ActionId::RestartSystem:
                if (MessageBoxW(nullptr, L"确定要立即重启电脑吗？", L"DeskGrid Spotlight",
                                MB_OKCANCEL | MB_ICONWARNING | MB_TOPMOST) == IDOK) {
                    ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/r /t 0", nullptr, SW_HIDE);
                }
                break;
            case ActionId::ShutdownSystem:
                if (MessageBoxW(nullptr, L"确定要立即关闭电脑吗？", L"DeskGrid Spotlight",
                                MB_OKCANCEL | MB_ICONWARNING | MB_TOPMOST) == IDOK) {
                    ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/s /t 0", nullptr, SW_HIDE);
                }
                break;
            case ActionId::OpenTaskManager:  ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL); break;
            case ActionId::OpenControlPanel: ShellExecuteW(nullptr, L"open", L"control.exe", nullptr, nullptr, SW_SHOWNORMAL); break;
            case ActionId::OpenWinSettings:  ShellExecuteW(nullptr, L"open", L"ms-settings:", nullptr, nullptr, SW_SHOWNORMAL); break;
            case ActionId::ToggleMute: {
                auto& ss = SystemStatus::Instance();
                const auto vs = ss.GetVolumeState(true);
                ss.SetVolumeMuted(!vs.muted);
                break;
            }
            case ActionId::OpenUrl:
            case ActionId::WebSearch:
                if (!item.path.empty()) {
                    ShellExecuteW(nullptr, L"open", item.path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                break;
            default: break;
        }
        return;
    }
    if (item.kind == ItemKind::OrganizerGroup) {
        if (callbacks_.onOpenOrganizer) callbacks_.onOpenOrganizer();
        return;
    }
    if (item.path.empty()) return;
    if (openLocation) {
        const std::wstring param = L"/select,\"" + item.path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", item.path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

LRESULT SpotlightWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float scale = surface_.Scale() > 0.0f ? surface_.Scale() : 1.0f;
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && visible_ && !previewMode_ &&
                !suppressDeactivate_ && !preloadingIcons_ && !rendering_) {
                Hide();
                return 0;
            }
            break;
        case WM_SYSCHAR:
            if (wParam == VK_SPACE) return 0;
            break;
        case WM_TIMER:
            if (wParam == kTimerCaret && visible_) {
                caretVisible_ = !caretVisible_;
                Render(true);
            }
            return 0;
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
            SyncImePos(hwnd);
            break;
        case WM_IME_NOTIFY:
            if (wParam == IMN_OPENCANDIDATE || wParam == IMN_CHANGECANDIDATE) {
                SyncImePos(hwnd);
            }
            break;
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            if (visible_) {
                ResizeForCurrentMode(false);
                Render(true);
            }
            return 0;
        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == L'\b') {
                if (!query_.empty()) {
                    query_.pop_back();
                    caretVisible_ = true;
                    RefreshFiltered();
                    ResizeForCurrentMode(false);
                    Render(true);
                    SyncImePos(hwnd);
                }
                return 0;
            }
            if (ch == 22) { // Ctrl+V paste
                if (OpenClipboard(hwnd)) {
                    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                    if (hData) {
                        const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(hData));
                        if (p) {
                            for (const wchar_t* q = p; *q && query_.size() < 64; ++q) {
                                if (*q >= 32) query_.push_back(*q);
                            }
                            GlobalUnlock(hData);
                        }
                    }
                    CloseClipboard();
                    caretVisible_ = true;
                    RefreshFiltered();
                    ResizeForCurrentMode(false);
                    Render(true);
                    SyncImePos(hwnd);
                }
                return 0;
            }
            if (ch >= 32 && ch != 127 && query_.size() < 64) {
                query_.push_back(ch);
                caretVisible_ = true;
                RefreshFiltered();
                ResizeForCurrentMode(false);
                Render(true);
                SyncImePos(hwnd);
            }
            return 0;
        }
        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (wParam == VK_ESCAPE) {
                if (!query_.empty()) {
                    query_.clear();
                    RefreshFiltered();
                    ResizeForCurrentMode(false);
                    Render(true);
                } else {
                    Hide();
                }
                return 0;
            }
            if (wParam == VK_RETURN) {
                ExecuteActive(ctrl);
                return 0;
            }
            if (wParam == VK_RIGHT || wParam == VK_TAB) {
                if (splitActive_ && !folderChildren_.empty()) {
                    focusRightPane_ = true;
                    Render(true);
                    return 0;
                }
            }
            if (wParam == VK_LEFT && focusRightPane_) {
                focusRightPane_ = false;
                Render(true);
                return 0;
            }
            if (wParam == VK_DOWN) {
                if (focusRightPane_ && !folderChildren_.empty()) {
                    childActiveIdx_ = (childActiveIdx_ + 1) % static_cast<int>(folderChildren_.size());
                    const float itemBottom = (childActiveIdx_ + 1) * 38.0f;
                    if (itemBottom - scrollRight_ > kBodyMaxHeightDip - 58.0f) {
                        scrollRight_ = itemBottom - (kBodyMaxHeightDip - 58.0f);
                    } else if (childActiveIdx_ == 0) {
                        scrollRight_ = 0.0f;
                    }
                } else if (!filteredIndices_.empty()) {
                    activeIdx_ = (activeIdx_ + 1) % static_cast<int>(filteredIndices_.size());
                    UpdateFolderChildrenForActive();
                }
                Render(true);
                return 0;
            }
            if (wParam == VK_UP) {
                if (focusRightPane_ && !folderChildren_.empty()) {
                    childActiveIdx_ = (childActiveIdx_ - 1 + static_cast<int>(folderChildren_.size())) % static_cast<int>(folderChildren_.size());
                    const float itemTop = childActiveIdx_ * 38.0f;
                    if (itemTop < scrollRight_) scrollRight_ = itemTop;
                } else if (!filteredIndices_.empty()) {
                    activeIdx_ = (activeIdx_ - 1 + static_cast<int>(filteredIndices_.size())) % static_cast<int>(filteredIndices_.size());
                    UpdateFolderChildrenForActive();
                }
                Render(true);
                return 0;
            }
            break;
        }
        case WM_MOUSEWHEEL: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ScreenToClient(hwnd, &pt);
            const float dx = static_cast<float>(pt.x) / scale;
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const float step = delta > 0 ? -48.0f : 48.0f;
            if (splitActive_ && dx >= kPad + kSplitLeftDip) {
                const float maxSc = (std::max)(0.0f, static_cast<float>(folderChildren_.size()) * 38.0f - (kBodyMaxHeightDip - 58.0f));
                scrollRight_ = std::clamp(scrollRight_ + step, 0.0f, maxSc);
            } else {
                const float maxSc = (std::max)(0.0f, static_cast<float>(filteredIndices_.size()) * (kRowHeightDip + 2.0f) - (kBodyMaxHeightDip - 36.0f));
                scrollLeft_ = std::clamp(scrollLeft_ + step, 0.0f, maxSc);
            }
            Render(true);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
                if (it->id == "item" && (it->index != activeIdx_ || focusRightPane_)) {
                    activeIdx_ = it->index;
                    focusRightPane_ = false;
                    UpdateFolderChildrenForActive();
                    Render(true);
                    return 0;
                }
                if (it->id == "child" && (it->index != childActiveIdx_ || !focusRightPane_)) {
                    childActiveIdx_ = it->index;
                    focusRightPane_ = true;
                    Render(true);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float dx = static_cast<float>(static_cast<short>(LOWORD(lParam))) / scale;
            const float dy = static_cast<float>(static_cast<short>(HIWORD(lParam))) / scale;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (!PtInRectF(it->rect, dx, dy)) continue;
                if (it->id == "calc") {
                    CopyCalcResultToClipboard();
                    return 0;
                }
                if (it->id == "clear") {
                    query_.clear();
                    RefreshFiltered();
                    ResizeForCurrentMode(false);
                    Render(true);
                    return 0;
                }
                if (it->id == "open-folder") {
                    ExecuteActive(false);
                    return 0;
                }
                if (it->id == "item") {
                    activeIdx_ = it->index;
                    focusRightPane_ = false;
                    ExecuteActive(false);
                    return 0;
                }
                if (it->id == "child") {
                    ExecuteChild(it->index);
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

void SpotlightWindow::DrawVectorItemIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, const CatalogItem& item) {
    D2D1_COLOR_F c0 = Rgba(99, 102, 241), c1 = Rgba(139, 92, 246);
    if (item.kind == ItemKind::Folder || item.kind == ItemKind::OrganizerGroup) {
        c0 = Rgba(251, 191, 36); c1 = Rgba(217, 119, 6);
    } else if (item.kind == ItemKind::Document) {
        c0 = Rgba(56, 189, 248); c1 = Rgba(37, 99, 235);
    } else if (item.kind == ItemKind::Action) {
        switch (item.action) {
            case ActionId::OpenSettings:  c0 = Rgba(129, 140, 248); c1 = Rgba(79, 70, 229); break;
            case ActionId::ToggleTheme:   c0 = Rgba(244, 114, 182); c1 = Rgba(219, 39, 119); break;
            case ActionId::ResetWidgets:  c0 = Rgba(99, 102, 241);  c1 = Rgba(139, 92, 246); break;
            case ActionId::OpenOrganizer: c0 = Rgba(167, 139, 250); c1 = Rgba(124, 58, 237); break;
            case ActionId::LockScreen:       c0 = Rgba(249, 115, 22);  c1 = Rgba(234, 88, 12); break;
            case ActionId::EmptyTrash:       c0 = Rgba(248, 113, 113); c1 = Rgba(220, 38, 38); break;
            case ActionId::SleepSystem:      c0 = Rgba(99, 102, 241);  c1 = Rgba(67, 56, 202); break;
            case ActionId::RestartSystem:    c0 = Rgba(245, 158, 11);  c1 = Rgba(217, 119, 6); break;
            case ActionId::ShutdownSystem:   c0 = Rgba(239, 68, 68);   c1 = Rgba(185, 28, 28); break;
            case ActionId::OpenTaskManager:  c0 = Rgba(16, 185, 129);  c1 = Rgba(5, 150, 105); break;
            case ActionId::OpenControlPanel: c0 = Rgba(59, 130, 246);  c1 = Rgba(37, 99, 235); break;
            case ActionId::OpenWinSettings:  c0 = Rgba(14, 165, 233);  c1 = Rgba(2, 132, 199); break;
            case ActionId::ToggleMute:       c0 = Rgba(236, 72, 153);  c1 = Rgba(190, 24, 93); break;
            case ActionId::OpenUrl:          c0 = Rgba(14, 165, 233);  c1 = Rgba(37, 99, 235); break;
            case ActionId::WebSearch:        c0 = Rgba(56, 189, 248);  c1 = Rgba(79, 70, 229); break;
            default: break;
        }
    } else {
        c0 = Rgba(56, 189, 248); c1 = Rgba(37, 99, 235);
    }
    FillGradRect(rt, rc, 8.0f, c0, c1);
    const float cx = (rc.left + rc.right) * 0.5f;
    const float cy = (rc.top + rc.bottom) * 0.5f;
    brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
    if (item.kind == ItemKind::Folder || item.kind == ItemKind::OrganizerGroup) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, cy - 4.0f, cx + 7.0f, cy + 6.0f), 1.8f, 1.8f), brush_.Get(), 1.5f);
        rt->DrawLine(D2D1::Point2F(cx - 6.5f, cy - 4.0f), D2D1::Point2F(cx - 1.5f, cy - 4.0f), brush_.Get(), 1.5f);
        rt->DrawLine(D2D1::Point2F(cx - 6.5f, cy - 6.0f), D2D1::Point2F(cx - 2.0f, cy - 6.0f), brush_.Get(), 1.5f);
    } else if (item.kind == ItemKind::Document) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.2f, cy - 6.8f, cx + 5.2f, cy + 6.8f), 1.5f, 1.5f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 2.8f, cy - 2.0f), D2D1::Point2F(cx + 2.8f, cy - 2.0f), brush_.Get(), 1.2f);
        rt->DrawLine(D2D1::Point2F(cx - 2.8f, cy + 1.5f), D2D1::Point2F(cx + 2.8f, cy + 1.5f), brush_.Get(), 1.2f);
    } else if (item.action == ActionId::ToggleTheme) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.2f, 5.2f), brush_.Get(), 1.5f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 1.5f, cy - 1.0f), 3.0f, 3.0f), brush_.Get());
    } else if (item.action == ActionId::ResetWidgets) {
        rt->DrawRectangle(D2D1::RectF(cx - 5.5f, cy - 5.5f, cx - 1.0f, cy - 1.0f), brush_.Get(), 1.3f);
        rt->DrawRectangle(D2D1::RectF(cx + 1.0f, cy - 5.5f, cx + 5.5f, cy - 1.0f), brush_.Get(), 1.3f);
        rt->DrawRectangle(D2D1::RectF(cx - 5.5f, cy + 1.0f, cx - 1.0f, cy + 5.5f), brush_.Get(), 1.3f);
        rt->DrawRectangle(D2D1::RectF(cx + 1.0f, cy + 1.0f, cx + 5.5f, cy + 5.5f), brush_.Get(), 1.3f);
    } else if (item.action == ActionId::OpenSettings) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.2f, 3.2f), brush_.Get(), 1.4f);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.0f, 6.0f), brush_.Get(), 1.2f);
    } else if (item.action == ActionId::LockScreen) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.0f, cy - 1.0f, cx + 5.0f, cy + 6.0f), 1.6f, 1.6f), brush_.Get(), 1.4f);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.5f), 3.0f, 3.2f), brush_.Get(), 1.4f);
    } else if (item.action == ActionId::OpenUrl || item.action == ActionId::WebSearch) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.8f, 5.8f), brush_.Get(), 1.4f);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.5f, 5.8f), brush_.Get(), 1.1f);
        rt->DrawLine(D2D1::Point2F(cx - 5.5f, cy), D2D1::Point2F(cx + 5.5f, cy), brush_.Get(), 1.1f);
    } else if (item.action == ActionId::ShutdownSystem || item.action == ActionId::RestartSystem) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 0.5f), 5.0f, 5.0f), brush_.Get(), 1.5f);
        rt->DrawLine(D2D1::Point2F(cx, cy - 6.0f), D2D1::Point2F(cx, cy + 0.5f), brush_.Get(), 1.6f);
    } else if (item.action == ActionId::SleepSystem) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.0f, 5.0f), brush_.Get(), 1.5f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.0f, cy - 1.2f), 3.0f, 3.0f), brush_.Get());
    } else if (item.action == ActionId::OpenTaskManager) {
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy + 1.5f), D2D1::Point2F(cx - 3.0f, cy + 1.5f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 3.0f, cy + 1.5f), D2D1::Point2F(cx - 1.0f, cy - 4.5f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 1.0f, cy - 4.5f), D2D1::Point2F(cx + 1.8f, cy + 4.5f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx + 1.8f, cy + 4.5f), D2D1::Point2F(cx + 3.6f, cy + 1.0f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx + 3.6f, cy + 1.0f), D2D1::Point2F(cx + 6.0f, cy + 1.0f), brush_.Get(), 1.4f);
    } else if (item.action == ActionId::ToggleMute) {
        rt->DrawRectangle(D2D1::RectF(cx - 5.2f, cy - 2.2f, cx - 2.2f, cy + 2.2f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 2.2f, cy - 2.2f), D2D1::Point2F(cx + 1.8f, cy - 5.0f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 2.2f, cy + 2.2f), D2D1::Point2F(cx + 1.8f, cy + 5.0f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx + 1.8f, cy - 5.0f), D2D1::Point2F(cx + 1.8f, cy + 5.0f), brush_.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 5.2f, cy - 5.2f), D2D1::Point2F(cx + 5.5f, cy + 5.2f), brush_.Get(), 1.5f);
    } else {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy - 5.5f, cx + 5.5f, cy + 5.5f), 2.5f, 2.5f), brush_.Get(), 1.4f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.8f, 1.8f), brush_.Get());
    }
}

void SpotlightWindow::DrawFolderChildIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, const FolderChild& ch) {
    if (ch.isDir) {
        FillGradRect(rt, rc, 6.0f, Rgba(251, 191, 36), Rgba(217, 119, 6));
        const float cx = (rc.left + rc.right) * 0.5f, cy = (rc.top + rc.bottom) * 0.5f;
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.2f, cy - 2.8f, cx + 5.2f, cy + 4.2f), 1.2f, 1.2f), brush_.Get(), 1.2f);
    } else {
        brush_->SetColor(isDark_ ? Rgba(99, 102, 241, 0.25f) : Rgba(99, 102, 241, 0.14f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(rc, 6.0f, 6.0f), brush_.Get());
        const float cx = (rc.left + rc.right) * 0.5f, cy = (rc.top + rc.bottom) * 0.5f;
        brush_->SetColor(Rgba(99, 102, 241, 0.95f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.0f, cy - 5.2f, cx + 4.0f, cy + 5.2f), 1.0f, 1.0f), brush_.Get(), 1.2f);
        rt->DrawLine(D2D1::Point2F(cx - 2.2f, cy - 1.5f), D2D1::Point2F(cx + 2.2f, cy - 1.5f), brush_.Get(), 1.0f);
        rt->DrawLine(D2D1::Point2F(cx - 2.2f, cy + 1.5f), D2D1::Point2F(cx + 2.2f, cy + 1.5f), brush_.Get(), 1.0f);
    }
}

void SpotlightWindow::Render(bool updateWindow) {
    if (rendering_ || !surface_.RenderTarget()) return;
    EnsureResources();
    PreloadVisibleIcons();
    rendering_ = true;
    ID2D1DCRenderTarget* rt = surface_.BeginDraw();
    if (!rt) {
        rendering_ = false;
        return;
    }
    hits_.clear();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float panelW = kPanelWidthDip;
    const bool emptyBarOnly = (!previewMode_ && query_.find_first_not_of(L" \t") == std::wstring::npos);
    float bodyH = 0.0f;
    float footerH = 0.0f;
    if (!emptyBarOnly) {
        footerH = kFooterHeightDip;
        if (filteredIndices_.empty() && !hasCalc_) bodyH = 112.0f;
        else if (!filteredIndices_.empty()) bodyH = kBodyMaxHeightDip;
    }
    const float panelH = kSearchHeightDip + (hasCalc_ ? kCalcHeightDip : 0.0f) + bodyH + footerH;

    const D2D1_RECT_F win = D2D1::RectF(kPad, kPad - 4.0f, kPad + panelW, kPad - 4.0f + panelH);
    const D2D1_COLOR_F accent = Rgba(99, 102, 241, 1.0f); // #6366F1 (locked user token)
    const D2D1_COLOR_F fg = isDark_ ? Rgba(241, 245, 249, 0.96f) : Rgba(15, 23, 42, 0.96f);
    const D2D1_COLOR_F muted = isDark_ ? Rgba(148, 163, 184, 0.92f) : Rgba(100, 116, 139, 0.92f);
    const D2D1_COLOR_F soft = isDark_ ? Rgba(100, 116, 139, 0.85f) : Rgba(148, 163, 184, 0.92f);
    const D2D1_COLOR_F divider = isDark_ ? Rgba(255, 255, 255, 0.09f) : Rgba(15, 23, 42, 0.08f);

    // 1. Soft 8-pass ambient shadow
    struct Sh { float ex; float ey; float oy; float a; };
    const Sh shs[] = {
        {14, 12, 10, isDark_ ? 0.018f : 0.010f},
        {11, 10,  8, isDark_ ? 0.022f : 0.013f},
        { 9,  8,  6, isDark_ ? 0.026f : 0.016f},
        { 7,  6,  5, isDark_ ? 0.030f : 0.019f},
        { 5,  4.5f, 3.5f, isDark_ ? 0.034f : 0.021f},
        { 3.5f, 3.0f, 2.5f, isDark_ ? 0.038f : 0.023f},
        { 2.0f, 1.8f, 1.4f, isDark_ ? 0.042f : 0.025f},
        { 1.0f, 0.9f, 0.7f, isDark_ ? 0.045f : 0.027f},
    };
    for (const auto& s : shs) {
        brush_->SetColor(D2D1::ColorF(0, 0, 0, s.a));
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(win.left - s.ex, win.top + s.oy - s.ey * 0.35f,
                            win.right + s.ex, win.bottom + s.oy + s.ey * 0.65f),
                kRadiusDip + s.ex * 0.4f, kRadiusDip + s.ey * 0.4f),
            brush_.Get());
    }

    // 2. Clip to Acrylic Clean Rounded HUD Panel (radius=24, bgOpacity=0.78 light)
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    if (SUCCEEDED(ctx_.D2DFactory()->CreateRoundedRectangleGeometry(D2D1::RoundedRect(win, kRadiusDip, kRadiusDip), &geo))) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get()), nullptr);

        brush_->SetColor(isDark_ ? Rgba(22, 27, 40, 0.94f) : Rgba(249, 250, 253, 0.94f));
        rt->FillRectangle(win, brush_.Get());

        // Subtle inner top gloss
        FillGradRect(rt, D2D1::RectF(win.left, win.top, win.right, win.top + 38.0f), 0.0f,
                     isDark_ ? Rgba(255, 255, 255, 0.08f) : Rgba(255, 255, 255, 0.38f),
                     D2D1::ColorF(1, 1, 1, 0.0f));

        // Search Row
        const D2D1_RECT_F sRow = D2D1::RectF(win.left, win.top, win.right, win.top + kSearchHeightDip);
        const float magCx = sRow.left + 29.0f, magCy = (sRow.top + sRow.bottom) * 0.5f;
        brush_->SetColor(muted);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(magCx - 1.5f, magCy - 1.5f), 7.2f, 7.2f), brush_.Get(), 2.1f);
        rt->DrawLine(D2D1::Point2F(magCx + 3.8f, magCy + 3.8f), D2D1::Point2F(magCx + 8.5f, magCy + 8.5f), brush_.Get(), 2.1f);

        const std::wstring hkW = AppLauncher::Utf8ToWide(hotkeyLabel_);
        const float hkWpx = (std::max)(66.0f, static_cast<float>(hkW.size()) * 7.2f + 16.0f);
        const D2D1_RECT_F hkRc = D2D1::RectF(sRow.right - 18.0f - hkWpx, magCy - 12.0f, sRow.right - 18.0f, magCy + 12.0f);
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.10f) : Rgba(255, 255, 255, 0.82f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(hkRc, 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(15, 23, 42, 0.13f));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(hkRc, 7.0f, 7.0f), brush_.Get(), 1.0f);
        brush_->SetColor(muted);
        rt->DrawTextW(hkW.c_str(), static_cast<UINT32>(hkW.size()), fontBadgeCenter_.Get(), hkRc, brush_.Get());

        float textRight = hkRc.left - 12.0f;
        if (!query_.empty()) {
            const D2D1_RECT_F clrRc = D2D1::RectF(hkRc.left - 32.0f, magCy - 11.0f, hkRc.left - 10.0f, magCy + 11.0f);
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(15, 23, 42, 0.08f));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F((clrRc.left + clrRc.right) * 0.5f, magCy), 10.0f, 10.0f), brush_.Get());
            brush_->SetColor(muted);
            rt->DrawLine(D2D1::Point2F(clrRc.left + 7.5f, magCy - 3.5f), D2D1::Point2F(clrRc.right - 7.5f, magCy + 3.5f), brush_.Get(), 1.6f);
            rt->DrawLine(D2D1::Point2F(clrRc.right - 7.5f, magCy - 3.5f), D2D1::Point2F(clrRc.left + 7.5f, magCy + 3.5f), brush_.Get(), 1.6f);
            hits_.push_back({"clear", clrRc, -1});
            textRight = clrRc.left - 10.0f;
        }

        const D2D1_RECT_F qRc = D2D1::RectF(sRow.left + 50.0f, sRow.top, textRight, sRow.bottom);
        if (query_.empty()) {
            const wchar_t* ph = L"搜索文件、文件夹、应用或输入算式…";
            brush_->SetColor(soft);
            rt->DrawTextW(ph, static_cast<UINT32>(wcslen(ph)), fontSearch_.Get(), qRc, brush_.Get());
        } else {
            brush_->SetColor(fg);
            rt->DrawTextW(query_.c_str(), static_cast<UINT32>(query_.size()), fontSearch_.Get(), qRc, brush_.Get());
        }
        if (caretVisible_ && !previewMode_) {
            const float cx = qRc.left + MeasureQueryWidthDip() + 1.0f;
            if (cx < textRight) {
                brush_->SetColor(accent);
                rt->DrawLine(D2D1::Point2F(cx, magCy - 12.0f), D2D1::Point2F(cx, magCy + 12.0f), brush_.Get(), 2.0f);
            }
        }

        if (!emptyBarOnly) {
            brush_->SetColor(divider);
            rt->DrawLine(D2D1::Point2F(win.left, sRow.bottom - 0.5f), D2D1::Point2F(win.right, sRow.bottom - 0.5f), brush_.Get(), 1.0f);
        }

        float curY = sRow.bottom;

        // Instant Calculator Card
        if (hasCalc_) {
            const D2D1_RECT_F cRc = D2D1::RectF(win.left, curY, win.right, curY + kCalcHeightDip);
            FillGradRect(rt, cRc, 0.0f, Rgba(99, 102, 241, isDark_ ? 0.22f : 0.14f), Rgba(99, 102, 241, isDark_ ? 0.08f : 0.04f));
            const D2D1_RECT_F cIc = D2D1::RectF(cRc.left + 18.0f, cRc.top + 14.0f, cRc.left + 56.0f, cRc.top + 52.0f);
            brush_->SetColor(accent);
            rt->FillRoundedRectangle(D2D1::RoundedRect(cIc, 10.0f, 10.0f), brush_.Get());
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f));
            rt->DrawTextW(L"=", 1, fontCalcVal_.Get(), D2D1::RectF(cIc.left + 10.0f, cIc.top - 2.0f, cIc.right, cIc.bottom), brush_.Get());

            const std::wstring exprLbl = calcExpr_ + L" =";
            brush_->SetColor(muted);
            rt->DrawTextW(exprLbl.c_str(), static_cast<UINT32>(exprLbl.size()), fontCalcExpr_.Get(),
                          D2D1::RectF(cIc.right + 12.0f, cRc.top + 8.0f, cRc.right - 120.0f, cRc.top + 26.0f), brush_.Get());
            brush_->SetColor(fg);
            rt->DrawTextW(calcValue_.c_str(), static_cast<UINT32>(calcValue_.size()), fontCalcVal_.Get(),
                          D2D1::RectF(cIc.right + 12.0f, cRc.top + 24.0f, cRc.right - 120.0f, cRc.bottom - 6.0f), brush_.Get());

            const D2D1_RECT_F copyBtn = D2D1::RectF(cRc.right - 110.0f, cRc.top + 19.0f, cRc.right - 18.0f, cRc.bottom - 19.0f);
            brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.12f) : Rgba(255, 255, 255, 0.85f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(copyBtn, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(Rgba(99, 102, 241, 0.40f));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(copyBtn, 8.0f, 8.0f), brush_.Get(), 1.0f);
            brush_->SetColor(accent);
            rt->DrawTextW(L"↵ 复制结果", 6, fontBadgeCenter_.Get(), copyBtn, brush_.Get());
            hits_.push_back({"calc", cRc, -1});

            brush_->SetColor(divider);
            rt->DrawLine(D2D1::Point2F(win.left, cRc.bottom - 0.5f), D2D1::Point2F(win.right, cRc.bottom - 0.5f), brush_.Get(), 1.0f);
            curY = cRc.bottom;
        }

        // Body Area
        const float bodyBottom = win.bottom - footerH;
        if (!emptyBarOnly && filteredIndices_.empty() && !hasCalc_) {
            brush_->SetColor(fg);
            const wchar_t* t = L"未找到匹配结果";
            rt->DrawTextW(t, static_cast<UINT32>(wcslen(t)), fontEmptyTitle_.Get(),
                          D2D1::RectF(win.left + 20.0f, curY + 26.0f, win.right - 20.0f, curY + 52.0f), brush_.Get());
            brush_->SetColor(muted);
            const wchar_t* sub = L"试试输入应用名、文件夹名，或直接输入算式如 128*4+56";
            rt->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), fontBadgeCenter_.Get(),
                          D2D1::RectF(win.left + 20.0f, curY + 54.0f, win.right - 20.0f, curY + 78.0f), brush_.Get());
        } else if (!emptyBarOnly && !filteredIndices_.empty()) {
            const float listRight = splitActive_ ? (win.left + kSplitLeftDip) : win.right;
            const D2D1_RECT_F listClip = D2D1::RectF(win.left, curY, listRight, bodyBottom);
            rt->PushAxisAlignedClip(listClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            float y = curY + 8.0f - scrollLeft_;
            std::string lastSec;
            for (int i = 0; i < static_cast<int>(filteredIndices_.size()); ++i) {
                const auto& it = ItemAtFiltered(i);
                if (it.sectionLabel != lastSec) {
                    lastSec = it.sectionLabel;
                    const std::wstring secW = AppLauncher::Utf8ToWide(lastSec);
                    brush_->SetColor(soft);
                    rt->DrawTextW(secW.c_str(), static_cast<UINT32>(secW.size()), fontSection_.Get(),
                                  D2D1::RectF(win.left + 20.0f, y + 2.0f, listRight - 18.0f, y + 20.0f), brush_.Get());
                    y += 22.0f;
                }
                const D2D1_RECT_F rowRc = D2D1::RectF(win.left + 10.0f, y, listRight - 10.0f, y + kRowHeightDip);
                if (rowRc.bottom >= curY && rowRc.top <= bodyBottom) {
                    const bool active = (i == activeIdx_);
                    if (active) {
                        brush_->SetColor(Rgba(99, 102, 241, focusRightPane_ ? 0.08f : (isDark_ ? 0.24f : 0.13f)));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(rowRc, 13.0f, 13.0f), brush_.Get());
                        brush_->SetColor(Rgba(99, 102, 241, focusRightPane_ ? 0.18f : 0.34f));
                        rt->DrawRoundedRectangle(D2D1::RoundedRect(rowRc, 13.0f, 13.0f), brush_.Get(), 1.0f);
                    }
                    const D2D1_RECT_F icRc = D2D1::RectF(rowRc.left + 10.0f, rowRc.top + 8.0f, rowRc.left + 42.0f, rowRc.top + 40.0f);
                    ID2D1Bitmap* bmp = nullptr;
                    if (!previewMode_ && it.kind != ItemKind::Action && it.kind != ItemKind::OrganizerGroup && !it.path.empty()) {
                        auto cit = iconCache_.find(it.path);
                        if (cit != iconCache_.end()) bmp = cit->second.Get();
                    }
                    if (bmp) {
                        rt->DrawBitmap(bmp, icRc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    } else {
                        DrawVectorItemIcon(rt, icRc, it);
                    }

                    const float enterReserve = active ? 28.0f : 12.0f;
                    brush_->SetColor(fg);
                    rt->DrawTextW(it.title.c_str(), static_cast<UINT32>(it.title.size()), fontTitle_.Get(),
                                  D2D1::RectF(icRc.right + 12.0f, rowRc.top + 7.0f, rowRc.right - enterReserve, rowRc.top + 25.0f), brush_.Get());
                    brush_->SetColor(muted);
                    rt->DrawTextW(it.subtitle.c_str(), static_cast<UINT32>(it.subtitle.size()), fontSub_.Get(),
                                  D2D1::RectF(icRc.right + 12.0f, rowRc.top + 25.0f, rowRc.right - enterReserve, rowRc.bottom - 7.0f), brush_.Get());

                    if (active) {
                        const bool isFolder = (it.kind == ItemKind::Folder || it.kind == ItemKind::OrganizerGroup);
                        brush_->SetColor(accent);
                        rt->DrawTextW(isFolder ? L"›" : L"↵", 1, fontBadgeCenter_.Get(),
                                      D2D1::RectF(rowRc.right - 26.0f, rowRc.top, rowRc.right - 6.0f, rowRc.bottom), brush_.Get());
                    }
                    hits_.push_back({"item", rowRc, i});
                }
                y += kRowHeightDip + 2.0f;
            }
            const float leftTotalH = (y + scrollLeft_) - curY;
            const float leftVisH = bodyBottom - curY;
            if (leftTotalH > leftVisH + 1.0f) {
                const float thumbH = (std::max)(26.0f, (leftVisH / leftTotalH) * (leftVisH - 12.0f));
                const float maxSc = leftTotalH - leftVisH;
                const float ratio = std::clamp(scrollLeft_ / maxSc, 0.0f, 1.0f);
                const float ty = curY + 6.0f + ratio * ((leftVisH - 12.0f) - thumbH);
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.24f) : Rgba(15, 23, 42, 0.18f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(listRight - 6.0f, ty, listRight - 2.0f, ty + thumbH), 2.0f, 2.0f), brush_.Get());
            }
            rt->PopAxisAlignedClip();

            // Adaptive Right Folder Contents Preview Pane (ONLY when a folder/group is selected!)
            if (splitActive_) {
                const D2D1_RECT_F pvRc = D2D1::RectF(listRight, curY, win.right, bodyBottom);
                brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.03f) : Rgba(15, 23, 42, 0.032f));
                rt->FillRectangle(pvRc, brush_.Get());
                brush_->SetColor(divider);
                rt->DrawLine(D2D1::Point2F(pvRc.left + 0.5f, pvRc.top), D2D1::Point2F(pvRc.left + 0.5f, pvRc.bottom), brush_.Get(), 1.0f);

                // Folder header
                const D2D1_RECT_F hdrRc = D2D1::RectF(pvRc.left, pvRc.top, pvRc.right, pvRc.top + 50.0f);
                brush_->SetColor(fg);
                rt->DrawTextW(activeFolderTitle_.c_str(), static_cast<UINT32>(activeFolderTitle_.size()), fontPaneTitle_.Get(),
                              D2D1::RectF(hdrRc.left + 16.0f, hdrRc.top + 8.0f, hdrRc.right - 90.0f, hdrRc.top + 27.0f), brush_.Get());
                const std::wstring cntTxt = std::to_wstring(folderChildren_.size()) + L" 项内容（→ 进入浏览）";
                brush_->SetColor(muted);
                rt->DrawTextW(cntTxt.c_str(), static_cast<UINT32>(cntTxt.size()), fontChildSub_.Get(),
                              D2D1::RectF(hdrRc.left + 16.0f, hdrRc.top + 27.0f, hdrRc.right - 90.0f, hdrRc.top + 43.0f), brush_.Get());

                const D2D1_RECT_F openBtn = D2D1::RectF(hdrRc.right - 84.0f, hdrRc.top + 12.0f, hdrRc.right - 14.0f, hdrRc.top + 38.0f);
                brush_->SetColor(Rgba(99, 102, 241, isDark_ ? 0.24f : 0.14f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(openBtn, 8.0f, 8.0f), brush_.Get());
                brush_->SetColor(accent);
                rt->DrawTextW(L"打开目录", 4, fontBadgeCenter_.Get(), openBtn, brush_.Get());
                hits_.push_back({"open-folder", openBtn, -1});

                brush_->SetColor(divider);
                rt->DrawLine(D2D1::Point2F(pvRc.left + 14.0f, hdrRc.bottom - 0.5f), D2D1::Point2F(pvRc.right - 14.0f, hdrRc.bottom - 0.5f), brush_.Get(), 1.0f);

                const D2D1_RECT_F childClip = D2D1::RectF(pvRc.left, hdrRc.bottom, pvRc.right, pvRc.bottom);
                rt->PushAxisAlignedClip(childClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                if (folderChildren_.empty()) {
                    brush_->SetColor(soft);
                    rt->DrawTextW(L"此文件夹为空", 6, fontBadgeCenter_.Get(), childClip, brush_.Get());
                } else {
                    float cy = hdrRc.bottom + 6.0f - scrollRight_;
                    for (int c = 0; c < static_cast<int>(folderChildren_.size()); ++c) {
                        const auto& ch = folderChildren_[static_cast<size_t>(c)];
                        const D2D1_RECT_F cr = D2D1::RectF(pvRc.left + 10.0f, cy, pvRc.right - 10.0f, cy + 36.0f);
                        if (cr.bottom >= hdrRc.bottom && cr.top <= pvRc.bottom) {
                            const bool cAct = (focusRightPane_ && c == childActiveIdx_);
                            if (cAct) {
                                brush_->SetColor(Rgba(99, 102, 241, isDark_ ? 0.25f : 0.14f));
                                rt->FillRoundedRectangle(D2D1::RoundedRect(cr, 9.0f, 9.0f), brush_.Get());
                                brush_->SetColor(Rgba(99, 102, 241, 0.36f));
                                rt->DrawRoundedRectangle(D2D1::RoundedRect(cr, 9.0f, 9.0f), brush_.Get(), 1.0f);
                            }
                            const D2D1_RECT_F ciRc = D2D1::RectF(cr.left + 8.0f, cr.top + 6.0f, cr.left + 32.0f, cr.top + 30.0f);
                            DrawFolderChildIcon(rt, ciRc, ch);
                            brush_->SetColor(fg);
                            rt->DrawTextW(ch.name.c_str(), static_cast<UINT32>(ch.name.size()), fontChildName_.Get(),
                                          D2D1::RectF(ciRc.right + 9.0f, cr.top + 2.0f, cr.right - 88.0f, cr.bottom - 2.0f), brush_.Get());
                            brush_->SetColor(soft);
                            rt->DrawTextW(ch.sub.c_str(), static_cast<UINT32>(ch.sub.size()), fontChildSub_.Get(),
                                          D2D1::RectF(cr.right - 86.0f, cr.top, cr.right - 8.0f, cr.bottom), brush_.Get());
                            hits_.push_back({"child", cr, c});
                        }
                        cy += 38.0f;
                    }
                    const float rightTotalH = static_cast<float>(folderChildren_.size()) * 38.0f + 12.0f;
                    const float rightVisH = pvRc.bottom - hdrRc.bottom;
                    if (rightTotalH > rightVisH + 1.0f) {
                        const float thumbH = (std::max)(24.0f, (rightVisH / rightTotalH) * (rightVisH - 12.0f));
                        const float maxSc = rightTotalH - rightVisH;
                        const float ratio = std::clamp(scrollRight_ / maxSc, 0.0f, 1.0f);
                        const float ty = hdrRc.bottom + 6.0f + ratio * ((rightVisH - 12.0f) - thumbH);
                        brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.24f) : Rgba(15, 23, 42, 0.18f));
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pvRc.right - 6.0f, ty, pvRc.right - 2.0f, ty + thumbH), 2.0f, 2.0f), brush_.Get());
                    }
                }
                rt->PopAxisAlignedClip();
            }
        }

        // Footer Hints Bar (hidden in pure empty search bar mode)
        if (!emptyBarOnly) {
            const D2D1_RECT_F ftRc = D2D1::RectF(win.left, bodyBottom, win.right, win.bottom);
            brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.20f) : Rgba(15, 23, 42, 0.032f));
            rt->FillRectangle(ftRc, brush_.Get());
            brush_->SetColor(divider);
            rt->DrawLine(D2D1::Point2F(win.left, ftRc.top + 0.5f), D2D1::Point2F(win.right, ftRc.top + 0.5f), brush_.Get(), 1.0f);

            const wchar_t* leftHint = splitActive_
                ? L"↑↓ 选择 · → 浏览文件夹文档 · ← 返回 · ↵ 打开 · Ctrl+↵ 打开位置"
                : L"↑↓ 选择 · ↵ 打开 · Ctrl+↵ 打开所在位置";
            brush_->SetColor(muted);
            rt->DrawTextW(leftHint, static_cast<UINT32>(wcslen(leftHint)), fontFooter_.Get(),
                          D2D1::RectF(ftRc.left + 18.0f, ftRc.top, ftRc.right - 190.0f, ftRc.bottom), brush_.Get());

            const size_t idxCnt = FileIndex::Instance().IndexedCount();
            wchar_t idxBuf[64]{};
            if (FileIndex::Instance().IsScanning()) {
                swprintf_s(idxBuf, L"索引中 %zu · Esc 关闭", idxCnt);
            } else {
                swprintf_s(idxBuf, L"已索引 %zu 项 · Esc 关闭", idxCnt);
            }
            const wchar_t* rightHint = previewMode_ ? L"Esc 关闭" : idxBuf;
            fontFooter_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            rt->DrawTextW(rightHint, static_cast<UINT32>(wcslen(rightHint)), fontFooter_.Get(),
                          D2D1::RectF(ftRc.right - 220.0f, ftRc.top, ftRc.right - 16.0f, ftRc.bottom), brush_.Get());
            fontFooter_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        rt->PopLayer();
    }

    // 3. Outer specular & hairline border
    brush_->SetColor(isDark_ ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.85f));
    rt->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(win.left + 0.8f, win.top + 0.8f, win.right - 0.8f, win.bottom - 0.8f),
                          kRadiusDip - 0.8f, kRadiusDip - 0.8f),
        brush_.Get(), 1.0f);
    brush_->SetColor(isDark_ ? Rgba(0, 0, 0, 0.45f) : Rgba(15, 23, 42, 0.12f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(win, kRadiusDip, kRadiusDip), brush_.Get(), 0.9f);

    surface_.EndDrawAndPresent(updateWindow);
    rendering_ = false;
}

bool SpotlightWindow::RenderPreview(
    HINSTANCE hInstance,
    bool isDark,
    bool previewFolderSplit,
    const std::wstring& pngPath,
    bool previewEmptyBar) {
    hInstance_ = hInstance;
    isDark_ = isDark;
    previewMode_ = !previewEmptyBar;
    hotkeyLabel_ = "Alt+Space";
    dynamicItems_.clear();
    if (previewEmptyBar) {
        catalog_.clear();
        filteredIndices_.clear();
        query_.clear();
        hasCalc_ = false;
        splitActive_ = false;
        activeIdx_ = 0;
    } else {
        catalog_ = {
            {ItemKind::App, ActionId::None, L"QQ", L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe", L"", L"", L"", "应用"},
            {ItemKind::App, ActionId::None, L"QQ音乐", L"C:\\Program Files\\Tencent\\QQMusic\\QQMusic.exe", L"", L"", L"", "应用"},
            {ItemKind::Folder, ActionId::None, L"QQNT", L"C:\\Program Files\\Tencent\\QQNT", L"C:\\Program Files\\Tencent\\QQNT", L"", L"", "文件夹"},
            {ItemKind::Folder, ActionId::None, L"Tencent Files", L"C:\\Users\\admin\\Documents\\Tencent Files", L"C:\\Users\\admin\\Documents\\Tencent Files", L"", L"", "文件夹"},
            {ItemKind::Document, ActionId::None, L"QQ_聊天备份记录.docx", L"C:\\Users\\admin\\Documents\\QQ_聊天备份记录.docx", L"", L"", L"", "文件"},
            {ItemKind::Document, ActionId::None, L"QQ皮肤配置.json", L"C:\\Users\\admin\\Documents\\QQ皮肤配置.json", L"", L"", L"", "文件"},
        };
        filteredIndices_ = {0, 1, 2, 3, 4, 5};
        query_ = L"QQ";
        hasCalc_ = false;
        activeIdx_ = previewFolderSplit ? 2 : 0;
        UpdateFolderChildrenForActive();
    }

    const float panelW = kPanelWidthDip;
    const float panelH = previewEmptyBar ? kSearchHeightDip : (kSearchHeightDip + kBodyMaxHeightDip + kFooterHeightDip);
    const int pxW = static_cast<int>(std::ceil(panelW + kPad * 2.0f));
    const int pxH = static_cast<int>(std::ceil(panelH + kPad * 2.0f));

    if (FAILED(surface_.Create(
            ctx_, hInstance_,
            L"DeskGridNativeV2_SpotlightPreview",
            L"Spotlight Preview",
            0, 0, pxW, pxH,
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            nullptr, nullptr))) {
        return false;
    }
    surface_.SetDpi(96.0f);
    EnsureResources();
    Render(false);
    const bool ok = SUCCEEDED(surface_.SavePng(pngPath));
    ReleaseResources();
    surface_.Destroy();
    return ok;
}

} // namespace dg
