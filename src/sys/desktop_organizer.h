#pragma once

#include <Windows.h>

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dg {

enum class OrganizeCategory {
    App,
    Folder,
    Document,
};

struct OrganizedEntry {
    std::string id;
    std::wstring displayName;
    std::wstring originalPath;
    std::wstring archivedPath;
    OrganizeCategory category = OrganizeCategory::App;
    bool hasDesktopPos = false;
    int desktopX = 0;
    int desktopY = 0;
    bool pinnedToDock = false;
};

class DesktopOrganizer {
public:
    static DesktopOrganizer& Instance();

    static std::filesystem::path UserDesktopDir();
    static std::filesystem::path PublicDesktopDir();
    static std::filesystem::path ResolveStorageDir(const std::string& configuredDir);
    static std::filesystem::path ManifestPath();
    static OrganizeCategory ClassifyPath(const std::wstring& path);
    static std::wstring CategorySubdirName(OrganizeCategory cat);
    static std::wstring CategoryDisplayName(OrganizeCategory cat);
    static bool IsPathOnDesktop(const std::wstring& path);
    static bool IsPathOnUserDesktop(const std::wstring& path) { return IsPathOnDesktop(path); }

    static bool RunElevatedMoveBatch(const std::vector<std::pair<std::wstring, std::wstring>>& moves);
    static int ExecuteElevatedMoveBatchFile(const std::wstring& jsonPath);

    static std::unordered_map<std::wstring, POINT> SnapshotDesktopIconPositions();
    static void PlaceDesktopIconAtScreenPoint(const std::wstring& fileName, POINT screenPt);
    static void PlaceDesktopIconAtClientPoint(const std::wstring& fileName, POINT clientPt);
    static void RestoreDesktopIconPositions(const std::vector<std::pair<std::wstring, POINT>>& targets, bool alreadyClientCoords = true);

    void LoadManifest();
    bool SaveManifest() const;

    const std::vector<OrganizedEntry>& Entries() const { return entries_; }
    size_t CountByCategory(OrganizeCategory cat) const;
    const OrganizedEntry* FindById(const std::string& id) const;
    const OrganizedEntry* FindByArchivedPath(const std::wstring& path) const;

    int OrganizeDesktopAll(const std::string& configuredStorageDir);
    bool ArchiveSinglePath(
        const std::wstring& srcPath,
        const std::string& configuredStorageDir,
        bool pinToDock,
        OrganizedEntry& outEntry);

    bool RestoreEntryById(
        const std::string& id,
        const std::optional<POINT>& dropScreenPt = std::nullopt,
        std::wstring* outRestoredPath = nullptr);

    bool RestoreDockItemToDesktop(
        const std::wstring& itemPath,
        const std::wstring& displayName,
        POINT dropScreenPt,
        std::wstring* outRestoredPath = nullptr);

    int RestoreAllToDesktop();
    void SetPinnedStateForPath(const std::wstring& path, bool pinned);

private:
    DesktopOrganizer() = default;
    static std::wstring MakeUniqueDestination(const std::filesystem::path& dir, const std::wstring& fileName);
    static std::string GenerateEntryId(const std::wstring& path);
    static std::wstring NormalizeLower(const std::wstring& s);
    static bool SamePath(const std::wstring& a, const std::wstring& b);

    std::vector<OrganizedEntry> entries_;
};

} // namespace dg
