#pragma once

#include <atomic>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <thread>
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

    FileIndex(const FileIndex&) = delete;
    FileIndex& operator=(const FileIndex&) = delete;

    void StartBackgroundScan();
    void Stop();

    std::vector<FileSearchHit> Search(const std::wstring& query, size_t maxResults = 32) const;
    size_t IndexedCount() const;
    bool IsScanning() const { return scanning_.load(std::memory_order_relaxed); }

private:
    struct Node {
        int32_t parentIdx = -1;
        std::wstring name;
        std::wstring nameLower;
        bool isDir = false;
        uint8_t priority = 0; // 2 = user shell roots, 1 = data drives, 0 = deep/program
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
    void ScanRootTree(const std::wstring& rootPath, int maxDepth, uint8_t priority, bool skipAppData);
    std::wstring ReconstructPathLocked(int32_t idx) const;
    static bool ShouldSkipDir(const std::wstring& nameLower, bool skipAppData);

    mutable std::shared_mutex mutex_;
    std::vector<Node> nodes_;
    std::thread worker_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> scanning_{false};

    static constexpr size_t kMaxNodes = 150000;
};

} // namespace dg
