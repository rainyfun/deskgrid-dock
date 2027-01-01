#include "sys/desktop_organizer.h"

#include <ole2.h>
#include <servprov.h>
#include <CommCtrl.h>
#include <ExDisp.h>
#include <shellapi.h>
#include <ShlObj.h>
#include <ShObjIdl.h>
#include <Shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

#include "sys/app_launcher.h"
#include "sys/icon_loader.h"

using Microsoft::WRL::ComPtr;
using nlohmann::json;

namespace dg {

namespace {

HWND FindDesktopDefView() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    HWND defView = progman ? FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr) : nullptr;
    if (!defView) {
        HWND worker = nullptr;
        while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) != nullptr) {
            defView = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
            if (defView) break;
        }
    }
    return defView;
}

HWND FindDesktopSysListView() {
    HWND defView = FindDesktopDefView();
    return defView ? FindWindowExW(defView, nullptr, L"SysListView32", nullptr) : nullptr;
}

void RefreshDesktopViewF5() {
    HWND defView = FindDesktopDefView();
    if (defView && IsWindow(defView)) {
        PostMessageW(defView, WM_COMMAND, 0x7103, 0);
    }
    const auto userDesk = DesktopOrganizer::UserDesktopDir();
    if (!userDesk.empty()) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, userDesk.wstring().c_str(), nullptr);
    }
}

constexpr const wchar_t* kHideDesktopIconsSubkey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";

const wchar_t* const kSystemDesktopIconClsids[] = {
    L"{645FF040-5081-101B-9F08-00AA002F954E}", // 回收站
    L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}", // 此电脑
    L"{59031a47-3f72-44a7-89c5-5595fe6b30ee}", // 用户的文件
    L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}", // 网络
    L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}", // 控制面板
    L"{2CC5CA98-6485-489A-920E-B3E88A6CCCE3}", // Win11 了解此图片 (Spotlight)
};

class DesktopRedrawGuard {
public:
    explicit DesktopRedrawGuard(HWND lv) : lv_(lv) {
        if (lv_ && IsWindow(lv_)) {
            SendMessageW(lv_, WM_SETREDRAW, FALSE, 0);
        }
    }
    ~DesktopRedrawGuard() {
        Release();
    }
    void Release() {
        if (lv_ && IsWindow(lv_)) {
            SendMessageW(lv_, WM_SETREDRAW, TRUE, 0);
            RedrawWindow(lv_, nullptr, nullptr, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            lv_ = nullptr;
        }
    }
    DesktopRedrawGuard(const DesktopRedrawGuard&) = delete;
    DesktopRedrawGuard& operator=(const DesktopRedrawGuard&) = delete;
private:
    HWND lv_ = nullptr;
};

POINT ScreenToDesktopIconClient(HWND lv, POINT screenPt) {
    POINT clientPt = screenPt;
    if (lv && IsWindow(lv)) {
        ScreenToClient(lv, &clientPt);
        const UINT dpi = GetDpiForWindow(lv);
        const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
        const int halfW = static_cast<int>(std::round(38.0f * scale));
        const int halfH = static_cast<int>(std::round(38.0f * scale));
        clientPt.x = (std::max)(0L, clientPt.x - halfW);
        clientPt.y = (std::max)(0L, clientPt.y - halfH);
    }
    return clientPt;
}

POINT DesktopIconClientToScreen(HWND lv, POINT clientPt) {
    POINT screenPt = clientPt;
    if (lv && IsWindow(lv)) {
        const UINT dpi = GetDpiForWindow(lv);
        const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
        const int halfW = static_cast<int>(std::round(38.0f * scale));
        const int halfH = static_cast<int>(std::round(38.0f * scale));
        screenPt.x += halfW;
        screenPt.y += halfH;
        ClientToScreen(lv, &screenPt);
    }
    return screenPt;
}

bool GetDesktopShellView(ComPtr<IShellView>& outView) {
    ComPtr<IShellWindows> sw;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&sw))) || !sw) {
        return false;
    }
    VARIANT vtEmpty{};
    vtEmpty.vt = VT_EMPTY;
    long hwnd = 0;
    ComPtr<IDispatch> disp;
    if (FAILED(sw->FindWindowSW(&vtEmpty, &vtEmpty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp)) || !disp) {
        return false;
    }
    ComPtr<IServiceProvider> sp;
    if (FAILED(disp.As(&sp)) || !sp) return false;

    ComPtr<IShellBrowser> browser;
    if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) return false;

    return SUCCEEDED(browser->QueryActiveShellView(&outView)) && outView != nullptr;
}

bool GetDesktopFolderView(ComPtr<IFolderView>& outFv, ComPtr<IShellFolder>& outSf) {
    ComPtr<IShellView> view;
    if (!GetDesktopShellView(view)) return false;
    if (FAILED(view.As(&outFv)) || !outFv) return false;
    if (FAILED(outFv->GetFolder(IID_PPV_ARGS(&outSf))) || !outSf) return false;
    return true;
}

bool GetDesktopDropTarget(ComPtr<IDropTarget>& outDropTarget) {
    ComPtr<IShellView> view;
    if (!GetDesktopShellView(view)) return false;
    return SUCCEEDED(view.As(&outDropTarget)) && outDropTarget != nullptr;
}

bool CreateDataObjectForFile(const std::wstring& filePath, ComPtr<IDataObject>& outDataObj) {
    PIDLIST_ABSOLUTE absPidl = nullptr;
    if (FAILED(SHParseDisplayName(filePath.c_str(), nullptr, &absPidl, 0, nullptr)) || !absPidl) {
        return false;
    }
    ComPtr<IShellFolder> parentSf;
    PCUITEMID_CHILD childPidl = nullptr;
    const HRESULT bindHr = SHBindToParent(absPidl, IID_PPV_ARGS(&parentSf), &childPidl);
    bool ok = false;
    if (SUCCEEDED(bindHr) && parentSf && childPidl) {
        const HRESULT uiHr = parentSf->GetUIObjectOf(
            nullptr, 1, &childPidl, IID_IDataObject, nullptr,
            reinterpret_cast<void**>(outDataObj.GetAddressOf()));
        ok = SUCCEEDED(uiHr) && outDataObj != nullptr;
    }
    CoTaskMemFree(absPidl);
    return ok;
}

std::wstring LowerNameKey(const std::wstring& s);

bool DropFileOntoDesktopAt(
    const std::wstring& srcPath,
    const std::wstring& uniqueDst,
    POINT dropScreenPt,
    std::wstring& outDesktopPath) {
    std::error_code ec;
    if (srcPath.empty() || uniqueDst.empty() || !std::filesystem::exists(srcPath, ec)) {
        return false;
    }

    const std::filesystem::path srcFs(srcPath);
    const std::filesystem::path dstFs(uniqueDst);
    std::filesystem::path actualSrc = srcFs;
    bool renamedTemp = false;
    if (LowerNameKey(dstFs.filename().wstring()) != LowerNameKey(srcFs.filename().wstring())) {
        const std::filesystem::path tempSrc = srcFs.parent_path() / dstFs.filename();
        if (!std::filesystem::exists(tempSrc, ec) &&
            MoveFileExW(srcFs.wstring().c_str(), tempSrc.wstring().c_str(), MOVEFILE_WRITE_THROUGH)) {
            actualSrc = tempSrc;
            renamedTemp = true;
        } else {
            return false;
        }
    }

    auto revertTempName = [&]() {
        if (renamedTemp && std::filesystem::exists(actualSrc, ec)) {
            MoveFileExW(actualSrc.wstring().c_str(), srcFs.wstring().c_str(), MOVEFILE_WRITE_THROUGH);
        }
    };

    ComPtr<IDropTarget> dropTarget;
    ComPtr<IDataObject> dataObj;
    if (!GetDesktopDropTarget(dropTarget) || !CreateDataObjectForFile(actualSrc.wstring(), dataObj)) {
        revertTempName();
        return false;
    }

    const POINTL pt{dropScreenPt.x, dropScreenPt.y};
    DWORD effect = DROPEFFECT_MOVE;
    HRESULT hr = dropTarget->DragEnter(dataObj.Get(), MK_LBUTTON | MK_SHIFT, pt, &effect);
    if (SUCCEEDED(hr) && effect != DROPEFFECT_NONE) {
        effect = DROPEFFECT_MOVE;
        dropTarget->DragOver(MK_LBUTTON | MK_SHIFT, pt, &effect);
        effect = DROPEFFECT_MOVE;
        hr = dropTarget->Drop(dataObj.Get(), MK_SHIFT, pt, &effect);
    } else {
        dropTarget->DragLeave();
        revertTempName();
        return false;
    }

    if (FAILED(hr)) {
        revertTempName();
        return false;
    }

    bool landed = false;
    for (int i = 0; i < 30; ++i) {
        if (std::filesystem::exists(dstFs, ec)) {
            landed = true;
            break;
        }
        Sleep(20);
    }
    if (!landed) {
        revertTempName();
        return false;
    }

    if (std::filesystem::exists(actualSrc, ec)) {
        std::filesystem::remove_all(actualSrc, ec);
    }
    outDesktopPath = dstFs.wstring();
    return true;
}

std::wstring ShellItemFullPath(IShellFolder* sf, PCUITEMID_CHILD pidl) {
    if (!sf || !pidl) return {};
    STRRET sr{};
    if (FAILED(sf->GetDisplayNameOf(pidl, SHGDN_FORPARSING, &sr))) return {};
    wchar_t buf[MAX_PATH * 2]{};
    if (FAILED(StrRetToBufW(&sr, pidl, buf, static_cast<UINT>(std::size(buf))))) return {};
    return buf;
}

std::filesystem::path UserProfileDir() {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p)) && p) {
        std::filesystem::path out(p);
        CoTaskMemFree(p);
        return out;
    }
    return {};
}

std::vector<SystemIconPosBackup> SnapshotSystemVirtualIconPositions() {
    std::vector<SystemIconPosBackup> out;
    ComPtr<IFolderView> fv;
    ComPtr<IShellFolder> sf;
    if (!GetDesktopFolderView(fv, sf)) return out;

    const std::wstring profileDir = UserProfileDir().wstring();
    int count = 0;
    if (FAILED(fv->ItemCount(SVGIO_ALLVIEW, &count)) || count <= 0) return out;

    for (int i = 0; i < count; ++i) {
        PITEMID_CHILD pidl = nullptr;
        if (FAILED(fv->Item(i, &pidl)) || !pidl) continue;
        POINT pt{};
        const HRESULT posHr = fv->GetItemPosition(pidl, &pt);
        const std::wstring fullPath = ShellItemFullPath(sf.Get(), pidl);
        CoTaskMemFree(pidl);
        if (FAILED(posHr) || fullPath.empty()) continue;

        const bool isVirtual = (fullPath.rfind(L"::{", 0) == 0);
        const bool isUserProfile = (!profileDir.empty() &&
                                    _wcsicmp(fullPath.c_str(), profileDir.c_str()) == 0);
        if (isVirtual || isUserProfile) {
            out.push_back({fullPath, pt.x, pt.y});
        }
    }
    return out;
}

std::wstring LowerNameKey(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t ch) {
        if (ch == L'/') ch = L'\\';
        return static_cast<wchar_t>(std::towlower(ch));
    });
    while (out.size() > 3 && out.back() == L'\\') out.pop_back();
    return out;
}

std::wstring LowerStemOf(const std::wstring& name) {
    std::wstring s = name;
    const size_t dot = s.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        s.resize(dot);
    }
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

std::wstring LowerExtOf(const std::wstring& path) {
    std::filesystem::path p(path);
    std::wstring ext = p.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return ext;
}

std::string CategoryToJson(OrganizeCategory cat) {
    switch (cat) {
        case OrganizeCategory::App:      return "app";
        case OrganizeCategory::Folder:   return "folder";
        case OrganizeCategory::Document: return "document";
    }
    return "app";
}

OrganizeCategory CategoryFromJson(const std::string& s) {
    if (s == "folder") return OrganizeCategory::Folder;
    if (s == "document") return OrganizeCategory::Document;
    return OrganizeCategory::App;
}

void NotifyDesktopUpdated(const std::filesystem::path& desktopDir) {
    if (desktopDir.empty()) return;
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSH, desktopDir.wstring().c_str(), nullptr);
}

void NotifyAllDesktopsUpdated() {
    NotifyDesktopUpdated(DesktopOrganizer::UserDesktopDir());
    const auto pub = DesktopOrganizer::PublicDesktopDir();
    if (!pub.empty()) NotifyDesktopUpdated(pub);
}

bool MoveFileCrossVolumeSafe(const std::filesystem::path& src, const std::filesystem::path& dst) {
    std::error_code ec;
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (MoveFileExW(src.wstring().c_str(), dst.wstring().c_str(),
                    MOVEFILE_COPY_ALLOWED)) {
        return true;
    }
    // Cross-volume directory fallback via SHFileOperationW (handles folders reliably).
    std::wstring fromBuf = src.wstring();
    fromBuf.push_back(L'\0');
    fromBuf.push_back(L'\0');
    std::wstring toBuf = dst.wstring();
    toBuf.push_back(L'\0');
    toBuf.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_MOVE;
    op.pFrom = fromBuf.c_str();
    op.pTo = toBuf.c_str();
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOF_NOCONFIRMMKDIR;
    return (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted);
}

bool CreateDesktopShortcut(const std::wstring& targetPath, const std::filesystem::path& lnkPath) {
    ComPtr<IShellLinkW> shellLink;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink))) || !shellLink) {
        return false;
    }
    shellLink->SetPath(targetPath.c_str());
    std::filesystem::path tp(targetPath);
    if (tp.has_parent_path()) {
        shellLink->SetWorkingDirectory(tp.parent_path().wstring().c_str());
    }
    ComPtr<IPersistFile> persistFile;
    if (FAILED(shellLink.As(&persistFile)) || !persistFile) {
        return false;
    }
    return SUCCEEDED(persistFile->Save(lnkPath.wstring().c_str(), TRUE));
}

} // namespace

DesktopOrganizer& DesktopOrganizer::Instance() {
    static DesktopOrganizer inst;
    return inst;
}

std::filesystem::path DesktopOrganizer::UserDesktopDir() {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
        std::filesystem::path out(p);
        CoTaskMemFree(p);
        return out;
    }
    return {};
}

std::filesystem::path DesktopOrganizer::PublicDesktopDir() {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_PublicDesktop, 0, nullptr, &p)) && p) {
        std::filesystem::path out(p);
        CoTaskMemFree(p);
        return out;
    }
    return {};
}

std::filesystem::path DesktopOrganizer::ResolveStorageDir(const std::string& configuredDir) {
    if (!configuredDir.empty()) {
        return std::filesystem::path(AppLauncher::Utf8ToWide(configuredDir));
    }
    PWSTR docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
        std::filesystem::path out = std::filesystem::path(docs) / L"DeskGrid收纳";
        CoTaskMemFree(docs);
        return out;
    }
    return {};
}

std::filesystem::path DesktopOrganizer::ResolveFilesStorageDir(const std::string& configuredDir) {
    const auto base = ResolveStorageDir(configuredDir);
    if (base.empty()) return {};
    return base / L"文件与文件夹";
}

void DesktopOrganizer::EnsureFilesSubdirMigrated(const std::string& configuredDir) {
    const auto base = ResolveStorageDir(configuredDir);
    const auto filesDir = ResolveFilesStorageDir(configuredDir);
    if (base.empty() || filesDir.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(filesDir, ec);

    bool changed = false;
    for (auto& e : entries_) {
        if (e.category != OrganizeCategory::Folder && e.category != OrganizeCategory::Document) {
            continue;
        }
        if (e.archivedPath.empty() || !std::filesystem::exists(e.archivedPath, ec)) {
            continue;
        }
        // Auto-repair shortcuts whose .lnk extension was previously stripped during rename (e.g. Development1 -> Development1.lnk)
        std::filesystem::path curPath(e.archivedPath);
        if (!std::filesystem::is_directory(curPath, ec) && curPath.extension().empty()) {
            const std::wstring origExt = LowerExtOf(e.originalPath);
            if (origExt == L".lnk" || origExt == L".url") {
                const std::filesystem::path fixedPath = curPath.wstring() + origExt;
                if (!std::filesystem::exists(fixedPath, ec) && MoveFileW(curPath.c_str(), fixedPath.c_str())) {
                    e.archivedPath = fixedPath.wstring();
                    curPath = fixedPath;
                    changed = true;
                }
            }
        }
        if (!SamePath(curPath.parent_path().wstring(), base.wstring())) {
            continue;
        }
        const std::wstring dstPath = MakeUniqueDestination(filesDir, curPath.filename().wstring());
        if (MoveFileCrossVolumeSafe(curPath, dstPath)) {
            e.archivedPath = dstPath;
            changed = true;
        }
    }
    if (changed) {
        SaveManifest();
    }
}

std::filesystem::path DesktopOrganizer::ManifestPath() {
    PWSTR appData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        std::filesystem::path out = std::filesystem::path(appData) / L"deskgrid-dock-native" / L"organizer-manifest.json";
        CoTaskMemFree(appData);
        return out;
    }
    return {};
}

OrganizeCategory DesktopOrganizer::ClassifyPath(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return OrganizeCategory::Folder;
    }
    const std::wstring ext = LowerExtOf(path);
    if (ext == L".lnk") {
        // Smart .lnk classification: shortcuts targeting folders belong in 文件夹!
        const std::wstring resolved = IconLoader::ResolveShortcutTarget(path);
        if (!resolved.empty()) {
            const DWORD tAttrs = GetFileAttributesW(resolved.c_str());
            if (tAttrs != INVALID_FILE_ATTRIBUTES && (tAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                return OrganizeCategory::Folder;
            }
        }
        return OrganizeCategory::App;
    }
    if (ext == L".url" || ext == L".exe" ||
        ext == L".appref-ms" || ext == L".bat" || ext == L".cmd" || ext == L".msi") {
        return OrganizeCategory::App;
    }
    return OrganizeCategory::Document;
}

std::wstring DesktopOrganizer::CategorySubdirName(OrganizeCategory cat) {
    switch (cat) {
        case OrganizeCategory::App:      return L"应用";
        case OrganizeCategory::Folder:   return L"文件夹";
        case OrganizeCategory::Document: return L"文档";
    }
    return L"应用";
}

std::wstring DesktopOrganizer::CategoryDisplayName(OrganizeCategory cat) {
    return CategorySubdirName(cat);
}

std::wstring DesktopOrganizer::NormalizeLower(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t ch) {
        if (ch == L'/') ch = L'\\';
        return static_cast<wchar_t>(std::towlower(ch));
    });
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    return out;
}

bool DesktopOrganizer::SamePath(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    return NormalizeLower(a) == NormalizeLower(b);
}

bool DesktopOrganizer::IsPathOnDesktop(const std::wstring& path) {
    if (path.empty()) return false;
    const std::wstring parent = std::filesystem::path(path).parent_path().wstring();
    const auto userDesk = UserDesktopDir();
    if (!userDesk.empty() && SamePath(parent, userDesk.wstring())) return true;
    const auto pubDesk = PublicDesktopDir();
    if (!pubDesk.empty() && SamePath(parent, pubDesk.wstring())) return true;
    return false;
}

bool DesktopOrganizer::RunElevatedMoveBatch(const std::vector<std::pair<std::wstring, std::wstring>>& moves) {
    if (moves.empty()) return false;
    wchar_t tempDir[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempDir) == 0) return false;

    const std::wstring jsonPath = std::wstring(tempDir) + L"dg_elevated_moves_" + std::to_wstring(GetTickCount64()) + L".json";
    json arr = json::array();
    for (const auto& [from, to] : moves) {
        arr.push_back({
            {"from", AppLauncher::WideToUtf8(from)},
            {"to", AppLauncher::WideToUtf8(to)},
        });
    }
    {
        std::ofstream ofs(std::filesystem::path(jsonPath), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        const std::string text = arr.dump(-1, ' ', false, json::error_handler_t::replace);
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    wchar_t exePath[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    const std::wstring params = L"--elevated-move-batch \"" + jsonPath + L"\"";

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    bool ok = false;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 60000);
        DWORD exitCode = 1;
        GetExitCodeProcess(sei.hProcess, &exitCode);
        CloseHandle(sei.hProcess);
        ok = (exitCode == 0);
    }
    DeleteFileW(jsonPath.c_str());
    return ok;
}

int DesktopOrganizer::ExecuteElevatedMoveBatchFile(const std::wstring& jsonPath) {
    std::ifstream ifs(std::filesystem::path(jsonPath), std::ios::binary);
    if (!ifs.is_open()) return 1;
    const std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();
    try {
        const json arr = json::parse(text);
        if (!arr.is_array()) return 1;
        int moved = 0;
        for (const auto& item : arr) {
            if (!item.is_object()) continue;
            const std::wstring from = AppLauncher::Utf8ToWide(item.value("from", ""));
            const std::wstring to = AppLauncher::Utf8ToWide(item.value("to", ""));
            if (from.empty() || to.empty()) continue;
            if (MoveFileCrossVolumeSafe(from, to)) {
                ++moved;
            }
        }
        return moved > 0 ? 0 : 2;
    } catch (...) {
        return 3;
    }
}

std::wstring DesktopOrganizer::MakeUniqueDestination(const std::filesystem::path& dir, const std::wstring& fileName) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::filesystem::path candidate = dir / fileName;
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate.wstring();
    }
    const std::filesystem::path base(fileName);
    const std::wstring stem = base.stem().wstring();
    const std::wstring ext = base.extension().wstring();
    for (int n = 2; n < 500; ++n) {
        candidate = dir / (stem + L" (" + std::to_wstring(n) + L")" + ext);
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate.wstring();
        }
    }
    return candidate.wstring();
}

std::string DesktopOrganizer::GenerateEntryId(const std::wstring& path) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const size_t h = std::hash<std::wstring>{}(NormalizeLower(path));
    std::ostringstream oss;
    oss << std::hex << h << "_" << (now & 0xFFFFFF);
    return oss.str();
}

std::unordered_map<std::wstring, POINT> DesktopOrganizer::SnapshotDesktopIconPositions() {
    std::unordered_map<std::wstring, POINT> map;
    ComPtr<IFolderView> fv;
    ComPtr<IShellFolder> sf;
    if (!GetDesktopFolderView(fv, sf)) return map;

    int count = 0;
    if (FAILED(fv->ItemCount(SVGIO_ALLVIEW, &count)) || count <= 0) return map;

    for (int i = 0; i < count; ++i) {
        PITEMID_CHILD pidl = nullptr;
        if (FAILED(fv->Item(i, &pidl)) || !pidl) continue;

        POINT pt{};
        const HRESULT posHr = fv->GetItemPosition(pidl, &pt);
        const std::wstring fullPath = ShellItemFullPath(sf.Get(), pidl);
        CoTaskMemFree(pidl);

        if (SUCCEEDED(posHr) && !fullPath.empty()) {
            const std::wstring fullLower = LowerNameKey(fullPath);
            map[fullLower] = pt;
            const std::wstring fname = LowerNameKey(std::filesystem::path(fullPath).filename().wstring());
            if (!fname.empty() && map.find(fname) == map.end()) {
                map[fname] = pt;
            }
            const std::wstring stem = LowerStemOf(std::filesystem::path(fullPath).filename().wstring());
            if (!stem.empty() && map.find(stem) == map.end()) {
                map[stem] = pt;
            }
        }
    }
    return map;
}

void DesktopOrganizer::RestoreDesktopIconPositions(
    const std::vector<std::pair<std::wstring, POINT>>& targets,
    bool alreadyClientCoords) {
    if (targets.empty()) return;
    ComPtr<IFolderView> fv;
    ComPtr<IShellFolder> sf;
    if (!GetDesktopFolderView(fv, sf)) return;

    HWND lv = FindDesktopSysListView();
    std::unordered_map<std::wstring, POINT> wantedFull;
    std::unordered_map<std::wstring, POINT> wantedName;
    for (const auto& [pathOrName, pt] : targets) {
        const POINT clientPt = alreadyClientCoords ? pt : ScreenToDesktopIconClient(lv, pt);
        const std::wstring full = LowerNameKey(pathOrName);
        if (!full.empty()) wantedFull[full] = clientPt;
        const std::wstring fname = LowerNameKey(std::filesystem::path(pathOrName).filename().wstring());
        if (!fname.empty()) wantedName[fname] = clientPt;
        const std::wstring stem = LowerStemOf(std::filesystem::path(pathOrName).filename().wstring());
        if (!stem.empty() && wantedName.find(stem) == wantedName.end()) wantedName[stem] = clientPt;
    }

    int count = 0;
    if (FAILED(fv->ItemCount(SVGIO_ALLVIEW, &count)) || count <= 0) return;

    std::vector<PCUITEMID_CHILD> pidls;
    std::vector<PITEMID_CHILD> ownedPidls;
    std::vector<POINT> pts;
    pidls.reserve(targets.size());
    ownedPidls.reserve(targets.size());
    pts.reserve(targets.size());

    for (int i = 0; i < count; ++i) {
        PITEMID_CHILD pidl = nullptr;
        if (FAILED(fv->Item(i, &pidl)) || !pidl) continue;

        const std::wstring fullPath = ShellItemFullPath(sf.Get(), pidl);
        if (fullPath.empty()) {
            CoTaskMemFree(pidl);
            continue;
        }
        const std::wstring fullLower = LowerNameKey(fullPath);
        bool matched = false;
        POINT targetPt{};
        auto fIt = wantedFull.find(fullLower);
        if (fIt != wantedFull.end()) {
            matched = true;
            targetPt = fIt->second;
        } else {
            const std::wstring fn = LowerNameKey(std::filesystem::path(fullPath).filename().wstring());
            auto nIt = wantedName.find(fn);
            if (nIt == wantedName.end()) {
                nIt = wantedName.find(LowerStemOf(std::filesystem::path(fullPath).filename().wstring()));
            }
            if (nIt != wantedName.end()) {
                matched = true;
                targetPt = nIt->second;
            }
        }
        if (matched) {
            ownedPidls.push_back(pidl);
            pidls.push_back(pidl);
            pts.push_back(targetPt);
        } else {
            CoTaskMemFree(pidl);
        }
    }

    if (!pidls.empty()) {
        fv->SelectAndPositionItems(
            static_cast<UINT>(pidls.size()),
            pidls.data(),
            pts.data(),
            SVSI_POSITIONITEM);
    }
    for (PITEMID_CHILD p : ownedPidls) {
        CoTaskMemFree(p);
    }
}

void DesktopOrganizer::PlaceDesktopIconAtClientPoint(const std::wstring& filePathOrName, POINT clientPt) {
    const std::wstring targetFull = LowerNameKey(filePathOrName);
    const std::wstring targetName = LowerNameKey(std::filesystem::path(filePathOrName).filename().wstring());
    const std::wstring targetStem = LowerStemOf(std::filesystem::path(filePathOrName).filename().wstring());
    // Poll while ListView redraw is frozen until Explorer indexes the restored item (up to ~2.1s).
    for (int attempt = 0; attempt < 60; ++attempt) {
        const auto pos = SnapshotDesktopIconPositions();
        if (pos.find(targetFull) != pos.end() || pos.find(targetName) != pos.end() || pos.find(targetStem) != pos.end()) {
            RestoreDesktopIconPositions({{filePathOrName, clientPt}}, /*alreadyClientCoords=*/true);
            return;
        }
        Sleep(35);
    }
    RestoreDesktopIconPositions({{filePathOrName, clientPt}}, /*alreadyClientCoords=*/true);
}

void DesktopOrganizer::PlaceDesktopIconAtScreenPoint(const std::wstring& fileName, POINT screenPt) {
    HWND lv = FindDesktopSysListView();
    const POINT clientPt = ScreenToDesktopIconClient(lv, screenPt);
    NotifyAllDesktopsUpdated();
    PlaceDesktopIconAtClientPoint(fileName, clientPt);
}

int DesktopOrganizer::MoveDesktopIconsAwayFromRects(const std::vector<RECT>& forbiddenScreenRects) {
    if (forbiddenScreenRects.empty()) return 0;

    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return 0;

    ComPtr<IFolderView> fv;
    ComPtr<IShellFolder> sf;
    if (!GetDesktopFolderView(fv, sf)) return 0;

    // Respect Windows auto-arrange; never fight the shell in a rearrange loop.
    ComPtr<IFolderView2> fv2;
    if (SUCCEEDED(fv.As(&fv2)) && fv2) {
        DWORD folderFlags = 0;
        if (SUCCEEDED(fv2->GetCurrentFolderFlags(&folderFlags)) && (folderFlags & FWF_AUTOARRANGE) != 0) {
            return 0;
        }
    }

    const UINT dpi = GetDpiForWindow(lv);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const DWORD spacing = ListView_GetItemSpacing(lv, FALSE);
    int cellW = static_cast<int>(LOWORD(spacing));
    int cellH = static_cast<int>(HIWORD(spacing));
    if (cellW < 48) cellW = static_cast<int>(std::lround(90.0f * scale));
    if (cellH < 48) cellH = static_cast<int>(std::lround(104.0f * scale));
    const int iconW = static_cast<int>(std::lround(76.0f * scale));
    const int iconH = static_cast<int>(std::lround(88.0f * scale));
    const int pad = static_cast<int>(std::lround(8.0f * scale));

    RECT wa{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
        wa = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    POINT waTL{wa.left, wa.top};
    POINT waBR{wa.right, wa.bottom};
    ScreenToClient(lv, &waTL);
    ScreenToClient(lv, &waBR);

    const int minX = static_cast<int>(waTL.x) + static_cast<int>(std::lround(14.0f * scale));
    const int minY = static_cast<int>(waTL.y) + static_cast<int>(std::lround(14.0f * scale));
    const int maxX = (std::max)(minX, static_cast<int>(waBR.x) - cellW - static_cast<int>(std::lround(10.0f * scale)));
    const int maxY = (std::max)(minY, static_cast<int>(waBR.y) - cellH - static_cast<int>(std::lround(96.0f * scale)));

    std::vector<RECT> forbiddenClient;
    forbiddenClient.reserve(forbiddenScreenRects.size());
    for (const auto& sr : forbiddenScreenRects) {
        POINT tl{sr.left, sr.top};
        POINT br{sr.right, sr.bottom};
        ScreenToClient(lv, &tl);
        ScreenToClient(lv, &br);
        LONG fl = tl.x - pad;
        LONG ft = tl.y - pad;
        // Seal narrow gaps between top-left origin and cards so newly dropped icons never slip in.
        if (fl - minX < cellW) {
            fl = (std::min)(0L, static_cast<LONG>(minX - pad));
        }
        if (ft - minY < cellH) {
            ft = (std::min)(0L, static_cast<LONG>(minY - pad));
        }
        forbiddenClient.push_back(RECT{fl, ft, br.x + pad, br.y + pad});
    }

    auto rectsOverlap = [](const RECT& a, const RECT& b) {
        return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
    };
    auto hitsForbidden = [&](const RECT& r) {
        for (const auto& f : forbiddenClient) {
            if (rectsOverlap(r, f)) return true;
        }
        return false;
    };

    int count = 0;
    if (FAILED(fv->ItemCount(SVGIO_ALLVIEW, &count)) || count <= 0) return 0;

    struct ConflictingItem {
        PITEMID_CHILD pidl = nullptr;
        POINT pt{};
    };
    std::vector<POINT> occupiedPts;
    std::vector<ConflictingItem> conflicting;
    occupiedPts.reserve(static_cast<size_t>(count));

    for (int i = 0; i < count; ++i) {
        PITEMID_CHILD pidl = nullptr;
        if (FAILED(fv->Item(i, &pidl)) || !pidl) continue;
        POINT pt{};
        if (FAILED(fv->GetItemPosition(pidl, &pt))) {
            CoTaskMemFree(pidl);
            continue;
        }
        const RECT iconRc{pt.x, pt.y, pt.x + iconW, pt.y + iconH};
        if (hitsForbidden(iconRc)) {
            conflicting.push_back({pidl, pt});
        } else {
            occupiedPts.push_back(pt);
            CoTaskMemFree(pidl);
        }
    }

    if (conflicting.empty()) return 0;

    std::sort(conflicting.begin(), conflicting.end(), [](const ConflictingItem& a, const ConflictingItem& b) {
        if (a.pt.x != b.pt.x) return a.pt.x < b.pt.x;
        return a.pt.y < b.pt.y;
    });

    // Align grid origin to existing safe icons when available, otherwise use safe work-area origin.
    int gridOriginX = minX;
    int gridOriginY = minY;
    if (!occupiedPts.empty()) {
        int bestX = occupiedPts[0].x;
        int bestY = occupiedPts[0].y;
        for (const auto& op : occupiedPts) {
            if (op.x >= minX - cellW && op.x < bestX) bestX = op.x;
            if (op.y >= minY - cellH && op.y < bestY) bestY = op.y;
        }
        const int colShift = ((bestX - minX) % cellW + cellW) % cellW;
        const int rowShift = ((bestY - minY) % cellH + cellH) % cellH;
        gridOriginX = minX + (colShift < cellW / 2 ? colShift : 0);
        gridOriginY = minY + (rowShift < cellH / 2 ? rowShift : 0);
    }

    const int minDistX = static_cast<int>(std::lround(cellW * 0.72));
    const int minDistY = static_cast<int>(std::lround(cellH * 0.72));
    auto isOccupied = [&](int x, int y) {
        for (const auto& op : occupiedPts) {
            if (std::abs(x - static_cast<int>(op.x)) < minDistX &&
                std::abs(y - static_cast<int>(op.y)) < minDistY) {
                return true;
            }
        }
        return false;
    };

    std::vector<PCUITEMID_CHILD> pidls;
    std::vector<POINT> targetPts;
    pidls.reserve(conflicting.size());
    targetPts.reserve(conflicting.size());

    for (const auto& item : conflicting) {
        bool placed = false;
        POINT chosen = item.pt;
        // Column-major scan (left-to-right, top-to-bottom), matching Windows desktop convention.
        for (int gx = gridOriginX; gx <= maxX && !placed; gx += cellW) {
            for (int gy = gridOriginY; gy <= maxY; gy += cellH) {
                const RECT candRc{gx, gy, gx + iconW, gy + iconH};
                if (hitsForbidden(candRc)) continue;
                if (isOccupied(gx, gy)) continue;
                chosen = POINT{gx, gy};
                placed = true;
                break;
            }
        }
        if (placed) {
            pidls.push_back(item.pidl);
            targetPts.push_back(chosen);
            occupiedPts.push_back(chosen);
        }
    }

    int movedCount = 0;
    if (!pidls.empty()) {
        const HRESULT hr = fv->SelectAndPositionItems(
            static_cast<UINT>(pidls.size()),
            pidls.data(),
            targetPts.data(),
            SVSI_POSITIONITEM);
        if (SUCCEEDED(hr)) {
            movedCount = static_cast<int>(pidls.size());
        }
    }

    for (const auto& item : conflicting) {
        CoTaskMemFree(item.pidl);
    }
    return movedCount;
}

int DesktopOrganizer::MoveDesktopIconsAwayFromRectsWithFreeze(
    const std::vector<RECT>& forbiddenScreenRects,
    int maxWaitMs) {
    if (forbiddenScreenRects.empty()) {
        UnfreezeDesktopRedrawImmediate();
        return 0;
    }

    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return 0;

    // Fast-path check for Windows auto-arrange before freezing desktop redraw.
    ComPtr<IFolderView> fv;
    ComPtr<IShellFolder> sf;
    if (GetDesktopFolderView(fv, sf)) {
        ComPtr<IFolderView2> fv2;
        if (SUCCEEDED(fv.As(&fv2)) && fv2) {
            DWORD folderFlags = 0;
            if (SUCCEEDED(fv2->GetCurrentFolderFlags(&folderFlags)) && (folderFlags & FWF_AUTOARRANGE) != 0) {
                UnfreezeDesktopRedrawImmediate();
                return 0;
            }
        }
    }

    DesktopRedrawGuard redrawGuard(lv);
    int totalMoved = 0;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>((std::max)(20, maxWaitMs));
    while (true) {
        const int n = MoveDesktopIconsAwayFromRects(forbiddenScreenRects);
        totalMoved += n;
        if (n > 0) {
            // Brief follow-up sweep catches a second file landing in the same batch.
            Sleep(15);
            totalMoved += MoveDesktopIconsAwayFromRects(forbiddenScreenRects);
            break;
        }
        if (GetTickCount64() >= deadline) {
            break;
        }
        Sleep(12);
    }
    redrawGuard.Release();
    return totalMoved;
}

void DesktopOrganizer::FreezeDesktopRedrawImmediate() {
    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return;
    DWORD_PTR dummy = 0;
    SendMessageTimeoutW(lv, WM_SETREDRAW, FALSE, 0, SMTO_ABORTIFHUNG, 25, &dummy);
}

void DesktopOrganizer::UnfreezeDesktopRedrawImmediate() {
    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return;
    DWORD_PTR dummy = 0;
    SendMessageTimeoutW(lv, WM_SETREDRAW, TRUE, 0, SMTO_ABORTIFHUNG, 25, &dummy);
    RedrawWindow(lv, nullptr, nullptr, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

std::string DesktopOrganizer::SessionKey(const std::wstring& pathOrName) {
    return AppLauncher::WideToUtf8(NormalizeLower(std::filesystem::path(pathOrName).filename().wstring()));
}

void DesktopOrganizer::RecordSession(const OrganizedEntry& e) {
    const std::string key = SessionKey(e.originalPath);
    if (key.empty()) return;
    lastSession_.erase(std::remove_if(lastSession_.begin(), lastSession_.end(),
        [&](const SessionRecord& r) { return r.key == key; }), lastSession_.end());
    if (e.customGroup.empty() && !e.pinnedToDock) return; // nothing worth remembering
    lastSession_.push_back({key, e.customGroup, e.pinnedToDock});
}

void DesktopOrganizer::ApplySession(OrganizedEntry& e) {
    const std::string key = SessionKey(e.originalPath);
    auto it = std::find_if(lastSession_.begin(), lastSession_.end(),
        [&](const SessionRecord& r) { return r.key == key; });
    if (it == lastSession_.end()) return;
    if (!it->customGroup.empty() &&
        std::find(customGroups_.begin(), customGroups_.end(), it->customGroup) != customGroups_.end()) {
        e.customGroup = it->customGroup;
    }
    if (it->pinnedToDock) {
        e.pinnedToDock = true;
        snapshotPinnedIds_.push_back(e.id);
    }
    lastSession_.erase(it);
}

std::vector<std::string> DesktopOrganizer::TakeSnapshotPinnedIds() {
    std::vector<std::string> out;
    out.swap(snapshotPinnedIds_);
    return out;
}

void DesktopOrganizer::SetRestoreOrganizedOnStartup(bool enable) {
    if (restoreOrganizedOnStartup_ == enable) return;
    restoreOrganizedOnStartup_ = enable;
    SaveManifest();
}

void DesktopOrganizer::SetRestoreLifecycleCallbacks(
    std::function<void()> onBefore,
    std::function<void(int restoredCount)> onAfter) {
    onBeforeRestore_ = std::move(onBefore);
    onAfterRestore_ = std::move(onAfter);
}

namespace {
struct RestoreLifecycleScope {
    const std::function<void(int)>& onAfter;
    int count = 0;

    RestoreLifecycleScope(const std::function<void()>& onBefore, const std::function<void(int)>& onAfterFn)
        : onAfter(onAfterFn) {
        if (onBefore) onBefore();
    }
    ~RestoreLifecycleScope() {
        if (onAfter) onAfter(count);
    }
};
} // namespace

void DesktopOrganizer::LoadManifest() {
    restoreOrganizedOnStartup_ = false;
    systemIconsHidden_ = false;
    systemIconBackups_.clear();
    systemIconPositions_.clear();
    lastSession_.clear();
    entries_.clear();
    customGroups_.clear();
    dockPinnedGroups_.clear();
    const auto mp = ManifestPath();
    if (mp.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(mp, ec)) return;

    std::ifstream ifs(mp, std::ios::binary);
    if (!ifs.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    try {
        const json root = json::parse(content);
        restoreOrganizedOnStartup_ = root.value("restoreOrganizedOnStartup", false);
        systemIconsHidden_ = root.value("systemIconsHidden", false);
        if (root.contains("systemIconBackups") && root["systemIconBackups"].is_array()) {
            for (const auto& b : root["systemIconBackups"]) {
                if (!b.is_object()) continue;
                HiddenSystemIconBackup rec;
                rec.clsid = b.value("clsid", "");
                rec.existed = b.value("existed", false);
                rec.originalValue = b.value("originalValue", 0u);
                if (!rec.clsid.empty()) systemIconBackups_.push_back(std::move(rec));
            }
        }
        if (root.contains("systemIconPositions") && root["systemIconPositions"].is_array()) {
            for (const auto& p : root["systemIconPositions"]) {
                if (!p.is_object()) continue;
                SystemIconPosBackup pos;
                pos.parsingName = AppLauncher::Utf8ToWide(p.value("parsingName", ""));
                pos.x = p.value("x", 0);
                pos.y = p.value("y", 0);
                if (!pos.parsingName.empty()) systemIconPositions_.push_back(std::move(pos));
            }
        }
        if (root.contains("customGroups") && root["customGroups"].is_array()) {
            for (const auto& g : root["customGroups"]) {
                if (g.is_string()) {
                    const std::string gs = g.get<std::string>();
                    if (!gs.empty() && std::find(customGroups_.begin(), customGroups_.end(), gs) == customGroups_.end()) {
                        customGroups_.push_back(gs);
                    }
                }
            }
        }
        if (root.contains("dockPinnedGroups") && root["dockPinnedGroups"].is_array()) {
            for (const auto& g : root["dockPinnedGroups"]) {
                if (g.is_string()) {
                    const std::string gs = g.get<std::string>();
                    if (!gs.empty() &&
                        std::find(customGroups_.begin(), customGroups_.end(), gs) != customGroups_.end() &&
                        std::find(dockPinnedGroups_.begin(), dockPinnedGroups_.end(), gs) == dockPinnedGroups_.end()) {
                        dockPinnedGroups_.push_back(gs);
                    }
                }
            }
        }
        if (root.contains("lastSession") && root["lastSession"].is_array()) {
            for (const auto& r : root["lastSession"]) {
                if (!r.is_object()) continue;
                SessionRecord rec;
                rec.key = r.value("key", "");
                rec.customGroup = r.value("customGroup", "");
                rec.pinnedToDock = r.value("pinnedToDock", false);
                if (!rec.key.empty()) lastSession_.push_back(std::move(rec));
            }
        }
        if (!root.contains("entries") || !root["entries"].is_array()) return;
        for (const auto& item : root["entries"]) {
            if (!item.is_object()) continue;
            OrganizedEntry e;
            e.id = item.value("id", "");
            e.displayName = AppLauncher::Utf8ToWide(item.value("displayName", ""));
            e.originalPath = AppLauncher::Utf8ToWide(item.value("originalPath", ""));
            e.archivedPath = AppLauncher::Utf8ToWide(item.value("archivedPath", ""));
            e.category = CategoryFromJson(item.value("category", "app"));
            e.hasDesktopPos = item.value("hasDesktopPos", false);
            e.desktopX = item.value("desktopX", 0);
            e.desktopY = item.value("desktopY", 0);
            e.pinnedToDock = item.value("pinnedToDock", false);
            e.customGroup = item.value("customGroup", "");
            if (!e.customGroup.empty() &&
                std::find(customGroups_.begin(), customGroups_.end(), e.customGroup) == customGroups_.end()) {
                customGroups_.push_back(e.customGroup);
            }
            if (!e.archivedPath.empty() && std::filesystem::exists(e.archivedPath, ec)) {
                entries_.push_back(std::move(e));
            }
        }
    } catch (...) {
    }
}

bool DesktopOrganizer::SaveManifest() const {
    const auto mp = ManifestPath();
    if (mp.empty()) return false;
    try {
        std::error_code ec;
        std::filesystem::create_directories(mp.parent_path(), ec);

        json arr = json::array();
        for (const auto& e : entries_) {
            arr.push_back({
                {"id", e.id},
                {"displayName", AppLauncher::WideToUtf8(e.displayName)},
                {"originalPath", AppLauncher::WideToUtf8(e.originalPath)},
                {"archivedPath", AppLauncher::WideToUtf8(e.archivedPath)},
                {"category", CategoryToJson(e.category)},
                {"hasDesktopPos", e.hasDesktopPos},
                {"desktopX", e.desktopX},
                {"desktopY", e.desktopY},
                {"pinnedToDock", e.pinnedToDock},
                {"customGroup", e.customGroup},
            });
        }
        json groupsArr = json::array();
        for (const auto& g : customGroups_) {
            groupsArr.push_back(g);
        }
        json pinnedArr = json::array();
        for (const auto& g : dockPinnedGroups_) {
            pinnedArr.push_back(g);
        }
        json sessionArr = json::array();
        for (const auto& r : lastSession_) {
            sessionArr.push_back({{"key", r.key}, {"customGroup", r.customGroup}, {"pinnedToDock", r.pinnedToDock}});
        }
        json sysBackupsArr = json::array();
        for (const auto& b : systemIconBackups_) {
            sysBackupsArr.push_back({
                {"clsid", b.clsid},
                {"existed", b.existed},
                {"originalValue", b.originalValue},
            });
        }
        json sysPosArr = json::array();
        for (const auto& p : systemIconPositions_) {
            sysPosArr.push_back({
                {"parsingName", AppLauncher::WideToUtf8(p.parsingName)},
                {"x", p.x},
                {"y", p.y},
            });
        }
        json root = {
            {"version", 2},
            {"restoreOrganizedOnStartup", restoreOrganizedOnStartup_},
            {"systemIconsHidden", systemIconsHidden_},
            {"systemIconBackups", std::move(sysBackupsArr)},
            {"systemIconPositions", std::move(sysPosArr)},
            {"lastSession", std::move(sessionArr)},
            {"customGroups", std::move(groupsArr)},
            {"dockPinnedGroups", std::move(pinnedArr)},
            {"entries", std::move(arr)},
        };
        const std::string text = root.dump(2, ' ', false, json::error_handler_t::replace);

        const std::filesystem::path tmp = mp.wstring() + L".tmp";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return false;
            ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        }
        return MoveFileExW(tmp.wstring().c_str(), mp.wstring().c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    } catch (...) {
        return false;
    }
}

size_t DesktopOrganizer::CountByCustomGroup(const std::string& groupName) const {
    size_t n = 0;
    for (const auto& e : entries_) {
        if (e.customGroup == groupName) ++n;
    }
    return n;
}

bool DesktopOrganizer::AddCustomGroup(const std::string& groupName) {
    if (groupName.empty()) return false;
    if (std::find(customGroups_.begin(), customGroups_.end(), groupName) != customGroups_.end()) {
        return false;
    }
    customGroups_.push_back(groupName);
    SaveManifest();
    return true;
}

bool DesktopOrganizer::RenameCustomGroup(const std::string& oldName, const std::string& newName) {
    if (oldName.empty() || newName.empty() || oldName == newName) return false;
    auto it = std::find(customGroups_.begin(), customGroups_.end(), oldName);
    if (it == customGroups_.end()) return false;
    if (std::find(customGroups_.begin(), customGroups_.end(), newName) != customGroups_.end()) return false;
    *it = newName;
    for (auto& p : dockPinnedGroups_) {
        if (p == oldName) p = newName;
    }
    for (auto& e : entries_) {
        if (e.customGroup == oldName) e.customGroup = newName;
    }
    SaveManifest();
    return true;
}

bool DesktopOrganizer::DeleteCustomGroup(const std::string& groupName) {
    auto it = std::find(customGroups_.begin(), customGroups_.end(), groupName);
    if (it == customGroups_.end()) return false;
    customGroups_.erase(it);
    dockPinnedGroups_.erase(
        std::remove(dockPinnedGroups_.begin(), dockPinnedGroups_.end(), groupName),
        dockPinnedGroups_.end());
    for (auto& e : entries_) {
        if (e.customGroup == groupName) e.customGroup.clear();
    }
    SaveManifest();
    return true;
}

bool DesktopOrganizer::IsGroupPinnedToDock(const std::string& groupName) const {
    return std::find(dockPinnedGroups_.begin(), dockPinnedGroups_.end(), groupName) != dockPinnedGroups_.end();
}

bool DesktopOrganizer::SetGroupPinnedToDock(const std::string& groupName, bool pinned) {
    if (groupName.empty()) return false;
    auto it = std::find(dockPinnedGroups_.begin(), dockPinnedGroups_.end(), groupName);
    if (pinned) {
        if (std::find(customGroups_.begin(), customGroups_.end(), groupName) == customGroups_.end()) {
            return false;
        }
        if (it != dockPinnedGroups_.end()) return false;
        dockPinnedGroups_.push_back(groupName);
        // Keep pinned groups in customGroups_ order for predictable Dock placement
        std::vector<std::string> ordered;
        ordered.reserve(dockPinnedGroups_.size());
        for (const auto& g : customGroups_) {
            if (std::find(dockPinnedGroups_.begin(), dockPinnedGroups_.end(), g) != dockPinnedGroups_.end()) {
                ordered.push_back(g);
            }
        }
        dockPinnedGroups_ = std::move(ordered);
        SaveManifest();
        return true;
    } else {
        if (it == dockPinnedGroups_.end()) return false;
        dockPinnedGroups_.erase(it);
        SaveManifest();
        return true;
    }
}

bool DesktopOrganizer::ReorderEntriesByIds(const std::vector<std::string>& orderedIds) {
    if (orderedIds.size() < 2) return false;
    std::vector<size_t> slots;
    std::unordered_map<std::string, OrganizedEntry> byId;
    slots.reserve(orderedIds.size());
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (std::find(orderedIds.begin(), orderedIds.end(), entries_[i].id) != orderedIds.end()) {
            slots.push_back(i);
            byId[entries_[i].id] = entries_[i];
        }
    }
    if (slots.size() != orderedIds.size()) return false;
    bool changed = false;
    for (size_t k = 0; k < slots.size(); ++k) {
        auto found = byId.find(orderedIds[k]);
        if (found == byId.end()) return false;
        if (entries_[slots[k]].id != found->second.id) {
            entries_[slots[k]] = std::move(found->second);
            changed = true;
        }
    }
    if (changed) SaveManifest();
    return changed;
}

bool DesktopOrganizer::ReorderCustomGroup(size_t fromIdx, size_t toIdx) {
    if (fromIdx >= customGroups_.size() || toIdx >= customGroups_.size() || fromIdx == toIdx) {
        return false;
    }
    std::string moved = std::move(customGroups_[fromIdx]);
    customGroups_.erase(customGroups_.begin() + static_cast<ptrdiff_t>(fromIdx));
    customGroups_.insert(customGroups_.begin() + static_cast<ptrdiff_t>(toIdx), std::move(moved));
    if (!dockPinnedGroups_.empty()) {
        std::vector<std::string> ordered;
        ordered.reserve(dockPinnedGroups_.size());
        for (const auto& g : customGroups_) {
            if (std::find(dockPinnedGroups_.begin(), dockPinnedGroups_.end(), g) != dockPinnedGroups_.end()) {
                ordered.push_back(g);
            }
        }
        dockPinnedGroups_ = std::move(ordered);
    }
    SaveManifest();
    return true;
}

bool DesktopOrganizer::SetEntryCustomGroup(const std::string& entryId, const std::string& groupName) {
    bool found = false;
    for (auto& e : entries_) {
        if (e.id == entryId) {
            if (!groupName.empty() &&
                std::find(customGroups_.begin(), customGroups_.end(), groupName) == customGroups_.end()) {
                customGroups_.push_back(groupName);
            }
            e.customGroup = groupName;
            found = true;
            break;
        }
    }
    if (found) SaveManifest();
    return found;
}

size_t DesktopOrganizer::CountByCategory(OrganizeCategory cat) const {
    size_t n = 0;
    for (const auto& e : entries_) {
        if (e.category == cat) ++n;
    }
    return n;
}

const OrganizedEntry* DesktopOrganizer::FindById(const std::string& id) const {
    for (const auto& e : entries_) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

const OrganizedEntry* DesktopOrganizer::FindByArchivedPath(const std::wstring& path) const {
    for (const auto& e : entries_) {
        if (SamePath(e.archivedPath, path)) return &e;
    }
    return nullptr;
}

namespace {

std::wstring CurrentProcessExePath() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return (len > 0 && len < std::size(buf)) ? std::wstring(buf, len) : std::wstring{};
}

bool SameDriveLetter(const std::wstring& a, const std::wstring& b) {
    if (a.size() < 2 || b.size() < 2 || a[1] != L':' || b[1] != L':') return false;
    return std::towlower(a[0]) == std::towlower(b[0]);
}

std::filesystem::path ResolveSameVolumeSelfArchiveDir(
    const std::wstring& selfExe,
    const std::filesystem::path& preferredDir) {
    if (SameDriveLetter(selfExe, preferredDir.wstring())) {
        return preferredDir;
    }
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        std::filesystem::path fallback = std::filesystem::path(localAppData) / L"deskgrid-dock-native" / L"self_archive";
        CoTaskMemFree(localAppData);
        if (SameDriveLetter(selfExe, fallback.wstring())) {
            std::error_code ec;
            std::filesystem::create_directories(fallback, ec);
            return fallback;
        }
    }
    return preferredDir;
}

void SyncAutostartIfRegistered(const std::wstring& newExePath) {
    if (newExePath.empty()) return;
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            &hKey) != ERROR_SUCCESS || !hKey) {
        return;
    }
    DWORD type = 0;
    DWORD cb = 0;
    if (RegQueryValueExW(hKey, L"DeskGridDockNative", nullptr, &type, nullptr, &cb) == ERROR_SUCCESS) {
        const std::wstring quoted = L"\"" + newExePath + L"\"";
        RegSetValueExW(
            hKey,
            L"DeskGridDockNative",
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(quoted.c_str()),
            static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(hKey);
}

} // namespace

std::wstring DesktopOrganizer::CurrentSelfExeDiskPath() const {
    const std::wstring initial = CurrentProcessExePath();
    if (initial.empty()) return {};
    std::error_code ec;
    for (const auto& e : entries_) {
        if (SamePath(e.originalPath, initial) && !e.archivedPath.empty() &&
            std::filesystem::exists(e.archivedPath, ec)) {
            return e.archivedPath;
        }
    }
    return initial;
}

int DesktopOrganizer::OrganizeDesktopAll(const std::string& configuredStorageDir, bool allowElevation) {
    const auto storageDir = ResolveStorageDir(configuredStorageDir);
    if (storageDir.empty()) return 0;

    std::vector<std::filesystem::path> roots;
    const auto userDesk = UserDesktopDir();
    if (!userDesk.empty()) roots.push_back(userDesk);
    const auto pubDesk = PublicDesktopDir();
    if (!pubDesk.empty() && !SamePath(pubDesk.wstring(), userDesk.wstring())) {
        roots.push_back(pubDesk);
    }
    if (roots.empty()) return 0;

    const std::wstring selfExe = CurrentProcessExePath();
    const auto desktopPositions = SnapshotDesktopIconPositions();
    if (!systemIconsHidden_ && systemIconPositions_.empty()) {
        systemIconPositions_ = SnapshotSystemVirtualIconPositions();
    }
    DesktopRedrawGuard redrawGuard(FindDesktopSysListView());
    std::error_code ec;
    int moved = 0;

    struct PendingItem {
        std::wstring from;
        std::wstring to;
        OrganizedEntry entry;
    };
    std::vector<PendingItem> pendingElevated;

    for (const auto& root : roots) {
        if (!std::filesystem::exists(root, ec)) continue;
        for (const auto& dirEntry : std::filesystem::directory_iterator(root, ec)) {
            const auto p = dirEntry.path();
            const std::wstring name = p.filename().wstring();
            if (NormalizeLower(name) == L"desktop.ini" || NormalizeLower(name) == L"thumbs.db") continue;
            if (SamePath(p.wstring(), storageDir.wstring())) continue;
            const bool isSelfExe = (!selfExe.empty() && SamePath(p.wstring(), selfExe));

            const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) continue;
            if ((attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) continue;

            const OrganizeCategory cat = ClassifyPath(p.wstring());
            const auto targetDir = isSelfExe
                ? ResolveSameVolumeSelfArchiveDir(selfExe, storageDir)
                : ((cat == OrganizeCategory::App) ? storageDir : ResolveFilesStorageDir(configuredStorageDir));
            const std::wstring dstPath = MakeUniqueDestination(targetDir, name);

            OrganizedEntry e;
            e.id = GenerateEntryId(dstPath);
            e.displayName = (cat == OrganizeCategory::Folder && LowerExtOf(name) != L".lnk") ? name : p.stem().wstring();
            e.originalPath = p.wstring();
            e.archivedPath = dstPath;
            e.category = cat;
            e.pinnedToDock = false;

            auto pit = desktopPositions.find(NormalizeLower(p.wstring()));
            if (pit == desktopPositions.end()) pit = desktopPositions.find(NormalizeLower(name));
            if (pit == desktopPositions.end()) pit = desktopPositions.find(LowerStemOf(name));
            if (pit != desktopPositions.end()) {
                e.hasDesktopPos = true;
                e.desktopX = pit->second.x;
                e.desktopY = pit->second.y;
            }

            const bool movedOk = isSelfExe
                ? (MoveFileExW(p.wstring().c_str(), dstPath.c_str(), 0) != FALSE || MoveFileCrossVolumeSafe(p, dstPath))
                : MoveFileCrossVolumeSafe(p, dstPath);
            if (movedOk) {
                ApplySession(e);
                entries_.push_back(std::move(e));
                ++moved;
                if (isSelfExe) {
                    SyncAutostartIfRegistered(dstPath);
                }
            } else if (!isSelfExe) {
                pendingElevated.push_back({p.wstring(), dstPath, std::move(e)});
            }
        }
    }

    if (allowElevation && !pendingElevated.empty()) {
        std::vector<std::pair<std::wstring, std::wstring>> batch;
        batch.reserve(pendingElevated.size());
        for (const auto& item : pendingElevated) {
            batch.emplace_back(item.from, item.to);
        }
        RunElevatedMoveBatch(batch);
        for (auto& item : pendingElevated) {
            if (std::filesystem::exists(item.to, ec)) {
                ApplySession(item.entry);
                entries_.push_back(std::move(item.entry));
                ++moved;
            }
        }
    }

    if (moved > 0) {
        SaveManifest();
        NotifyAllDesktopsUpdated();
    }
    redrawGuard.Release();
    const bool hidSys = HideSystemDesktopIcons();
    return (moved > 0) ? moved : (hidSys ? 1 : 0);
}

bool DesktopOrganizer::ArchiveSinglePath(
    const std::wstring& srcPath,
    const std::string& configuredStorageDir,
    bool pinToDock,
    OrganizedEntry& outEntry) {
    std::error_code ec;
    if (srcPath.empty() || !std::filesystem::exists(srcPath, ec)) return false;

    const auto storageDir = ResolveStorageDir(configuredStorageDir);
    if (storageDir.empty()) return false;

    const std::filesystem::path p(srcPath);
    const std::wstring name = p.filename().wstring();
    if (NormalizeLower(name) == L"desktop.ini") return false;
    if (SamePath(p.wstring(), storageDir.wstring())) return false;
    const std::wstring selfExe = CurrentProcessExePath();
    const bool isSelfExe = (!selfExe.empty() && SamePath(p.wstring(), selfExe));

    if (const auto* existing = FindByArchivedPath(srcPath)) {
        outEntry = *existing;
        if (pinToDock && !existing->pinnedToDock) {
            SetPinnedStateForPath(srcPath, true);
            outEntry.pinnedToDock = true;
        }
        return true;
    }

    bool hasPos = false;
    int dx = 0, dy = 0;
    const bool fromDesktop = IsPathOnDesktop(srcPath);
    if (fromDesktop) {
        const auto pos = SnapshotDesktopIconPositions();
        auto pit = pos.find(NormalizeLower(srcPath));
        if (pit == pos.end()) pit = pos.find(NormalizeLower(name));
        if (pit == pos.end()) pit = pos.find(LowerStemOf(name));
        if (pit != pos.end()) {
            hasPos = true;
            dx = pit->second.x;
            dy = pit->second.y;
        }
    }

    const OrganizeCategory cat = ClassifyPath(srcPath);
    const auto targetDir = isSelfExe
        ? ResolveSameVolumeSelfArchiveDir(selfExe, storageDir)
        : ((cat == OrganizeCategory::App) ? storageDir : ResolveFilesStorageDir(configuredStorageDir));
    const std::wstring dstPath = MakeUniqueDestination(targetDir, name);

    bool moved = isSelfExe
        ? (MoveFileExW(p.wstring().c_str(), dstPath.c_str(), 0) != FALSE || MoveFileCrossVolumeSafe(p, dstPath))
        : MoveFileCrossVolumeSafe(p, dstPath);
    if (!moved && !isSelfExe) {
        RunElevatedMoveBatch({{srcPath, dstPath}});
        moved = std::filesystem::exists(dstPath, ec);
    }
    if (!moved) return false;
    if (isSelfExe) {
        SyncAutostartIfRegistered(dstPath);
    }

    OrganizedEntry e;
    e.id = GenerateEntryId(dstPath);
    e.displayName = (cat == OrganizeCategory::Folder && LowerExtOf(name) != L".lnk") ? name : p.stem().wstring();
    e.originalPath = srcPath;
    e.archivedPath = dstPath;
    e.category = cat;
    e.hasDesktopPos = hasPos;
    e.desktopX = dx;
    e.desktopY = dy;
    e.pinnedToDock = pinToDock;
    ApplySession(e);
    if (pinToDock) e.pinnedToDock = true;

    entries_.push_back(e);
    outEntry = std::move(e);
    SaveManifest();
    if (fromDesktop) {
        NotifyAllDesktopsUpdated();
    }
    return true;
}

bool DesktopOrganizer::RestoreEntryById(
    const std::string& id,
    const std::optional<POINT>& dropScreenPt,
    std::wstring* outRestoredPath) {
    auto it = std::find_if(entries_.begin(), entries_.end(), [&](const OrganizedEntry& e) {
        return e.id == id;
    });
    if (it == entries_.end()) return false;

    const OrganizedEntry copy = *it;
    RestoreLifecycleScope restoreScope(onBeforeRestore_, onAfterRestore_);
    RecordSession(copy);
    std::filesystem::path dstParent = std::filesystem::path(copy.originalPath).parent_path();
    if (dstParent.empty()) dstParent = UserDesktopDir();
    const std::wstring fileName = std::filesystem::path(copy.originalPath).filename().wstring();
    std::wstring dstPath = MakeUniqueDestination(dstParent, fileName);

    const std::wstring selfExe = CurrentProcessExePath();
    const bool isSelfExe = (!selfExe.empty() && SamePath(copy.originalPath, selfExe));

    HWND lv = FindDesktopSysListView();
    std::optional<POINT> targetScreenPt;
    if (dropScreenPt.has_value()) {
        targetScreenPt = *dropScreenPt;
    } else if (copy.hasDesktopPos) {
        targetScreenPt = DesktopIconClientToScreen(lv, POINT{copy.desktopX, copy.desktopY});
    }
    if (targetScreenPt.has_value()) {
        const std::wstring dropDst = MakeUniqueDestination(UserDesktopDir(), fileName);
        std::wstring landedPath;
        if (DropFileOntoDesktopAt(copy.archivedPath, dropDst, *targetScreenPt, landedPath)) {
            if (isSelfExe) {
                SyncAutostartIfRegistered(landedPath);
            }
            entries_.erase(it);
            SaveManifest();
            restoreScope.count = 1;
            if (outRestoredPath) *outRestoredPath = landedPath;
            return true;
        }
    }

    DesktopRedrawGuard redrawGuard(lv);

    std::error_code ec;
    bool moved = MoveFileCrossVolumeSafe(copy.archivedPath, dstPath);
    if (!moved) {
        const auto pubDesk = PublicDesktopDir();
        const auto userDesk = UserDesktopDir();
        if (!pubDesk.empty() && !userDesk.empty() && SamePath(dstParent.wstring(), pubDesk.wstring())) {
            const std::wstring userDst = MakeUniqueDestination(userDesk, fileName);
            if (MoveFileCrossVolumeSafe(copy.archivedPath, userDst)) {
                dstPath = userDst;
                moved = true;
            }
        }
    }
    if (!moved && !isSelfExe) {
        RunElevatedMoveBatch({{copy.archivedPath, dstPath}});
        moved = std::filesystem::exists(dstPath, ec);
    }
    if (!moved) return false;
    if (isSelfExe) {
        SyncAutostartIfRegistered(dstPath);
    }

    entries_.erase(it);
    SaveManifest();
    NotifyAllDesktopsUpdated();

    if (dropScreenPt.has_value()) {
        const POINT clientPt = ScreenToDesktopIconClient(lv, *dropScreenPt);
        PlaceDesktopIconAtClientPoint(dstPath, clientPt);
    } else if (copy.hasDesktopPos) {
        PlaceDesktopIconAtClientPoint(dstPath, POINT{copy.desktopX, copy.desktopY});
    }
    redrawGuard.Release();
    restoreScope.count = 1;

    if (outRestoredPath) *outRestoredPath = dstPath;
    return true;
}

std::wstring DesktopOrganizer::PrepareFileForOleDragOut(
    const std::wstring& itemPath,
    const std::wstring& displayName,
    bool& outIsTempFile) const {
    outIsTempFile = false;
    std::error_code ec;
    if (itemPath.empty()) return {};

    if (FindByArchivedPath(itemPath) && std::filesystem::exists(itemPath, ec)) {
        return itemPath;
    }

    const std::wstring ext = LowerExtOf(itemPath);
    if ((ext == L".lnk" || ext == L".url") && std::filesystem::exists(itemPath, ec) &&
        !IsPathOnDesktop(itemPath) &&
        NormalizeLower(itemPath).find(L"deskgrid") != std::wstring::npos) {
        return itemPath;
    }

    const auto desktop = UserDesktopDir();
    if (desktop.empty()) return {};
    std::wstring safeName = displayName.empty() ? std::filesystem::path(itemPath).stem().wstring() : displayName;
    for (wchar_t& ch : safeName) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            ch = L' ';
        }
    }
    const std::wstring dstLnk = MakeUniqueDestination(desktop, safeName + L".lnk");
    const std::wstring uniqueLnkName = std::filesystem::path(dstLnk).filename().wstring();
    const std::filesystem::path stageDir = std::filesystem::temp_directory_path() / L"DeskGridDrop";
    std::filesystem::create_directories(stageDir, ec);
    const std::wstring stagedLnk = (stageDir / uniqueLnkName).wstring();
    if (!CreateDesktopShortcut(itemPath, stagedLnk)) {
        return {};
    }
    outIsTempFile = true;
    return stagedLnk;
}

bool DesktopOrganizer::RunOleDragToShell(
    HWND ownerHwnd,
    const std::wstring& filePath,
    DWORD allowedEffects,
    DWORD preferredEffect,
    DWORD* outEffect) {
    if (outEffect) *outEffect = DROPEFFECT_NONE;
    ComPtr<IDataObject> dataObj;
    if (!CreateDataObjectForFile(filePath, dataObj)) {
        return false;
    }
    if (preferredEffect != 0) {
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        if (hMem) {
            if (auto* pEffect = static_cast<DWORD*>(GlobalLock(hMem))) {
                *pEffect = preferredEffect;
                GlobalUnlock(hMem);
                FORMATETC fe{};
                fe.cfFormat = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
                fe.ptd = nullptr;
                fe.dwAspect = DVASPECT_CONTENT;
                fe.lindex = -1;
                fe.tymed = TYMED_HGLOBAL;
                STGMEDIUM stgm{};
                stgm.tymed = TYMED_HGLOBAL;
                stgm.hGlobal = hMem;
                stgm.pUnkForRelease = nullptr;
                if (FAILED(dataObj->SetData(&fe, &stgm, TRUE))) {
                    GlobalFree(hMem);
                }
            } else {
                GlobalFree(hMem);
            }
        }
    }
    DWORD effect = DROPEFFECT_NONE;
    const HRESULT hr = SHDoDragDrop(ownerHwnd, dataObj.Get(), nullptr, allowedEffects, &effect);
    if (outEffect) *outEffect = effect;
    return hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE;
}

bool DesktopOrganizer::RunOleDragMoveToShell(
    HWND ownerHwnd,
    const std::wstring& filePath,
    DWORD* outEffect) {
    return RunOleDragToShell(ownerHwnd, filePath, DROPEFFECT_MOVE, DROPEFFECT_MOVE, outEffect);
}

bool DesktopOrganizer::RemoveEntryById(const std::string& id) {
    const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const OrganizedEntry& e) {
        return e.id == id;
    });
    if (it == entries_.end()) return false;
    entries_.erase(it);
    SaveManifest();
    return true;
}

bool DesktopOrganizer::RemoveEntryByArchivedPath(const std::wstring& archivedPath) {
    bool removed = false;
    auto it = std::remove_if(entries_.begin(), entries_.end(), [&](const OrganizedEntry& e) {
        return SamePath(e.archivedPath, archivedPath);
    });
    if (it != entries_.end()) {
        entries_.erase(it, entries_.end());
        SaveManifest();
        removed = true;
    }
    return removed;
}

bool DesktopOrganizer::RenameEntryById(const std::string& id, const std::wstring& newFileName) {
    auto it = std::find_if(entries_.begin(), entries_.end(), [&](const OrganizedEntry& e) {
        return e.id == id;
    });
    if (it == entries_.end() || newFileName.empty()) return false;
    std::error_code ec;
    const std::filesystem::path oldPath(it->archivedPath);
    if (!std::filesystem::exists(oldPath, ec)) return false;

    const bool isRealDir = std::filesystem::is_directory(oldPath, ec);
    const std::wstring oldExt = oldPath.extension().wstring();
    const std::wstring oldExtLower = LowerExtOf(oldPath.wstring());
    std::wstring finalName = newFileName;
    if (!isRealDir && !oldExt.empty()) {
        if (oldExtLower == L".lnk" || oldExtLower == L".url") {
            if (LowerExtOf(finalName) != oldExtLower) {
                finalName += oldExt;
            }
        } else if (std::filesystem::path(finalName).extension().empty()) {
            finalName += oldExt;
        }
    }
    const std::filesystem::path newPath = oldPath.parent_path() / finalName;
    if (SamePath(oldPath.wstring(), newPath.wstring())) return true;
    if (std::filesystem::exists(newPath, ec)) return false;
    if (!MoveFileW(oldPath.c_str(), newPath.c_str())) return false;

    it->archivedPath = newPath.wstring();
    it->displayName = isRealDir ? finalName : newPath.stem().wstring();
    SaveManifest();
    return true;
}

bool DesktopOrganizer::RegisterExistingArchivedPath(const std::wstring& archivedPath) {
    std::error_code ec;
    if (archivedPath.empty() || !std::filesystem::exists(archivedPath, ec)) return false;
    if (FindByArchivedPath(archivedPath)) return true;

    const std::filesystem::path p(archivedPath);
    const std::wstring name = p.filename().wstring();
    const OrganizeCategory cat = ClassifyPath(archivedPath);
    OrganizedEntry e;
    e.id = GenerateEntryId(archivedPath);
    e.displayName = (cat == OrganizeCategory::Folder && LowerExtOf(name) != L".lnk") ? name : p.stem().wstring();
    e.originalPath = (UserDesktopDir() / name).wstring();
    e.archivedPath = archivedPath;
    e.category = cat;
    e.pinnedToDock = false;
    entries_.push_back(std::move(e));
    SaveManifest();
    return true;
}

bool DesktopOrganizer::RestoreDockItemToDesktop(
    const std::wstring& itemPath,
    const std::wstring& displayName,
    POINT dropScreenPt,
    std::wstring* outRestoredPath) {
    if (const auto* entry = FindByArchivedPath(itemPath)) {
        return RestoreEntryById(entry->id, dropScreenPt, outRestoredPath);
    }

    const auto desktop = UserDesktopDir();
    if (desktop.empty()) return false;

    const std::wstring ext = LowerExtOf(itemPath);
    std::error_code ec;
    if ((ext == L".lnk" || ext == L".url") && std::filesystem::exists(itemPath, ec) &&
        !IsPathOnDesktop(itemPath) &&
        NormalizeLower(itemPath).find(L"deskgrid") != std::wstring::npos) {
        const std::wstring fname = std::filesystem::path(itemPath).filename().wstring();
        const std::wstring dst = MakeUniqueDestination(desktop, fname);
        HWND lv = FindDesktopSysListView();
        DesktopRedrawGuard redrawGuard(lv);
        if (MoveFileCrossVolumeSafe(itemPath, dst)) {
            NotifyAllDesktopsUpdated();
            PlaceDesktopIconAtClientPoint(std::filesystem::path(dst).filename().wstring(),
                                          ScreenToDesktopIconClient(lv, dropScreenPt));
            redrawGuard.Release();
            if (outRestoredPath) *outRestoredPath = dst;
            return true;
        }
    }

    std::wstring safeName = displayName.empty() ? std::filesystem::path(itemPath).stem().wstring() : displayName;
    for (wchar_t& ch : safeName) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            ch = L' ';
        }
    }
    const std::wstring dstLnk = MakeUniqueDestination(desktop, safeName + L".lnk");
    HWND lv = FindDesktopSysListView();
    DesktopRedrawGuard redrawGuard(lv);
    if (CreateDesktopShortcut(itemPath, dstLnk)) {
        NotifyAllDesktopsUpdated();
        PlaceDesktopIconAtClientPoint(std::filesystem::path(dstLnk).filename().wstring(),
                                      ScreenToDesktopIconClient(lv, dropScreenPt));
        redrawGuard.Release();
        if (outRestoredPath) *outRestoredPath = dstLnk;
        return true;
    }
    return false;
}

bool DesktopOrganizer::HideSystemDesktopIcons() {
    HKEY hKey = nullptr;
    DWORD disp = 0;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kHideDesktopIconsSubkey,
            0, nullptr, 0,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr, &hKey, &disp) != ERROR_SUCCESS || !hKey) {
        return false;
    }

    if (!systemIconsHidden_ && systemIconPositions_.empty()) {
        systemIconPositions_ = SnapshotSystemVirtualIconPositions();
    }
    if (!systemIconsHidden_ && systemIconBackups_.empty()) {
        for (const wchar_t* clsid : kSystemDesktopIconClsids) {
            DWORD type = 0;
            DWORD val = 0;
            DWORD cb = sizeof(val);
            const LONG qrc = RegQueryValueExW(
                hKey, clsid, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb);
            HiddenSystemIconBackup b;
            b.clsid = AppLauncher::WideToUtf8(clsid);
            b.existed = (qrc == ERROR_SUCCESS && type == REG_DWORD);
            b.originalValue = b.existed ? static_cast<uint32_t>(val) : 0u;
            systemIconBackups_.push_back(std::move(b));
        }
    }

    const DWORD hideVal = 1;
    for (const wchar_t* clsid : kSystemDesktopIconClsids) {
        RegSetValueExW(
            hKey, clsid, 0, REG_DWORD,
            reinterpret_cast<const BYTE*>(&hideVal), sizeof(hideVal));
    }
    RegCloseKey(hKey);

    systemIconsHidden_ = true;
    SaveManifest();
    RefreshDesktopViewF5();
    return true;
}

bool DesktopOrganizer::RestoreSystemDesktopIcons(bool applyPositionsNow) {
    if (!systemIconsHidden_ && systemIconBackups_.empty() && systemIconPositions_.empty()) {
        return false;
    }
    const auto savedSysPos = systemIconPositions_;
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kHideDesktopIconsSubkey, 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS && hKey) {
        for (const auto& b : systemIconBackups_) {
            const std::wstring clsidW = AppLauncher::Utf8ToWide(b.clsid);
            if (clsidW.empty()) continue;
            if (b.existed) {
                const DWORD origVal = static_cast<DWORD>(b.originalValue);
                RegSetValueExW(
                    hKey, clsidW.c_str(), 0, REG_DWORD,
                    reinterpret_cast<const BYTE*>(&origVal), sizeof(origVal));
            } else {
                RegDeleteValueW(hKey, clsidW.c_str());
            }
        }
        RegCloseKey(hKey);
    }

    systemIconBackups_.clear();
    systemIconPositions_.clear();
    systemIconsHidden_ = false;
    SaveManifest();
    RefreshDesktopViewF5();

    if (applyPositionsNow && !savedSysPos.empty()) {
        std::vector<std::pair<std::wstring, POINT>> sysTargets;
        sysTargets.reserve(savedSysPos.size());
        for (const auto& p : savedSysPos) {
            sysTargets.emplace_back(p.parsingName, POINT{p.x, p.y});
        }
        size_t lastFound = 0;
        int stableTicks = 0;
        for (int attempt = 0; attempt < 35; ++attempt) {
            const auto snap = SnapshotDesktopIconPositions();
            size_t found = 0;
            for (const auto& [fullP, pt] : sysTargets) {
                (void)pt;
                const std::wstring fname = std::filesystem::path(fullP).filename().wstring();
                if (snap.find(LowerNameKey(fullP)) != snap.end() ||
                    (!fname.empty() && snap.find(LowerNameKey(fname)) != snap.end())) {
                    ++found;
                }
            }
            if (found >= sysTargets.size()) break;
            if (found > 0 && found == lastFound) {
                if (++stableTicks >= 6) break;
            } else {
                lastFound = found;
                stableTicks = 0;
            }
            Sleep(35);
        }
        RestoreDesktopIconPositions(sysTargets, /*alreadyClientCoords=*/true);
    }
    return true;
}

int DesktopOrganizer::RestoreAllToDesktop(bool allowElevation) {
    if (entries_.empty() && !systemIconsHidden_) return 0;
    RestoreLifecycleScope restoreScope(onBeforeRestore_, onAfterRestore_);
    HWND lv = FindDesktopSysListView();
    const auto userDesk = UserDesktopDir();
    const auto pubDesk = PublicDesktopDir();
    const std::wstring selfExe = CurrentProcessExePath();

    std::vector<std::pair<std::wstring, POINT>> posTargets;
    std::vector<std::wstring> restoredPaths;
    std::vector<OrganizedEntry> remaining;
    struct PendingRestore {
        std::wstring from;
        std::wstring to;
        OrganizedEntry entry;
    };
    std::vector<PendingRestore> pendingFallback;
    std::vector<PendingRestore> pendingElevated;
    int restored = 0;

    if (entries_.empty()) {
        const bool restoredSys = RestoreSystemDesktopIcons();
        restoreScope.count = restoredSys ? 1 : 0;
        return restoreScope.count;
    }

    for (const auto& e : entries_) {
        RecordSession(e);
        std::filesystem::path dstParent = std::filesystem::path(e.originalPath).parent_path();
        if (dstParent.empty()) dstParent = userDesk;
        const std::wstring fileName = std::filesystem::path(e.originalPath).filename().wstring();
        const std::wstring dstPath = MakeUniqueDestination(dstParent, fileName);
        pendingFallback.push_back({e.archivedPath, dstPath, e});
    }

    if (!pendingFallback.empty() || !pendingElevated.empty()) {
        DesktopRedrawGuard redrawGuard(lv);
        for (auto& item : pendingFallback) {
            const bool isSelfExe = (!selfExe.empty() && SamePath(item.entry.originalPath, selfExe));
            if (MoveFileCrossVolumeSafe(item.from, item.to)) {
                ++restored;
                restoredPaths.push_back(item.to);
                if (item.entry.hasDesktopPos) {
                    posTargets.emplace_back(item.to, POINT{item.entry.desktopX, item.entry.desktopY});
                }
                if (isSelfExe) {
                    SyncAutostartIfRegistered(item.to);
                }
            } else {
                // Fallback from Public Desktop to User Desktop without UAC prompt.
                const std::filesystem::path toParent = std::filesystem::path(item.to).parent_path();
                const std::wstring fileName = std::filesystem::path(item.to).filename().wstring();
                bool fallbackMoved = false;
                if (!userDesk.empty() && !pubDesk.empty() && SamePath(toParent.wstring(), pubDesk.wstring())) {
                    const std::wstring userDst = MakeUniqueDestination(userDesk, fileName);
                    if (MoveFileCrossVolumeSafe(item.from, userDst)) {
                        item.to = userDst;
                        fallbackMoved = true;
                        ++restored;
                        restoredPaths.push_back(item.to);
                        if (item.entry.hasDesktopPos) {
                            posTargets.emplace_back(item.to, POINT{item.entry.desktopX, item.entry.desktopY});
                        }
                        if (isSelfExe) {
                            SyncAutostartIfRegistered(item.to);
                        }
                    }
                }
                if (!fallbackMoved) {
                    if (allowElevation && !isSelfExe) {
                        pendingElevated.push_back(std::move(item));
                    } else {
                        remaining.push_back(std::move(item.entry));
                    }
                }
            }
        }

        if (allowElevation && !pendingElevated.empty()) {
            std::vector<std::pair<std::wstring, std::wstring>> batch;
            batch.reserve(pendingElevated.size());
            for (const auto& item : pendingElevated) {
                batch.emplace_back(item.from, item.to);
            }
            RunElevatedMoveBatch(batch);
            std::error_code ec;
            for (auto& item : pendingElevated) {
                if (std::filesystem::exists(item.to, ec)) {
                    ++restored;
                    restoredPaths.push_back(item.to);
                    if (item.entry.hasDesktopPos) {
                        posTargets.emplace_back(item.to, POINT{item.entry.desktopX, item.entry.desktopY});
                    }
                } else {
                    remaining.push_back(std::move(item.entry));
                }
            }
        }

        entries_ = std::move(remaining);
        SaveManifest();

        // Unhide system virtual icons BEFORE polling so files & system icons restore positions atomically.
        bool restoredSysInline = false;
        if (systemIconsHidden_ || !systemIconPositions_.empty()) {
            for (const auto& sp : systemIconPositions_) {
                posTargets.emplace_back(sp.parsingName, POINT{sp.x, sp.y});
            }
            restoredSysInline = RestoreSystemDesktopIcons(/*applyPositionsNow=*/false);
        }
        NotifyAllDesktopsUpdated();

        if (!posTargets.empty()) {
            // Poll briefly while redraw is frozen until restored items appear in IFolderView.
            size_t lastFound = 0;
            int stableTicks = 0;
            for (int attempt = 0; attempt < 35; ++attempt) {
                const auto snap = SnapshotDesktopIconPositions();
                size_t found = 0;
                for (const auto& [fullP, pt] : posTargets) {
                    (void)pt;
                    const std::wstring fname = std::filesystem::path(fullP).filename().wstring();
                    if (snap.find(LowerNameKey(fullP)) != snap.end() ||
                        (!fname.empty() && snap.find(LowerNameKey(fname)) != snap.end()) ||
                        (!fname.empty() && snap.find(LowerStemOf(fname)) != snap.end())) {
                        ++found;
                    }
                }
                if (found >= posTargets.size()) break;
                if (found > 0 && found == lastFound) {
                    if (++stableTicks >= 6) break;
                } else {
                    lastFound = found;
                    stableTicks = 0;
                }
                Sleep(35);
            }
            RestoreDesktopIconPositions(posTargets, /*alreadyClientCoords=*/true);
        }
        redrawGuard.Release();

        // Notify Explorer after redraw resumes so shortcut icons reload instead of staying blank.
        for (const auto& p : restoredPaths) {
            SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, p.c_str(), nullptr);
        }
        if (!userDesk.empty()) {
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, userDesk.wstring().c_str(), nullptr);
        }
        const int totalRestored = (restored > 0) ? restored : (restoredSysInline ? 1 : 0);
        restoreScope.count = totalRestored;
        return totalRestored;
    } else {
        entries_.clear();
        SaveManifest();
    }
    const bool restoredSys = RestoreSystemDesktopIcons(/*applyPositionsNow=*/true);
    const int totalRestored = (restored > 0) ? restored : (restoredSys ? 1 : 0);
    restoreScope.count = totalRestored;
    return totalRestored;
}

void DesktopOrganizer::SetPinnedStateForPath(const std::wstring& path, bool pinned) {
    bool changed = false;
    for (auto& e : entries_) {
        if (SamePath(e.archivedPath, path)) {
            if (e.pinnedToDock != pinned) {
                e.pinnedToDock = pinned;
                changed = true;
            }
        }
    }
    if (changed) SaveManifest();
}

void DesktopOrganizer::SyncPinnedStates(const std::vector<std::wstring>& dockPaths) {
    bool changed = false;
    for (auto& e : entries_) {
        bool pinned = false;
        for (const auto& p : dockPaths) {
            if (p.empty()) continue;
            if (SamePath(e.archivedPath, p) ||
                (!e.originalPath.empty() && SamePath(e.originalPath, p))) {
                pinned = true;
                break;
            }
        }
        if (e.pinnedToDock != pinned) {
            e.pinnedToDock = pinned;
            changed = true;
        }
    }
    if (changed) SaveManifest();
}

} // namespace dg
