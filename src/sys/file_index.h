#pragma once

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dg {

struct FileSearchHit {
    std::wstring name;
    std::wstring fullPath;
    bool isDir = false;
    int score = 0;
};

class FileIndex {
public:
    static FileIndex& Instance();
    static std::vector<std::wstring> EnumerateFixedDrives();

    FileIndex(const FileIndex&) = delete;
    FileIndex& operator=(const FileIndex&) = delete;

    void Configure(
        const std::vector<std::string>& enabledDrivesUtf8,
        const std::vector<std::string>& excludedDirsUtf8);

    void StartBackgroundScan();
    void RebuildNow();
    void Stop();

    std::vector<FileSearchHit> Search(const std::wstring& query, size_t maxResults = 32) const;
    size_t IndexedCount() const;
    bool IsScanning() const { return scanning_.load(std::memory_order_relaxed); }
    bool IsWatching() const { return watching_.load(std::memory_order_relaxed); }

private:
    struct Node {
        int32_t parentIdx = -1;
        std::wstring name;
        std::wstring nameLower;
        bool isDir = false;
        uint8_t priority = 0; // 2 = user shell roots, 1 = data drives, 0 = deep/program
        bool deleted = false;
    };

    struct PendingDir {
        std::wstring path;
        int32_t nodeIdx = -1;
        int depth = 0;
        uint8_t priority = 0;
    };

    FileIndex() = default;
    ~FileIndex();

    void ScanThreadProc();
    void StartWatchers();
    void WatcherThreadProc(std::wstring watchRoot, uint8_t priority, bool skipAppData);
    void ScanRootTree(const std::wstring& rootPath, int maxDepth, uint8_t priority, bool skipAppData);
    void UpsertPath(const std::wstring& rawPath, uint8_t priority, bool skipAppData);
    void MarkRemovedPath(const std::wstring& rawPath);
    int32_t EnsureDirNodeLocked(const std::wstring& dirPath, uint8_t priority);
    bool IsDriveEnabledLocked(wchar_t driveLetter) const;
    bool IsExcludedPathLocked(const std::wstring& pathLower) const;
    bool PathHasSkippedSegment(const std::wstring& relPath, bool skipAppData) const;
    std::wstring ReconstructPathLocked(int32_t idx) const;
    static bool ShouldSkipDir(const std::wstring& nameLower, bool skipAppData);

    mutable std::shared_mutex mutex_;
    std::vector<Node> nodes_;
    std::unordered_map<std::wstring, int32_t> dirPathToIdx_;
    std::vector<std::wstring> enabledDrives_;
    std::vector<std::wstring> excludedDirsLower_;
    std::thread worker_;
    std::vector<std::thread> watcherThreads_;
    HANDLE stopEvent_ = nullptr;
    std::atomic<size_t> activeCount_{0};
    std::atomic<bool> started_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> scanning_{false};
    std::atomic<bool> watching_{false};

    static constexpr size_t kMaxNodes = 150000;
};

} // namespace dg
