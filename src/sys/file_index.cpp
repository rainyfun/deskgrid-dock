#include "sys/file_index.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <limits>
#include <queue>
#include <string_view>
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

std::wstring Utf8ViewToWide(std::string_view sv) {
    if (sv.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, sv.data(), static_cast<int>(sv.size()), out.data(), n);
    return out;
}

std::string WideToUtf8Local(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string ToLowerAsciiOrUtf8(std::string_view utf8, std::wstring& scratchW) {
    bool allAscii = true;
    for (unsigned char c : utf8) {
        if (c >= 0x80) {
            allAscii = false;
            break;
        }
    }
    if (allAscii) {
        std::string out(utf8.size(), '\0');
        for (size_t i = 0; i < utf8.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(utf8[i]);
            out[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c);
        }
        return out;
    }
    scratchW.clear();
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return std::string(utf8);
    scratchW.resize(static_cast<size_t>(n));
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), scratchW.data(), n);
    for (auto& ch : scratchW) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return WideToUtf8Local(scratchW);
}

inline unsigned char AsciiLowerByte(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

inline bool ContainsAsciiCI(std::string_view hay, std::string_view needleLower) {
    if (needleLower.empty()) return true;
    if (needleLower.size() > hay.size()) return false;
    const size_t limit = hay.size() - needleLower.size();
    const unsigned char first = static_cast<unsigned char>(needleLower[0]);
    for (size_t i = 0; i <= limit; ++i) {
        if (AsciiLowerByte(static_cast<unsigned char>(hay[i])) != first) continue;
        bool ok = true;
        for (size_t j = 1; j < needleLower.size(); ++j) {
            if (AsciiLowerByte(static_cast<unsigned char>(hay[i + j])) !=
                static_cast<unsigned char>(needleLower[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

inline bool EqualsAsciiCI(std::string_view a, std::string_view bLower) {
    if (a.size() != bLower.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLowerByte(static_cast<unsigned char>(a[i])) != static_cast<unsigned char>(bLower[i])) {
            return false;
        }
    }
    return true;
}

inline bool StartsWithAsciiCI(std::string_view a, std::string_view prefixLower) {
    if (prefixLower.size() > a.size()) return false;
    for (size_t i = 0; i < prefixLower.size(); ++i) {
        if (AsciiLowerByte(static_cast<unsigned char>(a[i])) != static_cast<unsigned char>(prefixLower[i])) {
            return false;
        }
    }
    return true;
}

inline bool IsAllAscii(std::string_view sv) {
    for (unsigned char c : sv) {
        if (c >= 0x80) return false;
    }
    return true;
}

inline bool EndsWithCI(std::string_view name, std::string_view extLower) {
    if (extLower.size() > name.size()) return false;
    const size_t start = name.size() - extLower.size();
    for (size_t i = 0; i < extLower.size(); ++i) {
        if (AsciiLowerByte(static_cast<unsigned char>(name[start + i])) !=
            static_cast<unsigned char>(extLower[i])) {
            return false;
        }
    }
    return true;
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

struct QueryToken {
    std::string utf8Lower;
    std::wstring wideLower;
    bool isAscii = true;
};

std::vector<QueryToken> SplitTokens(const std::wstring& q) {
    std::vector<QueryToken> tokens;
    std::wstring cur;
    auto pushTok = [&]() {
        if (cur.empty()) return;
        std::wstring lo = ToLowerW(cur);
        std::string u8 = WideToUtf8Local(lo);
        const bool ascii = IsAllAscii(u8);
        tokens.push_back({std::move(u8), std::move(lo), ascii});
        cur.clear();
    };
    for (wchar_t ch : q) {
        if (std::iswspace(ch)) {
            pushTok();
        } else {
            cur.push_back(ch);
        }
    }
    pushTok();
    return tokens;
}

wchar_t DriveLetterOf(const std::wstring& path) {
    if (path.size() >= 2 && path[1] == L':') {
        return static_cast<wchar_t>(std::towupper(path[0]));
    }
    return 0;
}

uint8_t MakeFlags(bool isDir, uint8_t priority) {
    return static_cast<uint8_t>((isDir ? 1u : 0u) | ((priority & 0x03u) << 2));
}

} // namespace

FileIndex& FileIndex::Instance() {
    static FileIndex inst;
    return inst;
}

FileIndex::~FileIndex() {
    Stop();
}

uint64_t FileIndex::HashPathLower(const std::wstring& pathLower) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : pathLower) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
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
        nameLower == L"tmp" ||
        nameLower == L".nuget" ||
        nameLower == L".cargo" ||
        nameLower == L".gradle" ||
        nameLower == L".m2" ||
        nameLower == L".npm" ||
        nameLower == L".pnpm-store" ||
        nameLower == L".yarn" ||
        nameLower == L".venv" ||
        nameLower == L"venv" ||
        nameLower == L"site-packages" ||
        nameLower == L".next" ||
        nameLower == L".nuxt" ||
        nameLower == L".idea" ||
        nameLower == L".vscode" ||
        nameLower == L"packages" ||
        nameLower == L"obj" ||
        nameLower == L"gpucache" ||
        nameLower == L"code cache" ||
        nameLower == L"shader_cache" ||
        nameLower == L"crashdumps") {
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
            if (ShouldSkipDir(segLo, skipAppData)) return true;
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
        nodes_.shrink_to_fit();
        namePool_.clear();
        namePool_.shrink_to_fit();
        dirHashToIdx_.clear();
        activeCount_.store(0, std::memory_order_relaxed);
    }
    HeapCompact(GetProcessHeap(), 0);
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

std::wstring FileIndex::NodeNameWideLocked(const Node& nd) const {
    if (nd.nameLen == 0 || static_cast<size_t>(nd.nameOff) + nd.nameLen > namePool_.size()) {
        return {};
    }
    return Utf8ViewToWide(std::string_view(namePool_.data() + nd.nameOff, nd.nameLen));
}

int32_t FileIndex::FindDirByPathLowerLocked(const std::wstring& dirPathLower) const {
    const uint64_t h = HashPathLower(dirPathLower);
    auto range = dirHashToIdx_.equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
        const int32_t idx = it->second;
        if (idx < 0 || static_cast<size_t>(idx) >= nodes_.size()) continue;
        if (!nodes_[static_cast<size_t>(idx)].IsDir()) continue;
        const std::wstring rebuilt = ToLowerW(TrimTrailingSlashes(ReconstructPathLocked(idx)));
        if (rebuilt == dirPathLower) {
            return idx;
        }
    }
    return -1;
}

void FileIndex::InsertDirHashLocked(const std::wstring& dirPathLower, int32_t nodeIdx) {
    const uint64_t h = HashPathLower(dirPathLower);
    auto range = dirHashToIdx_.equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == nodeIdx) return;
    }
    dirHashToIdx_.emplace(h, nodeIdx);
}

bool FileIndex::AppendNodeLocked(
    std::vector<Node>& targetNodes,
    std::string& targetPool,
    int32_t parentIdx,
    const std::wstring& name,
    bool isDir,
    uint8_t priority) {
    const std::string utf8 = WideToUtf8Local(name);
    if (utf8.size() > std::numeric_limits<uint16_t>::max()) return false;
    if (targetPool.size() + utf8.size() > std::numeric_limits<uint32_t>::max()) return false;
    const uint32_t off = static_cast<uint32_t>(targetPool.size());
    targetPool.append(utf8);
    Node nd;
    nd.parentIdx = parentIdx;
    nd.nameOff = off;
    nd.nameLen = static_cast<uint16_t>(utf8.size());
    nd.flags = MakeFlags(isDir, priority);
    targetNodes.push_back(nd);
    return true;
}

int32_t FileIndex::EnsureDirNodeLocked(const std::wstring& rawDirPath, uint8_t priority) {
    const std::wstring dirPath = TrimTrailingSlashes(rawDirPath);
    if (dirPath.empty()) return -1;
    const std::wstring dirLo = ToLowerW(dirPath);
    const int32_t existing = FindDirByPathLowerLocked(dirLo);
    if (existing >= 0) {
        Node& nd = nodes_[static_cast<size_t>(existing)];
        if (nd.IsDeleted()) {
            nd.SetDeleted(false);
            if (nd.parentIdx >= 0) {
                activeCount_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return existing;
    }

    if (nodes_.size() >= kMaxNodes) return -1;

    // Drive root like "C:"
    if (dirPath.size() == 2 && dirPath[1] == L':') {
        const int32_t idx = static_cast<int32_t>(nodes_.size());
        if (!AppendNodeLocked(nodes_, namePool_, -1, dirPath, true, priority)) return -1;
        InsertDirHashLocked(dirLo, idx);
        return idx;
    }

    std::wstring baseName;
    const std::wstring parentPath = SplitParent(dirPath, baseName);
    if (parentPath.empty()) {
        const int32_t idx = static_cast<int32_t>(nodes_.size());
        if (!AppendNodeLocked(nodes_, namePool_, -1, dirPath, true, priority)) return -1;
        InsertDirHashLocked(dirLo, idx);
        return idx;
    }

    const int32_t parentIdx = EnsureDirNodeLocked(parentPath, priority);
    if (parentIdx < 0 || nodes_.size() >= kMaxNodes) return -1;

    const int32_t idx = static_cast<int32_t>(nodes_.size());
    if (!AppendNodeLocked(nodes_, namePool_, parentIdx, baseName, true, priority)) return -1;
    InsertDirHashLocked(dirLo, idx);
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
        rootIdx = EnsureDirNodeLocked(root, priority);
        if (rootIdx < 0) return;
    }

    std::queue<PendingDir> bfs;
    bfs.push({root, rootIdx, 0, priority});

    struct BatchItem {
        int32_t parentIdx;
        std::wstring name;
        bool isDir;
        uint8_t priority;
    };
    struct BatchDirRef {
        int32_t localIdx;
        std::wstring pathLower;
    };
    std::vector<BatchItem> batch;
    std::vector<BatchDirRef> batchDirs;
    std::vector<PendingDir> newDirs;
    batch.reserve(512);
    batchDirs.reserve(64);
    newDirs.reserve(64);

    auto flushBatch = [&]() {
        if (batch.empty()) return;
        std::unique_lock lock(mutex_);
        if (nodes_.size() >= kMaxNodes) {
            batch.clear();
            batchDirs.clear();
            newDirs.clear();
            return;
        }
        const int32_t base = static_cast<int32_t>(nodes_.size());
        const size_t canAdd = (std::min)(batch.size(), kMaxNodes - nodes_.size());
        size_t added = 0;
        std::vector<int32_t> localToGlobal(canAdd, -1);
        for (size_t i = 0; i < canAdd; ++i) {
            const int32_t gIdx = static_cast<int32_t>(nodes_.size());
            if (AppendNodeLocked(nodes_, namePool_, batch[i].parentIdx, batch[i].name, batch[i].isDir, batch[i].priority)) {
                localToGlobal[i] = gIdx;
                ++added;
            }
        }
        activeCount_.fetch_add(added, std::memory_order_relaxed);
        for (const auto& bd : batchDirs) {
            if (bd.localIdx >= 0 && static_cast<size_t>(bd.localIdx) < canAdd && localToGlobal[static_cast<size_t>(bd.localIdx)] >= 0) {
                InsertDirHashLocked(bd.pathLower, localToGlobal[static_cast<size_t>(bd.localIdx)]);
            }
        }
        for (auto& pd : newDirs) {
            if (pd.nodeIdx >= 0 && static_cast<size_t>(pd.nodeIdx) < canAdd && localToGlobal[static_cast<size_t>(pd.nodeIdx)] >= 0) {
                pd.nodeIdx = localToGlobal[static_cast<size_t>(pd.nodeIdx)];
                bfs.push(std::move(pd));
            }
        }
        (void)base;
        batch.clear();
        batchDirs.clear();
        newDirs.clear();
    };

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
            batch.push_back({cur.nodeIdx, std::move(fname), isDir, cur.priority});

            if (isDir) {
                batchDirs.push_back({localIdx, std::move(fullChildLo)});
                if (!isReparse && cur.depth + 1 < maxDepth) {
                    newDirs.push_back({std::move(fullChildPath), localIdx, cur.depth + 1, cur.priority});
                }
            }

            if (batch.size() >= 512) {
                flushBatch();
            }
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
        if (!batch.empty()) {
            flushBatch();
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
            const int32_t existing = FindDirByPathLowerLocked(normLo);
            if (existing >= 0) {
                Node& nd = nodes_[static_cast<size_t>(existing)];
                if (nd.IsDeleted()) {
                    nd.SetDeleted(false);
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

        if (!isDir) {
            const std::string baseUtf8Lo = WideToUtf8Local(baseLo);
            std::wstring scratch;
            for (auto& nd : nodes_) {
                if (nd.parentIdx != parentIdx || nd.IsDir()) continue;
                const std::string_view sv(namePool_.data() + nd.nameOff, nd.nameLen);
                bool eq = IsAllAscii(sv) && IsAllAscii(baseUtf8Lo)
                    ? EqualsAsciiCI(sv, baseUtf8Lo)
                    : (ToLowerAsciiOrUtf8(sv, scratch) == baseUtf8Lo);
                if (eq) {
                    if (nd.IsDeleted()) {
                        nd.SetDeleted(false);
                        activeCount_.fetch_add(1, std::memory_order_relaxed);
                    }
                    return;
                }
            }
        }

        const int32_t newIdx = static_cast<int32_t>(nodes_.size());
        if (!AppendNodeLocked(nodes_, namePool_, parentIdx, baseName, isDir, priority)) return;
        activeCount_.fetch_add(1, std::memory_order_relaxed);
        if (isDir) {
            InsertDirHashLocked(normLo, newIdx);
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
    const int32_t targetDirIdx = FindDirByPathLowerLocked(normLo);
    if (targetDirIdx >= 0) {
        std::unordered_set<int32_t> deletedDirs;
        deletedDirs.insert(targetDirIdx);
        // Expand deletedDirs iteratively along parentIdx until stable.
        bool added = true;
        while (added) {
            added = false;
            for (size_t i = 0; i < nodes_.size(); ++i) {
                Node& nd = nodes_[i];
                if (nd.IsDeleted() || !nd.IsDir()) continue;
                if (deletedDirs.count(nd.parentIdx) && deletedDirs.insert(static_cast<int32_t>(i)).second) {
                    added = true;
                }
            }
        }
        size_t removed = 0;
        for (size_t i = 0; i < nodes_.size(); ++i) {
            Node& nd = nodes_[i];
            if (nd.IsDeleted()) continue;
            if (deletedDirs.count(static_cast<int32_t>(i)) || deletedDirs.count(nd.parentIdx)) {
                nd.SetDeleted(true);
                if (nd.parentIdx >= 0) ++removed;
            }
        }
        for (auto it = dirHashToIdx_.begin(); it != dirHashToIdx_.end();) {
            if (deletedDirs.count(it->second)) {
                it = dirHashToIdx_.erase(it);
            } else {
                ++it;
            }
        }
        if (removed > 0) {
            size_t cur = activeCount_.load(std::memory_order_relaxed);
            activeCount_.store(removed >= cur ? 0 : (cur - removed), std::memory_order_relaxed);
        }
        return;
    }

    const int32_t pIdx = FindDirByPathLowerLocked(parentLo);
    if (pIdx < 0) return;
    const std::string baseUtf8Lo = WideToUtf8Local(baseLo);
    std::wstring scratch;
    for (auto& nd : nodes_) {
        if (nd.IsDeleted() || nd.parentIdx != pIdx) continue;
        const std::string_view sv(namePool_.data() + nd.nameOff, nd.nameLen);
        bool eq = IsAllAscii(sv) && IsAllAscii(baseUtf8Lo)
            ? EqualsAsciiCI(sv, baseUtf8Lo)
            : (ToLowerAsciiOrUtf8(sv, scratch) == baseUtf8Lo);
        if (eq) {
            nd.SetDeleted(true);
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

    std::vector<BYTE> buffer(16 * 1024);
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

    {
        std::unique_lock lock(mutex_);
        nodes_.shrink_to_fit();
        namePool_.shrink_to_fit();
    }
    HeapCompact(GetProcessHeap(), 0);

    scanning_.store(false, std::memory_order_relaxed);
    if (!stopRequested_.load(std::memory_order_relaxed)) {
        StartWatchers();
    }
}

std::wstring FileIndex::ReconstructPathLocked(int32_t idx) const {
    if (idx < 0 || static_cast<size_t>(idx) >= nodes_.size()) return {};
    std::vector<std::string_view> parts;
    parts.reserve(12);
    int32_t cur = idx;
    int guard = 0;
    while (cur >= 0 && static_cast<size_t>(cur) < nodes_.size() && guard++ < 64) {
        const Node& nd = nodes_[static_cast<size_t>(cur)];
        if (static_cast<size_t>(nd.nameOff) + nd.nameLen <= namePool_.size()) {
            parts.emplace_back(namePool_.data() + nd.nameOff, nd.nameLen);
        }
        cur = nd.parentIdx;
    }
    if (parts.empty()) return {};
    std::string combined;
    size_t totalLen = parts.size();
    for (const auto& p : parts) totalLen += p.size();
    combined.reserve(totalLen);
    combined.append(parts.back());
    for (int i = static_cast<int>(parts.size()) - 2; i >= 0; --i) {
        if (!combined.empty() && combined.back() != '\\') combined.push_back('\\');
        combined.append(parts[static_cast<size_t>(i)]);
    }
    return Utf8ViewToWide(combined);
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

    std::wstring lowerScratch;
    std::string lowerUtf8Scratch;
    std::shared_lock lock(mutex_);
    const size_t n = nodes_.size();
    for (size_t i = 0; i < n; ++i) {
        const Node& node = nodes_[i];
        if (node.IsDeleted() || node.parentIdx < 0) continue;
        if (static_cast<size_t>(node.nameOff) + node.nameLen > namePool_.size()) continue;
        const std::string_view nameView(namePool_.data() + node.nameOff, node.nameLen);
        const bool nodeAscii = IsAllAscii(nameView);

        bool allMatch = true;
        bool needLowerUtf8 = false;
        for (const auto& tk : tokens) {
            if (nodeAscii && tk.isAscii) {
                if (!ContainsAsciiCI(nameView, tk.utf8Lower)) {
                    allMatch = false;
                    break;
                }
            } else {
                needLowerUtf8 = true;
                break;
            }
        }
        if (!allMatch) continue;

        if (needLowerUtf8) {
            lowerUtf8Scratch = ToLowerAsciiOrUtf8(nameView, lowerScratch);
            for (const auto& tk : tokens) {
                if (lowerUtf8Scratch.find(tk.utf8Lower) == std::string::npos) {
                    allMatch = false;
                    break;
                }
            }
            if (!allMatch) continue;
        }

        int score = 60;
        const QueryToken& firstTk = tokens[0];
        if (nodeAscii && firstTk.isAscii) {
            if (EqualsAsciiCI(nameView, firstTk.utf8Lower)) {
                score = 100;
            } else if (StartsWithAsciiCI(nameView, firstTk.utf8Lower)) {
                score = 84;
            } else if (node.IsDir() && ContainsAsciiCI(nameView, firstTk.utf8Lower)) {
                score = 70;
            }
        } else {
            if (lowerUtf8Scratch == firstTk.utf8Lower) {
                score = 100;
            } else if (lowerUtf8Scratch.rfind(firstTk.utf8Lower, 0) == 0) {
                score = 84;
            } else if (node.IsDir() && lowerUtf8Scratch.find(firstTk.utf8Lower) != std::string::npos) {
                score = 70;
            }
        }

        score += static_cast<int>(node.Priority()) * 6;
        if (node.IsDir()) {
            score += 6;
        } else if (nameView.find('.') != std::string_view::npos) {
            if (EndsWithCI(nameView, ".lnk") || EndsWithCI(nameView, ".url")) {
                score += 18;
            } else if (EndsWithCI(nameView, ".exe")) {
                score += 10;
            } else if (EndsWithCI(nameView, ".dll") || EndsWithCI(nameView, ".sys") || EndsWithCI(nameView, ".dat") ||
                       EndsWithCI(nameView, ".db") || EndsWithCI(nameView, ".tmp") || EndsWithCI(nameView, ".log") ||
                       EndsWithCI(nameView, ".obj") || EndsWithCI(nameView, ".pdb") || EndsWithCI(nameView, ".pak") ||
                       EndsWithCI(nameView, ".bin") || EndsWithCI(nameView, ".cache") || EndsWithCI(nameView, ".manifest") ||
                       EndsWithCI(nameView, ".mui") || EndsWithCI(nameView, ".cat") || EndsWithCI(nameView, ".tlb") ||
                       EndsWithCI(nameView, ".lib") || EndsWithCI(nameView, ".exp") || EndsWithCI(nameView, ".node") ||
                       EndsWithCI(nameView, ".asar")) {
                score -= 25;
            }
        }
        if (nameView.size() <= 24) score += 3;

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
        out.push_back({NodeNameWideLocked(nd), std::move(full), nd.IsDir(), cands[k].score});
    }
    return out;
}

} // namespace dg
