#pragma once

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dg {

struct WpnHandlerAsset {
    std::wstring primaryId;
    std::wstring handlerType;
    std::wstring displayName;
    std::wstring iconUri;
};

struct NotifAppEntry {
    std::wstring aumid;
    std::wstring displayName;
    std::wstring exePath;
    std::wstring iconSource;
    std::wstring iconPngPath;
    int64_t updatedAt = 0;
};

class NotificationAppCatalog {
public:
    using LearnedCallback = std::function<void(
        const std::wstring& aumid,
        const NotifAppEntry& entry,
        const std::vector<uint8_t>& pbgra,
        int w,
        int h)>;

    static constexpr int kIconSize = 96;

    static NotificationAppCatalog& Instance();

    void Start(std::filesystem::path cacheDir = {});
    void Stop();

    void SyncFromWpnHandlers(const std::vector<WpnHandlerAsset>& handlers);

    bool Lookup(const std::wstring& aumid, const std::wstring& exeStem, NotifAppEntry& outEntry) const;

    bool ResolveAndCacheIconPixels(
        const std::wstring& aumid,
        const std::wstring& exeStem,
        const std::wstring& hintExePath,
        std::vector<uint8_t>& outPbgra,
        int& outW,
        int& outH,
        std::wstring& outDisplayName);

    void LearnMissingAppAsync(
        const std::wstring& aumid,
        const std::wstring& exeStem,
        const std::wstring& appName,
        LearnedCallback onLearned);

    // Persistence & testable helpers
    bool LoadCatalogFromDir(const std::filesystem::path& dir);
    void ResetForTest(const std::filesystem::path& dir);
    void RegisterLearnedEntryForTest(
        const std::wstring& aumid,
        const std::wstring& displayName,
        const std::vector<uint8_t>& pbgra,
        int w,
        int h);
    size_t EntryCount() const;
    std::filesystem::path CacheDir() const;

    static bool SaveIconPng(
        const std::filesystem::path& pngPath,
        const std::vector<uint8_t>& pbgra,
        int w,
        int h);
    static bool LoadIconPng(
        const std::filesystem::path& pngPath,
        std::vector<uint8_t>& outPbgra,
        int& outW,
        int& outH);

    static bool ExtractAppsFolderIcon(
        const std::wstring& aumid,
        std::vector<uint8_t>& outPbgra,
        int& outW,
        int& outH,
        std::wstring& outDisplayName);

private:
    NotificationAppCatalog() = default;
    ~NotificationAppCatalog();
    NotificationAppCatalog(const NotificationAppCatalog&) = delete;
    NotificationAppCatalog& operator=(const NotificationAppCatalog&) = delete;

    void WatcherThreadProc();
    void PerformFullScan(bool preCacheWpnIcons);
    void SaveCatalogLocked() const;
    void StoreEntryAndPngLocked(
        const std::wstring& keyLower,
        NotifAppEntry entry,
        const std::vector<uint8_t>& pbgra,
        int w,
        int h);
    bool EnsurePngPathReady(const std::wstring& keyLower, NotifAppEntry& entry);
    std::filesystem::path MakePngPathLocked(const std::wstring& keyLower) const;

    void ScanAppsFolder(std::unordered_map<std::wstring, NotifAppEntry>& discovered);
    void ScanAppUserModelIdRegistry(std::unordered_map<std::wstring, NotifAppEntry>& discovered);
    bool TryResolveFromRegistryOrWpn(
        const std::wstring& aumid,
        std::vector<uint8_t>& outPbgra,
        int& outW,
        int& outH,
        std::wstring& outDisplayName,
        std::wstring& outIconSource);
    bool TryResolveFromRunningOrTray(
        const std::wstring& aumid,
        const std::wstring& exeStem,
        const std::wstring& hintExePath,
        std::vector<uint8_t>& outPbgra,
        int& outW,
        int& outH,
        std::wstring& outExePath);
    bool TryLearnFromUninstallAndAppPaths(
        const std::wstring& aumid,
        const std::wstring& exeStem,
        const std::wstring& appName,
        std::vector<uint8_t>& outPbgra,
        int& outW,
        int& outH,
        std::wstring& outDisplayName,
        std::wstring& outExePath);

    mutable std::mutex mutex_;
    std::filesystem::path cacheDir_;
    std::unordered_map<std::wstring, NotifAppEntry> entries_;        // keyed by lowercase AUMID
    std::unordered_map<std::wstring, std::wstring> stemToAumid_;     // normalized exe stem -> lowercase AUMID
    std::unordered_map<std::wstring, WpnHandlerAsset> wpnHandlers_;  // lowercase PrimaryId -> asset
    std::unordered_set<std::wstring> learningInFlight_;
    std::unordered_map<std::wstring, ULONGLONG> learnFailedTick_;

    std::atomic<bool> started_{false};
    std::atomic<bool> stopWatcher_{false};
    HANDLE stopEvent_ = nullptr;
    HANDLE rescanEvent_ = nullptr;
    std::thread watcherThread_;
};

} // namespace dg
