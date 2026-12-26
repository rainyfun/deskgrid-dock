#include "sys/desktop_organizer.h"

#include <CommCtrl.h>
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

HWND FindDesktopSysListView() {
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
                    MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)) {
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
        const std::string text = arr.dump();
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
    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return map;

    DWORD pid = 0;
    GetWindowThreadProcessId(lv, &pid);
    if (!pid) return map;

    const int count = static_cast<int>(SendMessageW(lv, LVM_GETITEMCOUNT, 0, 0));
    if (count <= 0 || count > 512) return map;

    HANDLE hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
    if (!hProc) return map;

    constexpr size_t kTextChars = 260;
    constexpr size_t kAllocSize = sizeof(LVITEMW) + kTextChars * sizeof(wchar_t) + sizeof(POINT);
    uint8_t* remoteBase = static_cast<uint8_t*>(
        VirtualAllocEx(hProc, nullptr, kAllocSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!remoteBase) {
        CloseHandle(hProc);
        return map;
    }

    auto* remoteItem = reinterpret_cast<LVITEMW*>(remoteBase);
    auto* remoteText = reinterpret_cast<wchar_t*>(remoteBase + sizeof(LVITEMW));
    auto* remotePt = reinterpret_cast<POINT*>(remoteBase + sizeof(LVITEMW) + kTextChars * sizeof(wchar_t));

    for (int i = 0; i < count; ++i) {
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = i;
        lvi.pszText = remoteText;
        lvi.cchTextMax = static_cast<int>(kTextChars - 1);
        SIZE_T bw = 0;
        if (!WriteProcessMemory(hProc, remoteItem, &lvi, sizeof(lvi), &bw)) continue;
        SendMessageW(lv, LVM_GETITEMTEXTW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remoteItem));

        wchar_t textBuf[kTextChars]{};
        SIZE_T br = 0;
        if (!ReadProcessMemory(hProc, remoteText, textBuf, sizeof(textBuf) - sizeof(wchar_t), &br)) continue;

        SendMessageW(lv, LVM_GETITEMPOSITION, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remotePt));
        POINT clientPt{};
        if (!ReadProcessMemory(hProc, remotePt, &clientPt, sizeof(clientPt), &br) || br != sizeof(clientPt)) continue;

        // Store RAW SysListView32 client coordinates for bit-exact restore (zero DPI/origin drift).
        std::wstring fullLower = NormalizeLower(textBuf);
        if (!fullLower.empty()) {
            map[fullLower] = clientPt;
            const std::wstring stemLower = LowerStemOf(textBuf);
            if (!stemLower.empty() && map.find(stemLower) == map.end()) {
                map[stemLower] = clientPt;
            }
        }
    }

    VirtualFreeEx(hProc, remoteBase, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return map;
}

void DesktopOrganizer::RestoreDesktopIconPositions(
    const std::vector<std::pair<std::wstring, POINT>>& targets,
    bool alreadyClientCoords) {
    if (targets.empty()) return;
    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return;

    DWORD pid = 0;
    GetWindowThreadProcessId(lv, &pid);
    if (!pid) return;

    const int count = static_cast<int>(SendMessageW(lv, LVM_GETITEMCOUNT, 0, 0));
    if (count <= 0 || count > 512) return;

    HANDLE hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
    if (!hProc) return;

    constexpr size_t kTextChars = 260;
    constexpr size_t kAllocSize = sizeof(LVITEMW) + kTextChars * sizeof(wchar_t) + sizeof(POINT);
    uint8_t* remoteBase = static_cast<uint8_t*>(
        VirtualAllocEx(hProc, nullptr, kAllocSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!remoteBase) {
        CloseHandle(hProc);
        return;
    }

    auto* remoteItem = reinterpret_cast<LVITEMW*>(remoteBase);
    auto* remoteText = reinterpret_cast<wchar_t*>(remoteBase + sizeof(LVITEMW));
    auto* remotePt = reinterpret_cast<POINT*>(remoteBase + sizeof(LVITEMW) + kTextChars * sizeof(wchar_t));

    std::unordered_map<std::wstring, POINT> wanted;
    for (const auto& [name, pt] : targets) {
        const POINT clientPt = alreadyClientCoords ? pt : ScreenToDesktopIconClient(lv, pt);
        const std::wstring full = NormalizeLower(name);
        if (!full.empty()) wanted[full] = clientPt;
        const std::wstring stem = LowerStemOf(name);
        if (!stem.empty()) wanted[stem] = clientPt;
    }

    for (int i = 0; i < count; ++i) {
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = i;
        lvi.pszText = remoteText;
        lvi.cchTextMax = static_cast<int>(kTextChars - 1);
        SIZE_T bw = 0;
        if (!WriteProcessMemory(hProc, remoteItem, &lvi, sizeof(lvi), &bw)) continue;
        SendMessageW(lv, LVM_GETITEMTEXTW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remoteItem));

        wchar_t textBuf[kTextChars]{};
        SIZE_T br = 0;
        if (!ReadProcessMemory(hProc, remoteText, textBuf, sizeof(textBuf) - sizeof(wchar_t), &br)) continue;

        auto it = wanted.find(NormalizeLower(textBuf));
        if (it == wanted.end()) {
            it = wanted.find(LowerStemOf(textBuf));
        }
        if (it == wanted.end()) continue;

        POINT clientPt = it->second;
        if (WriteProcessMemory(hProc, remotePt, &clientPt, sizeof(clientPt), &bw)) {
            SendMessageW(lv, LVM_SETITEMPOSITION32, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remotePt));
        }
    }

    VirtualFreeEx(hProc, remoteBase, 0, MEM_RELEASE);
    CloseHandle(hProc);
}

void DesktopOrganizer::PlaceDesktopIconAtClientPoint(const std::wstring& fileName, POINT clientPt) {
    HWND lv = FindDesktopSysListView();
    const std::wstring targetFull = NormalizeLower(fileName);
    const std::wstring targetStem = LowerStemOf(fileName);
    // Poll while ListView redraw is frozen (by caller's guard) until Explorer indexes the item.
    for (int attempt = 0; attempt < 24; ++attempt) {
        const auto pos = SnapshotDesktopIconPositions();
        if (pos.find(targetFull) != pos.end() || pos.find(targetStem) != pos.end()) {
            RestoreDesktopIconPositions({{fileName, clientPt}}, /*alreadyClientCoords=*/true);
            return;
        }
        Sleep(25);
    }
    if (lv) {
        RestoreDesktopIconPositions({{fileName, clientPt}}, /*alreadyClientCoords=*/true);
    }
}

void DesktopOrganizer::PlaceDesktopIconAtScreenPoint(const std::wstring& fileName, POINT screenPt) {
    HWND lv = FindDesktopSysListView();
    const POINT clientPt = ScreenToDesktopIconClient(lv, screenPt);
    NotifyAllDesktopsUpdated();
    PlaceDesktopIconAtClientPoint(fileName, clientPt);
}

void DesktopOrganizer::LoadManifest() {
    entries_.clear();
    const auto mp = ManifestPath();
    if (mp.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(mp, ec)) return;

    std::ifstream ifs(mp, std::ios::binary);
    if (!ifs.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    try {
        const json root = json::parse(content);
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
        });
    }
    json root = {{"version", 1}, {"entries", std::move(arr)}};
    const std::string text = root.dump(2);

    const std::filesystem::path tmp = mp.wstring() + L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    return MoveFileExW(tmp.wstring().c_str(), mp.wstring().c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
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

int DesktopOrganizer::OrganizeDesktopAll(const std::string& configuredStorageDir) {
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

    const auto desktopPositions = SnapshotDesktopIconPositions();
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

            const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) continue;
            if ((attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) continue;

            const OrganizeCategory cat = ClassifyPath(p.wstring());
            const auto dstDir = storageDir / CategorySubdirName(cat);
            const std::wstring dstPath = MakeUniqueDestination(dstDir, name);

            OrganizedEntry e;
            e.id = GenerateEntryId(dstPath);
            e.displayName = (cat == OrganizeCategory::Folder && LowerExtOf(name) != L".lnk") ? name : p.stem().wstring();
            e.originalPath = p.wstring();
            e.archivedPath = dstPath;
            e.category = cat;
            e.pinnedToDock = false;

            auto pit = desktopPositions.find(NormalizeLower(name));
            if (pit == desktopPositions.end()) pit = desktopPositions.find(LowerStemOf(name));
            if (pit != desktopPositions.end()) {
                e.hasDesktopPos = true;
                e.desktopX = pit->second.x;
                e.desktopY = pit->second.y;
            }

            if (MoveFileCrossVolumeSafe(p, dstPath)) {
                entries_.push_back(std::move(e));
                ++moved;
            } else {
                pendingElevated.push_back({p.wstring(), dstPath, std::move(e)});
            }
        }
    }

    if (!pendingElevated.empty()) {
        std::vector<std::pair<std::wstring, std::wstring>> batch;
        batch.reserve(pendingElevated.size());
        for (const auto& item : pendingElevated) {
            batch.emplace_back(item.from, item.to);
        }
        RunElevatedMoveBatch(batch);
        for (auto& item : pendingElevated) {
            if (std::filesystem::exists(item.to, ec)) {
                entries_.push_back(std::move(item.entry));
                ++moved;
            }
        }
    }

    if (moved > 0) {
        SaveManifest();
        NotifyAllDesktopsUpdated();
    }
    return moved;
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
        auto pit = pos.find(NormalizeLower(name));
        if (pit == pos.end()) pit = pos.find(LowerStemOf(name));
        if (pit != pos.end()) {
            hasPos = true;
            dx = pit->second.x;
            dy = pit->second.y;
        }
    }

    const OrganizeCategory cat = ClassifyPath(srcPath);
    const auto dstDir = storageDir / CategorySubdirName(cat);
    const std::wstring dstPath = MakeUniqueDestination(dstDir, name);

    bool moved = MoveFileCrossVolumeSafe(p, dstPath);
    if (!moved) {
        RunElevatedMoveBatch({{srcPath, dstPath}});
        moved = std::filesystem::exists(dstPath, ec);
    }
    if (!moved) return false;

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
    std::filesystem::path dstParent = std::filesystem::path(copy.originalPath).parent_path();
    if (dstParent.empty()) dstParent = UserDesktopDir();
    const std::wstring fileName = std::filesystem::path(copy.originalPath).filename().wstring();
    const std::wstring dstPath = MakeUniqueDestination(dstParent, fileName);

    HWND lv = FindDesktopSysListView();
    DesktopRedrawGuard redrawGuard(lv);

    std::error_code ec;
    bool moved = MoveFileCrossVolumeSafe(copy.archivedPath, dstPath);
    if (!moved) {
        RunElevatedMoveBatch({{copy.archivedPath, dstPath}});
        moved = std::filesystem::exists(dstPath, ec);
    }
    if (!moved) return false;

    entries_.erase(it);
    SaveManifest();
    NotifyAllDesktopsUpdated();

    const std::wstring restoredName = std::filesystem::path(dstPath).filename().wstring();
    if (dropScreenPt.has_value()) {
        const POINT clientPt = ScreenToDesktopIconClient(lv, *dropScreenPt);
        PlaceDesktopIconAtClientPoint(restoredName, clientPt);
    } else if (copy.hasDesktopPos) {
        PlaceDesktopIconAtClientPoint(restoredName, POINT{copy.desktopX, copy.desktopY});
    }
    redrawGuard.Release();

    if (outRestoredPath) *outRestoredPath = dstPath;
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

    HWND lv = FindDesktopSysListView();
    DesktopRedrawGuard redrawGuard(lv);

    const std::wstring ext = LowerExtOf(itemPath);
    std::error_code ec;
    if ((ext == L".lnk" || ext == L".url") && std::filesystem::exists(itemPath, ec) &&
        !IsPathOnDesktop(itemPath) &&
        NormalizeLower(itemPath).find(L"deskgrid") != std::wstring::npos) {
        const std::wstring fname = std::filesystem::path(itemPath).filename().wstring();
        const std::wstring dst = MakeUniqueDestination(desktop, fname);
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

int DesktopOrganizer::RestoreAllToDesktop() {
    if (entries_.empty()) return 0;
    HWND lv = FindDesktopSysListView();
    DesktopRedrawGuard redrawGuard(lv);

    std::vector<std::pair<std::wstring, POINT>> posTargets;
    std::vector<OrganizedEntry> remaining;
    struct PendingRestore {
        std::wstring from;
        std::wstring to;
        OrganizedEntry entry;
    };
    std::vector<PendingRestore> pendingElevated;
    int restored = 0;

    for (const auto& e : entries_) {
        std::filesystem::path dstParent = std::filesystem::path(e.originalPath).parent_path();
        if (dstParent.empty()) dstParent = UserDesktopDir();
        const std::wstring fileName = std::filesystem::path(e.originalPath).filename().wstring();
        const std::wstring dstPath = MakeUniqueDestination(dstParent, fileName);
        if (MoveFileCrossVolumeSafe(e.archivedPath, dstPath)) {
            ++restored;
            if (e.hasDesktopPos) {
                posTargets.emplace_back(std::filesystem::path(dstPath).filename().wstring(),
                                        POINT{e.desktopX, e.desktopY});
            }
        } else {
            pendingElevated.push_back({e.archivedPath, dstPath, e});
        }
    }

    if (!pendingElevated.empty()) {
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
                if (item.entry.hasDesktopPos) {
                    posTargets.emplace_back(std::filesystem::path(item.to).filename().wstring(),
                                            POINT{item.entry.desktopX, item.entry.desktopY});
                }
            } else {
                remaining.push_back(std::move(item.entry));
            }
        }
    }

    entries_ = std::move(remaining);
    SaveManifest();
    NotifyAllDesktopsUpdated();

    if (!posTargets.empty()) {
        // Poll while redraw is frozen until ALL restored items are indexed by Explorer (up to 1200ms).
        for (int attempt = 0; attempt < 48; ++attempt) {
            const auto snap = SnapshotDesktopIconPositions();
            size_t found = 0;
            for (const auto& [name, pt] : posTargets) {
                (void)pt;
                if (snap.find(NormalizeLower(name)) != snap.end() ||
                    snap.find(LowerStemOf(name)) != snap.end()) {
                    ++found;
                }
            }
            if (found >= posTargets.size()) break;
            Sleep(25);
        }
        RestoreDesktopIconPositions(posTargets, /*alreadyClientCoords=*/true);
    }
    redrawGuard.Release();
    return restored;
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

} // namespace dg
