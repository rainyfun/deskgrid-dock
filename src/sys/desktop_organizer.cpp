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

bool MoveFileCrossVolumeSafe(const std::filesystem::path& src, const std::filesystem::path& dst) {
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
    if (ext == L".lnk" || ext == L".url" || ext == L".exe" ||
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

bool DesktopOrganizer::IsPathOnUserDesktop(const std::wstring& path) {
    const auto desktop = UserDesktopDir();
    if (desktop.empty() || path.empty()) return false;
    const std::filesystem::path p(path);
    return SamePath(p.parent_path().wstring(), desktop.wstring());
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

        POINT screenPt = clientPt;
        ClientToScreen(lv, &screenPt);

        std::wstring fullLower = NormalizeLower(textBuf);
        if (!fullLower.empty()) {
            map[fullLower] = screenPt;
            const std::wstring stemLower = LowerStemOf(textBuf);
            if (!stemLower.empty() && map.find(stemLower) == map.end()) {
                map[stemLower] = screenPt;
            }
        }
    }

    VirtualFreeEx(hProc, remoteBase, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return map;
}

void DesktopOrganizer::RestoreDesktopIconPositions(const std::vector<std::pair<std::wstring, POINT>>& targets) {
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

    // Build lookup map of desired screen points.
    std::unordered_map<std::wstring, POINT> wanted;
    for (const auto& [name, pt] : targets) {
        const std::wstring full = NormalizeLower(name);
        if (!full.empty()) wanted[full] = pt;
        const std::wstring stem = LowerStemOf(name);
        if (!stem.empty()) wanted[stem] = pt;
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
        ScreenToClient(lv, &clientPt);
        if (WriteProcessMemory(hProc, remotePt, &clientPt, sizeof(clientPt), &bw)) {
            SendMessageW(lv, LVM_SETITEMPOSITION32, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remotePt));
        }
    }

    VirtualFreeEx(hProc, remoteBase, 0, MEM_RELEASE);
    CloseHandle(hProc);
}

void DesktopOrganizer::PlaceDesktopIconAtScreenPoint(const std::wstring& fileName, POINT screenPt) {
    const auto desktop = UserDesktopDir();
    NotifyDesktopUpdated(desktop);

    // Retry briefly so Explorer indexes the newly restored/created item before positioning.
    const std::wstring targetFull = NormalizeLower(fileName);
    const std::wstring targetStem = LowerStemOf(fileName);
    for (int attempt = 0; attempt < 8; ++attempt) {
        Sleep(45);
        const auto pos = SnapshotDesktopIconPositions();
        if (pos.find(targetFull) != pos.end() || pos.find(targetStem) != pos.end()) {
            RestoreDesktopIconPositions({{fileName, screenPt}});
            return;
        }
    }
    RestoreDesktopIconPositions({{fileName, screenPt}});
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
    const auto desktop = UserDesktopDir();
    const auto storageDir = ResolveStorageDir(configuredStorageDir);
    if (desktop.empty() || storageDir.empty()) return 0;

    const auto desktopPositions = SnapshotDesktopIconPositions();
    std::error_code ec;
    int moved = 0;

    for (const auto& dirEntry : std::filesystem::directory_iterator(desktop, ec)) {
        const auto p = dirEntry.path();
        const std::wstring name = p.filename().wstring();
        if (NormalizeLower(name) == L"desktop.ini") continue;
        if (SamePath(p.wstring(), storageDir.wstring())) continue;

        const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) continue;
        if ((attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) continue;

        const OrganizeCategory cat = ClassifyPath(p.wstring());
        const auto dstDir = storageDir / CategorySubdirName(cat);
        const std::wstring dstPath = MakeUniqueDestination(dstDir, name);
        if (!MoveFileCrossVolumeSafe(p, dstPath)) continue;

        OrganizedEntry e;
        e.id = GenerateEntryId(dstPath);
        e.displayName = (cat == OrganizeCategory::Folder) ? name : p.stem().wstring();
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
        entries_.push_back(std::move(e));
        ++moved;
    }

    if (moved > 0) {
        SaveManifest();
        NotifyDesktopUpdated(desktop);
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

    // Avoid re-archiving an already archived entry.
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
    const bool fromDesktop = IsPathOnUserDesktop(srcPath);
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
    if (!MoveFileCrossVolumeSafe(p, dstPath)) return false;

    OrganizedEntry e;
    e.id = GenerateEntryId(dstPath);
    e.displayName = (cat == OrganizeCategory::Folder) ? name : p.stem().wstring();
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
        NotifyDesktopUpdated(UserDesktopDir());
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

    if (!MoveFileCrossVolumeSafe(copy.archivedPath, dstPath)) {
        return false;
    }

    entries_.erase(it);
    SaveManifest();

    const std::wstring restoredName = std::filesystem::path(dstPath).filename().wstring();
    if (dropScreenPt.has_value()) {
        PlaceDesktopIconAtScreenPoint(restoredName, *dropScreenPt);
    } else if (copy.hasDesktopPos) {
        PlaceDesktopIconAtScreenPoint(restoredName, POINT{copy.desktopX, copy.desktopY});
    } else {
        NotifyDesktopUpdated(dstParent);
    }

    if (outRestoredPath) *outRestoredPath = dstPath;
    return true;
}

bool DesktopOrganizer::RestoreDockItemToDesktop(
    const std::wstring& itemPath,
    const std::wstring& displayName,
    POINT dropScreenPt,
    std::wstring* outRestoredPath) {
    // 1. If it came from Desktop organizer manifest, move the real archived file back!
    if (const auto* entry = FindByArchivedPath(itemPath)) {
        return RestoreEntryById(entry->id, dropScreenPt, outRestoredPath);
    }

    const auto desktop = UserDesktopDir();
    if (desktop.empty()) return false;

    // 2. If it's a .lnk/.url directly on disk inside DeskGrid storage, move it to Desktop.
    const std::wstring ext = LowerExtOf(itemPath);
    std::error_code ec;
    if ((ext == L".lnk" || ext == L".url") && std::filesystem::exists(itemPath, ec) &&
        !IsPathOnUserDesktop(itemPath) &&
        NormalizeLower(itemPath).find(L"deskgrid") != std::wstring::npos) {
        const std::wstring fname = std::filesystem::path(itemPath).filename().wstring();
        const std::wstring dst = MakeUniqueDestination(desktop, fname);
        if (MoveFileCrossVolumeSafe(itemPath, dst)) {
            PlaceDesktopIconAtScreenPoint(std::filesystem::path(dst).filename().wstring(), dropScreenPt);
            if (outRestoredPath) *outRestoredPath = dst;
            return true;
        }
    }

    // 3. Otherwise create a clean .lnk shortcut on Desktop at the dropped mouse position.
    std::wstring safeName = displayName.empty() ? std::filesystem::path(itemPath).stem().wstring() : displayName;
    for (wchar_t& ch : safeName) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            ch = L' ';
        }
    }
    const std::wstring dstLnk = MakeUniqueDestination(desktop, safeName + L".lnk");
    if (CreateDesktopShortcut(itemPath, dstLnk)) {
        PlaceDesktopIconAtScreenPoint(std::filesystem::path(dstLnk).filename().wstring(), dropScreenPt);
        if (outRestoredPath) *outRestoredPath = dstLnk;
        return true;
    }
    return false;
}

int DesktopOrganizer::RestoreAllToDesktop() {
    if (entries_.empty()) return 0;
    std::vector<std::pair<std::wstring, POINT>> posTargets;
    std::vector<OrganizedEntry> remaining;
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
            remaining.push_back(e);
        }
    }

    entries_ = std::move(remaining);
    SaveManifest();
    NotifyDesktopUpdated(UserDesktopDir());

    if (!posTargets.empty()) {
        Sleep(160);
        RestoreDesktopIconPositions(posTargets);
    }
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
