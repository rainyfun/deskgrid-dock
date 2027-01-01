#pragma once

#include <Windows.h>

#include <filesystem>
#include <functional>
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
    std::string customGroup;
};

// Remembered state of an organized item at the moment it was restored to the desktop,
// so re-organizing it later brings back its group and Dock pin automatically.
struct SessionRecord {
    std::string key; // lower-cased original file name
    std::string customGroup;
    bool pinnedToDock = false;
};

struct HiddenSystemIconBackup {
    std::string clsid;
    bool existed = false;
    uint32_t originalValue = 0;
};

struct SystemIconPosBackup {
    std::wstring parsingName;
    int x = 0;
    int y = 0;
};

class DesktopOrganizer {
public:
    static DesktopOrganizer& Instance();

    static std::filesystem::path UserDesktopDir();
    static std::filesystem::path PublicDesktopDir();
    static std::filesystem::path ResolveStorageDir(const std::string& configuredDir);
    static std::filesystem::path ResolveFilesStorageDir(const std::string& configuredDir);
    void EnsureFilesSubdirMigrated(const std::string& configuredDir);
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
    static int MoveDesktopIconsAwayFromRects(const std::vector<RECT>& forbiddenScreenRects);
    static int MoveDesktopIconsAwayFromRectsWithFreeze(const std::vector<RECT>& forbiddenScreenRects, int maxWaitMs = 220);
    static void FreezeDesktopRedrawImmediate();
    static void UnfreezeDesktopRedrawImmediate();

    void LoadManifest();
    bool SaveManifest() const;

    const std::vector<OrganizedEntry>& Entries() const { return entries_; }
    const std::vector<std::string>& CustomGroups() const { return customGroups_; }
    const std::vector<std::string>& DockPinnedGroups() const { return dockPinnedGroups_; }
    size_t CountByCategory(OrganizeCategory cat) const;
    size_t CountByCustomGroup(const std::string& groupName) const;
    const OrganizedEntry* FindById(const std::string& id) const;
    const OrganizedEntry* FindByArchivedPath(const std::wstring& path) const;
    std::wstring CurrentSelfExeDiskPath() const;

    bool AddCustomGroup(const std::string& groupName);
    bool RenameCustomGroup(const std::string& oldName, const std::string& newName);
    bool DeleteCustomGroup(const std::string& groupName);
    bool SetEntryCustomGroup(const std::string& entryId, const std::string& groupName);
    bool IsGroupPinnedToDock(const std::string& groupName) const;
    bool SetGroupPinnedToDock(const std::string& groupName, bool pinned);
    bool ReorderEntriesByIds(const std::vector<std::string>& orderedIds);
    bool ReorderCustomGroup(size_t fromIdx, size_t toIdx);

    int OrganizeDesktopAll(const std::string& configuredStorageDir, bool allowElevation = true);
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

    std::wstring PrepareFileForOleDragOut(
        const std::wstring& itemPath,
        const std::wstring& displayName,
        bool& outIsTempFile) const;
    static bool RunOleDragToShell(
        HWND ownerHwnd,
        const std::wstring& filePath,
        DWORD allowedEffects,
        DWORD preferredEffect,
        DWORD* outEffect = nullptr);
    static bool RunOleDragMoveToShell(
        HWND ownerHwnd,
        const std::wstring& filePath,
        DWORD* outEffect = nullptr);
    bool RemoveEntryById(const std::string& id);
    bool RemoveEntryByArchivedPath(const std::wstring& archivedPath);
    bool RenameEntryById(const std::string& id, const std::wstring& newFileName);
    bool RegisterExistingArchivedPath(const std::wstring& archivedPath);

    int RestoreAllToDesktop(bool allowElevation = true);
    bool HideSystemDesktopIcons();
    bool RestoreSystemDesktopIcons(bool applyPositionsNow = true);
    bool HasHiddenSystemIcons() const { return systemIconsHidden_; }
    // Ids of entries re-pinned from the last-session snapshot; caller adds them to the Dock.
    std::vector<std::string> TakeSnapshotPinnedIds();
    const std::vector<SessionRecord>& LastSession() const { return lastSession_; }
    bool ShouldRestoreOrganizedOnStartup() const { return restoreOrganizedOnStartup_; }
    void SetRestoreOrganizedOnStartup(bool enable);
    void SetRestoreLifecycleCallbacks(
        std::function<void()> onBefore,
        std::function<void(int restoredCount)> onAfter);
    void SetPinnedStateForPath(const std::wstring& path, bool pinned);
    void SyncPinnedStates(const std::vector<std::wstring>& dockPaths);

private:
    DesktopOrganizer() = default;
    static std::wstring MakeUniqueDestination(const std::filesystem::path& dir, const std::wstring& fileName);
    static std::string GenerateEntryId(const std::wstring& path);
    static std::wstring NormalizeLower(const std::wstring& s);
    static bool SamePath(const std::wstring& a, const std::wstring& b);

    static std::string SessionKey(const std::wstring& pathOrName);
    void RecordSession(const OrganizedEntry& e);
    void ApplySession(OrganizedEntry& e);

    std::vector<OrganizedEntry> entries_;
    std::vector<std::string> customGroups_;
    std::vector<std::string> dockPinnedGroups_;
    bool restoreOrganizedOnStartup_ = false;
    bool systemIconsHidden_ = false;
    std::vector<HiddenSystemIconBackup> systemIconBackups_;
    std::vector<SystemIconPosBackup> systemIconPositions_;
    std::vector<SessionRecord> lastSession_;
    std::vector<std::string> snapshotPinnedIds_;
    std::function<void()> onBeforeRestore_;
    std::function<void(int restoredCount)> onAfterRestore_;
};

} // namespace dg
