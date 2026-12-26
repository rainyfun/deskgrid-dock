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

std::wstring TrimTrailingSlashes(std::wstring s) {
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    if (s.size() == 3 && s[1] == L':' && s[2] == L'\\') {
        s.pop_back(); // "C:\" -> "C:" so joining with '\' yields "C:\Foo"
    }
    return s;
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

} // namespace

FileIndex& FileIndex::Instance() {
    static FileIndex inst;
    return inst;
}

FileIndex::~FileIndex() {
    Stop();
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

void FileIndex::StartBackgroundScan() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        return;
    }
    stopRequested_.store(false, std::memory_order_relaxed);
    scanning_.store(true, std::memory_order_relaxed);
    worker_ = std::thread([this]() { ScanThreadProc(); });
}

void FileIndex::Stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
    scanning_.store(false, std::memory_order_relaxed);
    started_.store(false, std::memory_order_relaxed);
}

size_t FileIndex::IndexedCount() const {
    std::shared_lock lock(mutex_);
    return nodes_.size();
}

void FileIndex::ScanRootTree(const std::wstring& rawRoot, int maxDepth, uint8_t priority, bool skipAppData) {
    if (rawRoot.empty() || stopRequested_.load(std::memory_order_relaxed)) return;
    const std::wstring root = TrimTrailingSlashes(rawRoot);
    const DWORD attrs = GetFileAttributesW((root.size() == 2 && root[1] == L':') ? (root + L"\\").c_str() : root.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return;

    int32_t rootIdx = -1;
    {
        std::unique_lock lock(mutex_);
        if (nodes_.size() >= kMaxNodes) return;
        rootIdx = static_cast<int32_t>(nodes_.size());
        nodes_.push_back({-1, root, ToLowerW(root), true, priority});
    }

    std::queue<PendingDir> bfs;
    bfs.push({root, rootIdx, 0, priority});

    std::vector<Node> batch;
    batch.reserve(512);

    auto flushBatch = [&](std::vector<PendingDir>* pendingDirs) {
        if (batch.empty()) return;
        std::unique_lock lock(mutex_);
        if (nodes_.size() >= kMaxNodes) {
            batch.clear();
            if (pendingDirs) pendingDirs->clear();
            return;
        }
        const int32_t base = static_cast<int32_t>(nodes_.size());
        const size_t canAdd = (std::min)(batch.size(), kMaxNodes - nodes_.size());
        nodes_.insert(nodes_.end(),
                      std::make_move_iterator(batch.begin()),
                      std::make_move_iterator(batch.begin() + static_cast<ptrdiff_t>(canAdd)));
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

            const int32_t localIdx = static_cast<int32_t>(batch.size());
            batch.push_back({cur.nodeIdx, std::move(fname), std::move(fnameLo), isDir, cur.priority});

            if (isDir && !isReparse && cur.depth + 1 < maxDepth) {
                newDirs.push_back({cur.path + L"\\" + batch.back().name, localIdx, cur.depth + 1, cur.priority});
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
        ScanRootTree(r, 6, 2, true);
    }

    // Phase 2: All fixed drives (BFS order surfaces top/mid-level folders & files fast!)
    if (!stopRequested_.load(std::memory_order_relaxed)) {
        wchar_t winDir[MAX_PATH]{};
        GetWindowsDirectoryW(winDir, MAX_PATH);
        const wchar_t sysDrive = (winDir[0] ? static_cast<wchar_t>(std::towupper(winDir[0])) : L'C');

        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26 && !stopRequested_.load(std::memory_order_relaxed); ++i) {
            if ((mask & (1u << i)) == 0) continue;
            const wchar_t letter = static_cast<wchar_t>(L'A' + i);
            wchar_t rootBuf[4] = {letter, L':', L'\\', L'\0'};
            if (GetDriveTypeW(rootBuf) != DRIVE_FIXED) continue;
            if (letter == sysDrive) {
                const std::wstring userProf = GetKnownFolderW(FOLDERID_Profile);
                if (!userProf.empty()) ScanRootTree(userProf, 4, 1, true);
                ScanRootTree(GetKnownFolderW(FOLDERID_ProgramFiles), 2, 0, false);
                ScanRootTree(GetKnownFolderW(FOLDERID_ProgramFilesX86), 2, 0, false);
            } else {
                ScanRootTree(rootBuf, 5, 1, true);
            }
        }
    }

    scanning_.store(false, std::memory_order_relaxed);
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
        if (node.parentIdx < 0) continue; // skip synthetic root entry duplicates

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
        // Prefer shorter, cleaner names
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
