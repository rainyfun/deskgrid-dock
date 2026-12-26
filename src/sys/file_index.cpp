#include "sys/file_index.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <cwctype>
#include <queue>
#include <unordered_set>

#include "sys/desktop_organizer.h"

namespace dg {

namespace {

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::wstring Utf8ToWideLocal(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::wstring TrimTrailingSlashes(std::wstring s) {
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    if (s.size() == 3 && s[1] == L':' && (s[2] == L'\\' || s[2] == L'/')) {
        s.pop_back(); // "C:\" -> "C:" so joining with '\' yields "C:\Foo"
    }
    return s;
}

std::wstring SplitParent(const std::wstring& normPath, std::wstring& outBaseName) {
    const size_t pos = normPath.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        outBaseName = normPath;
        return {};
    }
    outBaseName = normPath.substr(pos + 1);
    return normPath.substr(0, pos);
}

std::wstring GetKnownFolderW(REFKNOWNFOLDERID fid) {
    PWSTR p = nullptr;
    std::wstring res;
    if (SUCCEEDED(SHGetKnownFolderPath(fid, 0, nullptr, &p)) && p) {
        res = p;
        CoTaskMemFree(p);
    }
    return res;
}

std::vector<std::wstring> SplitTokens(const std::wstring& q) {
    std::vector<std::wstring> tokens;
    std::wstring cur;
    for (wchar_t ch : q) {
        if (std::iswspace(ch)) {
            if (!cur.empty()) {
                tokens.push_back(ToLowerW(cur));
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) {
        tokens.push_back(ToLowerW(cur));
    }
    return tokens;
}

wchar_t DriveLetterOf(const std::wstring& path) {
    if (path.size() >= 2 && path[1] == L':') {
        return static_cast<wchar_t>(std::towupper(path[0]));
    }
    return 0;
}

} // namespace

FileIndex& FileIndex::Instance() {
    static FileIndex inst;
    return inst;
}

FileIndex::~FileIndex() {
    Stop();
}

std::vector<std::wstring> FileIndex::EnumerateFixedDrives() {
    std::vector<std::wstring> out;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        wchar_t rootBuf[4] = {letter, L':', L'\\', L'\0'};
        if (GetDriveTypeW(rootBuf) == DRIVE_FIXED) {
            out.push_back(std::wstring(1, letter));
        }
    }
    return out;
}

void FileIndex::Configure(
    const std::vector<std::string>& enabledDrivesUtf8,
    const std::vector<std::string>& excludedDirsUtf8) {
    std::unique_lock lock(mutex_);
    enabledDrives_.clear();
    for (const auto& d : enabledDrivesUtf8) {
        if (d.empty()) continue;
        const wchar_t ch = static_cast<wchar_t>(std::towupper(static_cast<unsigned char>(d[0])));
        if (ch >= L'A' && ch <= L'Z') {
            std::wstring norm(1, ch);
            if (std::find(enabledDrives_.begin(), enabledDrives_.end(), norm) == enabledDrives_.end()) {
                enabledDrives_.push_back(std::move(norm));
            }
        }
    }
    excludedDirsLower_.clear();
    for (const auto& p : excludedDirsUtf8) {
        std::wstring wp = TrimTrailingSlashes(Utf8ToWideLocal(p));
        if (wp.empty()) continue;
        std::wstring lo = ToLowerW(std::move(wp));
        if (std::find(excludedDirsLower_.begin(), excludedDirsLower_.end(), lo) == excludedDirsLower_.end()) {
            excludedDirsLower_.push_back(std::move(lo));
        }
    }
}

bool FileIndex::IsDriveEnabledLocked(wchar_t driveLetter) const {
    if (enabledDrives_.empty()) return true;
    const wchar_t up = static_cast<wchar_t>(std::towupper(driveLetter));
    for (const auto& d : enabledDrives_) {
        if (!d.empty() && d[0] == up) return true;
    }
    return false;
}

bool FileIndex::IsExcludedPathLocked(const std::wstring& pathLower) const {
    if (excludedDirsLower_.empty() || pathLower.empty()) return false;
    for (const auto& ex : excludedDirsLower_) {
        if (ex.empty()) continue;
        if (pathLower == ex) return true;
        if (pathLower.size() > ex.size() &&
            pathLower.compare(0, ex.size(), ex) == 0 &&
            pathLower[ex.size()] == L'\\') {
            return true;
        }
    }
    return false;
}

bool FileIndex::ShouldSkipDir(const std::wstring& nameLower, bool skipAppData) {
    if (nameLower.empty()) return true;
    if (nameLower == L"$recycle.bin" ||
        nameLower == L"system volume information" ||
        nameLower == L"windows" ||
        nameLower == L"winsxs" ||
        nameLower == L"programdata" ||
        nameLower == L"recovery" ||
        nameLower == L"perflogs" ||
        nameLower == L"config.msi" ||
        nameLower == L"msocache" ||
        nameLower == L"node_modules" ||
        nameLower == L".git" ||
        nameLower == L".vs" ||
        nameLower == L".cache" ||
        nameLower == L"__pycache__" ||
        nameLower == L"cmakefiles" ||
        nameLower == L"temp" ||
        nameLower == L"tmp") {
        return true;
    }
    if (skipAppData && nameLower == L"appdata") {
        return true;
    }
    return false;
}

bool FileIndex::PathHasSkippedSegment(const std::wstring& relPath, bool skipAppData) const {
    size_t start = 0;
    while (start < relPath.size()) {
        size_t sep = relPath.find_first_of(L"\\/", start);
        const bool isLast = (sep == std::wstring::npos);
        std::wstring seg = isLast ? relPath.substr(start) : relPath.substr(start, sep - start);
        if (!seg.empty()) {
            const std::wstring segLo = ToLowerW(std::move(seg));
            if (isLast && segLo == L"desktop.ini") return true;
            if (!isLast && ShouldSkipDir(segLo, skipAppData)) return true;
            if (isLast && ShouldSkipDir(segLo, skipAppData)) return true;
        }
        if (isLast) break;
        start = sep + 1;
    }
    return false;
}

void FileIndex::StartBackgroundScan() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        return;
    }
    stopRequested_.store(false, std::memory_order_relaxed);
    if (!stopEvent_) {
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(stopEvent_);
    }
    scanning_.store(true, std::memory_order_relaxed);
    worker_ = std::thread([this]() { ScanThreadProc(); });
}

void FileIndex::RebuildNow() {
    Stop();
    {
        std::unique_lock lock(mutex_);
        nodes_.clear();
        dirPathToIdx_.clear();
        activeCount_.store(0, std::memory_order_relaxed);
    }
    StartBackgroundScan();
}

void FileIndex::Stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    for (auto& t : watcherThreads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    watcherThreads_.clear();
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    watching_.store(false, std::memory_order_relaxed);
    scanning_.store(false, std::memory_order_relaxed);
    started_.store(false, std::memory_order_relaxed);
}

size_t FileIndex::IndexedCount() const {
    return activeCount_.load(std::memory_order_relaxed);
}

int32_t FileIndex::EnsureDirNodeLocked(const std::wstring& rawDirPath, uint8_t priority) {
    const std::wstring dirPath = TrimTrailingSlashes(rawDirPath);
    if (dirPath.empty()) return -1;
    const std::wstring dirLo = ToLowerW(dirPath);
    auto it = dirPathToIdx_.find(dirLo);
    if (it != dirPathToIdx_.end()) {
        Node& nd = nodes_[static_cast<size_t>(it->second)];
        if (nd.deleted) {
            nd.deleted = false;
            if (nd.parentIdx >= 0) {
                activeCount_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return it->second;
    }

    if (nodes_.size() >= kMaxNodes) return -1;

    // Drive root like "C:"
    if (dirPath.size() == 2 && dirPath[1] == L':') {
        const int32_t idx = static_cast<int32_t>(nodes_.size());
        nodes_.push_back({-1, dirPath, dirLo, true, priority, false});
        dirPathToIdx_[dirLo] = idx;
        return idx;
    }

    std::wstring baseName;
    const std::wstring parentPath = SplitParent(dirPath, baseName);
    if (parentPath.empty()) {
        const int32_t idx = static_cast<int32_t>(nodes_.size());
        nodes_.push_back({-1, dirPath, dirLo, true, priority, false});
        dirPathToIdx_[dirLo] = idx;
        return idx;
    }

    const int32_t parentIdx = EnsureDirNodeLocked(parentPath, priority);
    if (parentIdx < 0 || nodes_.size() >= kMaxNodes) return -1;

    const int32_t idx = static_cast<int32_t>(nodes_.size());
    nodes_.push_back({parentIdx, baseName, ToLowerW(baseName), true, priority, false});
    dirPathToIdx_[dirLo] = idx;
    activeCount_.fetch_add(1, std::memory_order_relaxed);
    return idx;
}

void FileIndex::ScanRootTree(const std::wstring& rawRoot, int maxDepth, uint8_t priority, bool skipAppData) {
    if (rawRoot.empty() || stopRequested_.load(std::memory_order_relaxed)) return;
    const std::wstring root = TrimTrailingSlashes(rawRoot);
    const std::wstring rootLo = ToLowerW(root);
    bool hasExclusions = false;
    {
        std::shared_lock lock(mutex_);
        if (IsExcludedPathLocked(rootLo)) return;
        hasExclusions = !excludedDirsLower_.empty();
    }

    const DWORD attrs = GetFileAttributesW((root.size() == 2 && root[1] == L':') ? (root + L"\\").c_str() : root.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return;

    int32_t rootIdx = -1;
    {
        std::unique_lock lock(mutex_);
        if (nodes_.size() >= kMaxNodes) return;
        auto it = dirPathToIdx_.find(rootLo);
        if (it != dirPathToIdx_.end()) {
            rootIdx = it->second;
        } else {
            rootIdx = static_cast<int32_t>(nodes_.size());
            nodes_.push_back({-1, root, rootLo, true, priority, false});
            dirPathToIdx_[rootLo] = rootIdx;
        }
    }

    std::queue<PendingDir> bfs;
    bfs.push({root, rootIdx, 0, priority});

    std::vector<Node> batch;
    std::vector<std::wstring> batchDirPathsLower;
    batch.reserve(512);
    batchDirPathsLower.reserve(64);

    struct BatchDirRef {
        int32_t localIdx;
        std::wstring pathLower;
    };
    std::vector<BatchDirRef> batchDirs;
    batchDirs.reserve(64);

    auto flushBatch = [&](std::vector<PendingDir>* pendingDirs) {
        if (batch.empty()) return;
        std::unique_lock lock(mutex_);
        if (nodes_.size() >= kMaxNodes) {
            batch.clear();
            batchDirs.clear();
            if (pendingDirs) pendingDirs->clear();
            return;
        }
        const int32_t base = static_cast<int32_t>(nodes_.size());
        const size_t canAdd = (std::min)(batch.size(), kMaxNodes - nodes_.size());
        nodes_.insert(nodes_.end(),
                      std::make_move_iterator(batch.begin()),
                      std::make_move_iterator(batch.begin() + static_cast<ptrdiff_t>(canAdd)));
        activeCount_.fetch_add(canAdd, std::memory_order_relaxed);

        for (const auto& bd : batchDirs) {
            if (static_cast<size_t>(bd.localIdx) < canAdd) {
                dirPathToIdx_[bd.pathLower] = base + bd.localIdx;
            }
        }
        if (pendingDirs) {
            for (auto& pd : *pendingDirs) {
                if (static_cast<size_t>(pd.nodeIdx) < canAdd) {
                    pd.nodeIdx += base;
                    bfs.push(std::move(pd));
                }
            }
            pendingDirs->clear();
        }
        batch.clear();
        batchDirs.clear();
    };

    std::vector<PendingDir> newDirs;
    newDirs.reserve(64);

    while (!bfs.empty() && !stopRequested_.load(std::memory_order_relaxed)) {
        {
            std::shared_lock lock(mutex_);
            if (nodes_.size() >= kMaxNodes) break;
        }

        const PendingDir cur = bfs.front();
        bfs.pop();
        if (cur.depth >= maxDepth) continue;

        const std::wstring pattern = cur.path + L"\\*";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) continue;

        do {
            if (stopRequested_.load(std::memory_order_relaxed)) break;
            if (fd.cFileName[0] == L'.') {
                if (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')) {
                    continue;
                }
            }
            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const bool isSystem = (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0;
            const bool isReparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (isSystem) continue;

            std::wstring fname(fd.cFileName);
            std::wstring fnameLo = ToLowerW(fname);
            if (!isDir && fnameLo == L"desktop.ini") continue;
            if (isDir && ShouldSkipDir(fnameLo, skipAppData)) continue;

            std::wstring fullChildPath;
            std::wstring fullChildLo;
            if (isDir) {
                fullChildPath = cur.path + L"\\" + fname;
                fullChildLo = ToLowerW(fullChildPath);
                if (hasExclusions) {
                    std::shared_lock lock(mutex_);
                    if (IsExcludedPathLocked(fullChildLo)) continue;
                }
            } else if (hasExclusions) {
                fullChildLo = ToLowerW(cur.path + L"\\" + fname);
                std::shared_lock lock(mutex_);
                if (IsExcludedPathLocked(fullChildLo)) continue;
            }

            const int32_t localIdx = static_cast<int32_t>(batch.size());
            batch.push_back({cur.nodeIdx, std::move(fname), std::move(fnameLo), isDir, cur.priority, false});

            if (isDir) {
                batchDirs.push_back({localIdx, std::move(fullChildLo)});
                if (!isReparse && cur.depth + 1 < maxDepth) {
                    newDirs.push_back({std::move(fullChildPath), localIdx, cur.depth + 1, cur.priority});
                }
            }

            if (batch.size() >= 512) {
                flushBatch(&newDirs);
            }
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
        if (!batch.empty()) {
            flushBatch(&newDirs);
        }
    }
}

void FileIndex::UpsertPath(const std::wstring& rawPath, uint8_t priority, bool skipAppData) {
    const std::wstring normPath = TrimTrailingSlashes(rawPath);
    if (normPath.empty() || stopRequested_.load(std::memory_order_relaxed)) return;
    const std::wstring normLo = ToLowerW(normPath);

    std::wstring baseName;
    const std::wstring parentPath = SplitParent(normPath, baseName);
    if (parentPath.empty() || baseName.empty()) return;
    const std::wstring baseLo = ToLowerW(baseName);

    const DWORD attrs = GetFileAttributesW(normPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isSystem = (attrs & FILE_ATTRIBUTE_SYSTEM) != 0;
    const bool isReparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    if (isSystem) return;
    if (!isDir && baseLo == L"desktop.ini") return;
    if (isDir && ShouldSkipDir(baseLo, skipAppData)) return;

    bool insertedNewDir = false;
    {
        std::unique_lock lock(mutex_);
        if (IsExcludedPathLocked(normLo)) return;
        const wchar_t drv = DriveLetterOf(normPath);
        if (drv && !IsDriveEnabledLocked(drv)) return;

        if (isDir) {
            auto it = dirPathToIdx_.find(normLo);
            if (it != dirPathToIdx_.end()) {
                Node& nd = nodes_[static_cast<size_t>(it->second)];
                if (nd.deleted) {
                    nd.deleted = false;
                    if (nd.parentIdx >= 0) {
                        activeCount_.fetch_add(1, std::memory_order_relaxed);
                    }
                    insertedNewDir = !isReparse;
                }
                return;
            }
        }

        const int32_t parentIdx = EnsureDirNodeLocked(parentPath, priority);
        if (parentIdx < 0 || nodes_.size() >= kMaxNodes) return;

        // Avoid duplicate file entry under same parent
        if (!isDir) {
            for (auto& nd : nodes_) {
                if (nd.parentIdx == parentIdx && !nd.isDir && nd.nameLower == baseLo) {
                    if (nd.deleted) {
                        nd.deleted = false;
                        activeCount_.fetch_add(1, std::memory_order_relaxed);
                    }
                    return;
                }
            }
        }

        const int32_t newIdx = static_cast<int32_t>(nodes_.size());
        nodes_.push_back({parentIdx, baseName, baseLo, isDir, priority, false});
        activeCount_.fetch_add(1, std::memory_order_relaxed);
        if (isDir) {
            dirPathToIdx_[normLo] = newIdx;
            insertedNewDir = !isReparse;
        }
    }

    if (insertedNewDir && !stopRequested_.load(std::memory_order_relaxed)) {
        ScanRootTree(normPath, 3, priority, skipAppData);
    }
}

void FileIndex::MarkRemovedPath(const std::wstring& rawPath) {
    const std::wstring normPath = TrimTrailingSlashes(rawPath);
    if (normPath.empty()) return;
    const std::wstring normLo = ToLowerW(normPath);

    std::wstring baseName;
    const std::wstring parentPath = SplitParent(normPath, baseName);
    const std::wstring parentLo = ToLowerW(TrimTrailingSlashes(parentPath));
    const std::wstring baseLo = ToLowerW(baseName);

    std::unique_lock lock(mutex_);
    // Case 1: Known directory (mark directory and entire subtree deleted)
    auto itDir = dirPathToIdx_.find(normLo);
    if (itDir != dirPathToIdx_.end()) {
        std::unordered_set<int32_t> deletedDirs;
        const std::wstring prefix = normLo + L"\\";
        for (auto it = dirPathToIdx_.begin(); it != dirPathToIdx_.end();) {
            if (it->first == normLo ||
                (it->first.size() > prefix.size() && it->first.compare(0, prefix.size(), prefix) == 0)) {
                deletedDirs.insert(it->second);
                it = dirPathToIdx_.erase(it);
            } else {
                ++it;
            }
        }
        size_t removed = 0;
        for (size_t i = 0; i < nodes_.size(); ++i) {
            Node& nd = nodes_[i];
            if (nd.deleted) continue;
            if (deletedDirs.count(static_cast<int32_t>(i)) || deletedDirs.count(nd.parentIdx)) {
                nd.deleted = true;
                if (nd.parentIdx >= 0) ++removed;
            }
        }
        if (removed > 0) {
            size_t cur = activeCount_.load(std::memory_order_relaxed);
            activeCount_.store(removed >= cur ? 0 : (cur - removed), std::memory_order_relaxed);
        }
        return;
    }

    // Case 2: File inside known parent directory
    auto itParent = dirPathToIdx_.find(parentLo);
    if (itParent == dirPathToIdx_.end()) return;
    const int32_t pIdx = itParent->second;
    for (auto& nd : nodes_) {
        if (!nd.deleted && nd.parentIdx == pIdx && nd.nameLower == baseLo) {
            nd.deleted = true;
            if (nd.parentIdx >= 0) {
                size_t cur = activeCount_.load(std::memory_order_relaxed);
                if (cur > 0) activeCount_.store(cur - 1, std::memory_order_relaxed);
            }
            break;
        }
    }
}

void FileIndex::WatcherThreadProc(std::wstring watchRoot, uint8_t priority, bool skipAppData) {
    if (watchRoot.empty() || !stopEvent_) return;
    const std::wstring openPath =
        (watchRoot.size() == 2 && watchRoot[1] == L':') ? (watchRoot + L"\\") : watchRoot;
    const std::wstring cleanRoot = TrimTrailingSlashes(watchRoot);

    HANDLE hDir = CreateFileW(
        openPath.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (hDir == INVALID_HANDLE_VALUE) return;

    HANDLE ovEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ovEvent) {
        CloseHandle(hDir);
        return;
    }

    std::vector<BYTE> buffer(64 * 1024);
    HANDLE waitHandles[2] = {ovEvent, stopEvent_};

    while (!stopRequested_.load(std::memory_order_relaxed)) {
        ResetEvent(ovEvent);
        OVERLAPPED ov{};
        ov.hEvent = ovEvent;
        DWORD bytesReturned = 0;

        const BOOL ok = ReadDirectoryChangesW(
            hDir,
            buffer.data(),
            static_cast<DWORD>(buffer.size()),
            TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
            &bytesReturned,
            &ov,
            nullptr);
        if (!ok) {
            break;
        }

        const DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
        if (waitRes != WAIT_OBJECT_0) {
            CancelIoEx(hDir, &ov);
            DWORD dummy = 0;
            GetOverlappedResult(hDir, &ov, &dummy, TRUE);
            break;
        }

        DWORD transferred = 0;
        if (!GetOverlappedResult(hDir, &ov, &transferred, FALSE) || transferred == 0) {
            continue;
        }

        size_t offset = 0;
        while (offset + sizeof(FILE_NOTIFY_INFORMATION) <= transferred) {
            auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data() + offset);
            const size_t nameChars = fni->FileNameLength / sizeof(wchar_t);
            if (nameChars > 0) {
                std::wstring relPath(fni->FileName, nameChars);
                if (!PathHasSkippedSegment(relPath, skipAppData)) {
                    const std::wstring fullPath = cleanRoot + L"\\" + relPath;
                    const std::wstring fullLo = ToLowerW(fullPath);
                    bool excluded = false;
                    {
                        std::shared_lock lock(mutex_);
                        excluded = IsExcludedPathLocked(fullLo);
                    }
                    if (!excluded) {
                        switch (fni->Action) {
                            case FILE_ACTION_ADDED:
                            case FILE_ACTION_RENAMED_NEW_NAME:
                                UpsertPath(fullPath, priority, skipAppData);
                                break;
                            case FILE_ACTION_REMOVED:
                            case FILE_ACTION_RENAMED_OLD_NAME:
                                MarkRemovedPath(fullPath);
                                break;
                            default:
                                break;
                        }
                    }
                }
            }
            if (fni->NextEntryOffset == 0) break;
            offset += fni->NextEntryOffset;
        }
    }

    CloseHandle(ovEvent);
    CloseHandle(hDir);
}

void FileIndex::StartWatchers() {
    if (stopRequested_.load(std::memory_order_relaxed) || !stopEvent_) return;

    struct WatchSpec {
        std::wstring root;
        uint8_t priority;
        bool skipAppData;
    };
    std::vector<WatchSpec> specs;
    std::unordered_set<std::wstring> seen;

    auto addSpec = [&](const std::wstring& raw, uint8_t prio, bool skipApp) {
        if (raw.empty()) return;
        const std::wstring norm = TrimTrailingSlashes(raw);
        const wchar_t drv = DriveLetterOf(norm);
        if (!drv) return;
        {
            std::shared_lock lock(mutex_);
            if (!IsDriveEnabledLocked(drv)) return;
            if (IsExcludedPathLocked(ToLowerW(norm))) return;
        }
        const DWORD attrs = GetFileAttributesW((norm.size() == 2 && norm[1] == L':') ? (norm + L"\\").c_str() : norm.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return;
        const std::wstring key = ToLowerW(norm);
        if (seen.insert(key).second) {
            specs.push_back({norm, prio, skipApp});
        }
    };

    wchar_t winDir[MAX_PATH]{};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const wchar_t sysDrive = (winDir[0] ? static_cast<wchar_t>(std::towupper(winDir[0])) : L'C');

    // User profile covers Desktop, Documents, Downloads, Pictures, Videos, Music, Start Menu
    const std::wstring userProf = GetKnownFolderW(FOLDERID_Profile);
    const std::wstring userProfLo = ToLowerW(TrimTrailingSlashes(userProf));
    addSpec(userProf, 2, true);

    const std::wstring extraUserRoots[] = {
        DesktopOrganizer::UserDesktopDir().wstring(),
        DesktopOrganizer::PublicDesktopDir().wstring(),
        GetKnownFolderW(FOLDERID_CommonPrograms),
    };
    for (const auto& r : extraUserRoots) {
        if (r.empty()) continue;
        const std::wstring rLo = ToLowerW(TrimTrailingSlashes(r));
        if (!userProfLo.empty() && rLo.rfind(userProfLo + L"\\", 0) == 0) continue;
        addSpec(r, 2, true);
    }

    // Watch all enabled non-system fixed drives at root
    const auto drives = EnumerateFixedDrives();
    for (const auto& d : drives) {
        if (d.empty() || d[0] == sysDrive) continue;
        addSpec(d + L":\\", 1, true);
    }

    if (specs.empty()) return;
    watching_.store(true, std::memory_order_relaxed);
    for (auto& sp : specs) {
        watcherThreads_.emplace_back([this, r = std::move(sp.root), p = sp.priority, s = sp.skipAppData]() {
            WatcherThreadProc(r, p, s);
        });
    }
}

void FileIndex::ScanThreadProc() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    // Phase 1: High-priority user shell folders (desktop, docs, downloads, media, start menu)
    const std::wstring phase1Roots[] = {
        DesktopOrganizer::UserDesktopDir().wstring(),
        DesktopOrganizer::PublicDesktopDir().wstring(),
        GetKnownFolderW(FOLDERID_Documents),
        GetKnownFolderW(FOLDERID_Downloads),
        GetKnownFolderW(FOLDERID_Pictures),
        GetKnownFolderW(FOLDERID_Videos),
        GetKnownFolderW(FOLDERID_Music),
        GetKnownFolderW(FOLDERID_Programs),
        GetKnownFolderW(FOLDERID_CommonPrograms),
    };
    for (const auto& r : phase1Roots) {
        if (stopRequested_.load(std::memory_order_relaxed)) break;
        const wchar_t drv = DriveLetterOf(r);
        if (drv) {
            std::shared_lock lock(mutex_);
            if (!IsDriveEnabledLocked(drv)) continue;
        }
        ScanRootTree(r, 6, 2, true);
    }

    // Phase 2: All enabled fixed drives
    if (!stopRequested_.load(std::memory_order_relaxed)) {
        wchar_t winDir[MAX_PATH]{};
        GetWindowsDirectoryW(winDir, MAX_PATH);
        const wchar_t sysDrive = (winDir[0] ? static_cast<wchar_t>(std::towupper(winDir[0])) : L'C');

        const auto drives = EnumerateFixedDrives();
        for (const auto& d : drives) {
            if (stopRequested_.load(std::memory_order_relaxed)) break;
            if (d.empty()) continue;
            const wchar_t letter = d[0];
            {
                std::shared_lock lock(mutex_);
                if (!IsDriveEnabledLocked(letter)) continue;
            }
            if (letter == sysDrive) {
                const std::wstring userProf = GetKnownFolderW(FOLDERID_Profile);
                if (!userProf.empty()) ScanRootTree(userProf, 4, 1, true);
                ScanRootTree(GetKnownFolderW(FOLDERID_ProgramFiles), 2, 0, false);
                ScanRootTree(GetKnownFolderW(FOLDERID_ProgramFilesX86), 2, 0, false);
            } else {
                ScanRootTree(d + L":\\", 5, 1, true);
            }
        }
    }

    scanning_.store(false, std::memory_order_relaxed);
    if (!stopRequested_.load(std::memory_order_relaxed)) {
        StartWatchers();
    }
}

std::wstring FileIndex::ReconstructPathLocked(int32_t idx) const {
    if (idx < 0 || static_cast<size_t>(idx) >= nodes_.size()) return {};
    std::vector<const std::wstring*> parts;
    int32_t cur = idx;
    int guard = 0;
    while (cur >= 0 && static_cast<size_t>(cur) < nodes_.size() && guard++ < 64) {
        parts.push_back(&nodes_[static_cast<size_t>(cur)].name);
        cur = nodes_[static_cast<size_t>(cur)].parentIdx;
    }
    if (parts.empty()) return {};
    std::wstring out = *parts.back();
    for (int i = static_cast<int>(parts.size()) - 2; i >= 0; --i) {
        if (!out.empty() && out.back() != L'\\') out.push_back(L'\\');
        out += *parts[static_cast<size_t>(i)];
    }
    return out;
}

std::vector<FileSearchHit> FileIndex::Search(const std::wstring& query, size_t maxResults) const {
    const auto tokens = SplitTokens(query);
    if (tokens.empty() || maxResults == 0) return {};

    struct Cand {
        int32_t idx;
        int score;
    };
    std::vector<Cand> cands;
    cands.reserve(256);

    std::shared_lock lock(mutex_);
    const size_t n = nodes_.size();
    for (size_t i = 0; i < n; ++i) {
        const Node& node = nodes_[i];
        if (node.deleted || node.parentIdx < 0) continue;

        bool allMatch = true;
        for (const auto& tk : tokens) {
            if (node.nameLower.find(tk) == std::wstring::npos) {
                allMatch = false;
                break;
            }
        }
        if (!allMatch) continue;

        int score = 60;
        const std::wstring& firstTk = tokens[0];
        if (node.nameLower == firstTk) {
            score = 100;
        } else if (node.nameLower.rfind(firstTk, 0) == 0) {
            score = 84;
        } else if (node.isDir && node.nameLower.find(firstTk) != std::wstring::npos) {
            score = 70;
        }
        score += static_cast<int>(node.priority) * 6;
        if (node.isDir) {
            score += 6;
        } else {
            const size_t dot = node.nameLower.rfind(L'.');
            if (dot != std::wstring::npos) {
                const std::wstring ext = node.nameLower.substr(dot);
                if (ext == L".lnk" || ext == L".url") {
                    score += 18;
                } else if (ext == L".exe") {
                    score += 10;
                } else if (ext == L".dll" || ext == L".sys" || ext == L".dat" || ext == L".db" ||
                           ext == L".tmp" || ext == L".log" || ext == L".obj" || ext == L".pdb" ||
                           ext == L".pak" || ext == L".bin" || ext == L".cache" || ext == L".manifest" ||
                           ext == L".mui" || ext == L".cat" || ext == L".tlb" || ext == L".lib" ||
                           ext == L".exp" || ext == L".node" || ext == L".asar") {
                    score -= 25;
                }
            }
        }
        if (node.name.size() <= 24) score += 3;

        cands.push_back({static_cast<int32_t>(i), score});
    }

    const size_t sortLimit = (std::min)(cands.size(), maxResults * 4);
    std::partial_sort(
        cands.begin(),
        cands.begin() + static_cast<ptrdiff_t>(sortLimit),
        cands.end(),
        [](const Cand& a, const Cand& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.idx < b.idx;
        });

    std::vector<FileSearchHit> out;
    out.reserve(maxResults);
    std::unordered_set<std::wstring> seenPaths;

    for (size_t k = 0; k < sortLimit && out.size() < maxResults; ++k) {
        const Node& nd = nodes_[static_cast<size_t>(cands[k].idx)];
        std::wstring full = ReconstructPathLocked(cands[k].idx);
        if (full.empty()) continue;
        const std::wstring key = ToLowerW(full);
        if (!seenPaths.insert(key).second) continue;
        out.push_back({nd.name, std::move(full), nd.isDir, cands[k].score});
    }
    return out;
}

} // namespace dg
