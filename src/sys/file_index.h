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
    static constexpr uint8_t kFlagIsDir = 1u << 0;
    static constexpr uint8_t kFlagDeleted = 1u << 1;
    static constexpr uint8_t kFlagPrioShift = 2u;
    static constexpr uint8_t kFlagPrioMask = 0x03u << kFlagPrioShift;

    struct Node {
        int32_t parentIdx = -1;
        uint32_t nameOff = 0; // offset in flat UTF-8 namePool_
        uint16_t nameLen = 0; // UTF-8 byte length
        uint8_t flags = 0;    // bit0=isDir, bit1=deleted, bits2-3=priority
        uint8_t reserved = 0;

        bool IsDir() const { return (flags & kFlagIsDir) != 0; }
        bool IsDeleted() const { return (flags & kFlagDeleted) != 0; }
        void SetDeleted(bool d) {
            if (d) flags |= kFlagDeleted;
            else flags &= static_cast<uint8_t>(~kFlagDeleted);
        }
        uint8_t Priority() const { return static_cast<uint8_t>((flags & kFlagPrioMask) >> kFlagPrioShift); }
    };
    static_assert(sizeof(Node) == 12, "FileIndex::Node must stay compact (12 bytes)");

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
    int32_t FindDirByPathLowerLocked(const std::wstring& dirPathLower) const;
    void InsertDirHashLocked(const std::wstring& dirPathLower, int32_t nodeIdx);
    bool AppendNodeLocked(
        std::vector<Node>& targetNodes,
        std::string& targetPool,
        int32_t parentIdx,
        const std::wstring& name,
        bool isDir,
        uint8_t priority);
    bool IsDriveEnabledLocked(wchar_t driveLetter) const;
    bool IsExcludedPathLocked(const std::wstring& pathLower) const;
    bool PathHasSkippedSegment(const std::wstring& relPath, bool skipAppData) const;
    std::wstring ReconstructPathLocked(int32_t idx) const;
    std::wstring NodeNameWideLocked(const Node& nd) const;
    static bool ShouldSkipDir(const std::wstring& nameLower, bool skipAppData);
    static uint64_t HashPathLower(const std::wstring& pathLower);

    mutable std::shared_mutex mutex_;
    std::vector<Node> nodes_;
    std::string namePool_;
    std::unordered_multimap<uint64_t, int32_t> dirHashToIdx_;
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

    static constexpr size_t kMaxNodes = 120000;
};

} // namespace dg
