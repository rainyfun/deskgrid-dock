#include "sys/app_launcher.h"
#include "sys/icon_loader.h"

#include <CommCtrl.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cwctype>

namespace dg {

namespace {

std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

bool IsAppCandidateWindow(HWND hwnd, DWORD selfPid) {
    if (!IsWindowVisible(hwnd)) return false;
    if (IsWindowCloaked(hwnd)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == selfPid) return false;

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return false;
    if ((exStyle & WS_EX_NOACTIVATE) && !(exStyle & WS_EX_APPWINDOW)) return false;

    // Exclude owned helper popups unless explicitly marked as WS_EX_APPWINDOW.
    if (GetWindow(hwnd, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) {
        return false;
    }

    const int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) return false;

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    if (!IsIconic(hwnd) && (rc.right - rc.left < 60 || rc.bottom - rc.top < 40)) {
        return false;
    }

    return true;
}

std::wstring QueryProcessExePath(DWORD pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD size = static_cast<DWORD>(std::size(buf));
    std::wstring out;
    if (QueryFullProcessImageNameW(hProc, 0, buf, &size) && size > 0) {
        out.assign(buf, size);
    }
    CloseHandle(hProc);
    return out;
}

void ForceForeground(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    }
    HWND fg = GetForegroundWindow();
    const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD targetTid = GetWindowThreadProcessId(hwnd, nullptr);
    const DWORD curTid = GetCurrentThreadId();

    bool attachedFg = false;
    bool attachedTarget = false;
    if (fgTid && fgTid != curTid) {
        attachedFg = (AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
    }
    if (targetTid && targetTid != curTid && targetTid != fgTid) {
        attachedTarget = (AttachThreadInput(curTid, targetTid, TRUE) != FALSE);
    }

    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);

    if (attachedTarget) AttachThreadInput(curTid, targetTid, FALSE);
    if (attachedFg) AttachThreadInput(curTid, fgTid, FALSE);
}

struct EnumCtx {
    DWORD selfPid = 0;
    HWND fgHwnd = nullptr;
    const std::vector<DockItemTarget>* targets = nullptr;
    std::unordered_map<std::string, RunningEntry>* map = nullptr;
};

BOOL CALLBACK EnumAppWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lParam);
    if (!IsAppCandidateWindow(hwnd, ctx->selfPid)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    const std::wstring exePath = QueryProcessExePath(pid);
    if (exePath.empty()) return TRUE;

    const std::wstring exeLower = ToLowerW(exePath);
    const std::wstring baseLower = AppLauncher::LowerBaseName(exePath);

    // Skip Shell / explorer false positives for "此电脑" (fast open/close).
    const bool isExplorer = (baseLower == L"explorer.exe");

    for (const auto& t : *ctx->targets) {
        if (t.id == "explorer" || t.id == "__trash__") continue;
        if (isExplorer) continue;

        bool matched = false;
        if (!t.resolvedExePath.empty() && _wcsicmp(exeLower.c_str(), t.resolvedExePath.c_str()) == 0) {
            matched = true;
        } else if (!t.exeBaseNameLower.empty() &&
                   (baseLower == t.exeBaseNameLower ||
                    (t.exeBaseNameLower == L"qq.exe" && baseLower == L"qqex.exe"))) {
            // Avoid matching generic launcher helpers like rundll32/cmd/powershell unless exact path matches.
            if (t.exeBaseNameLower != L"cmd.exe" &&
                t.exeBaseNameLower != L"powershell.exe" &&
                t.exeBaseNameLower != L"rundll32.exe") {
                matched = true;
            }
        }
        if (!matched) continue;

        const bool minimized = (IsIconic(hwnd) != FALSE);
        const bool isFg = (hwnd == ctx->fgHwnd);
        wchar_t titleBuf[256]{};
        int tLen = GetWindowTextW(hwnd, titleBuf, static_cast<int>(std::size(titleBuf)));
        std::wstring title = (tLen > 0) ? std::wstring(titleBuf, static_cast<size_t>(tLen)) : L"";
        while (!title.empty() && std::iswspace(title.front())) title.erase(title.begin());
        while (!title.empty() && std::iswspace(title.back())) title.pop_back();
        if (title.empty()) title = baseLower;

        HICON smallIcon = nullptr;
        DWORD_PTR iconRes = 0;
        if (SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 30, &iconRes) && iconRes) {
            smallIcon = reinterpret_cast<HICON>(iconRes);
        }
        if (!smallIcon && SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL, 0, SMTO_ABORTIFHUNG, 30, &iconRes) && iconRes) {
            smallIcon = reinterpret_cast<HICON>(iconRes);
        }
        if (!smallIcon) {
            smallIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
        }

        AppWindowInfo wInfo;
        wInfo.hwnd = hwnd;
        wInfo.pid = pid;
        wInfo.title = std::move(title);
        wInfo.minimized = minimized;
        wInfo.isForeground = isFg;
        wInfo.hIcon = smallIcon;

        auto it = ctx->map->find(t.id);
        if (it == ctx->map->end()) {
            RunningEntry entry;
            entry.hwnd = hwnd;
            entry.status = minimized ? RunningStatus::Minimized : RunningStatus::Running;
            entry.isForeground = isFg;
            entry.windows.push_back(std::move(wInfo));
            (*ctx->map)[t.id] = std::move(entry);
        } else {
            it->second.windows.push_back(std::move(wInfo));
            // Prefer foreground or non-minimized window as the primary target.
            if (isFg || (it->second.status == RunningStatus::Minimized && !minimized)) {
                it->second.hwnd = hwnd;
                it->second.status = minimized ? RunningStatus::Minimized : RunningStatus::Running;
                it->second.isForeground = isFg;
            }
        }
    }
    return TRUE;
}

} // namespace

std::wstring AppLauncher::Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string AppLauncher::WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring AppLauncher::LowerBaseName(const std::wstring& path) {
    if (path.empty()) return {};
    const size_t pos = path.find_last_of(L"\\/");
    std::wstring base = (pos == std::wstring::npos) ? path : path.substr(pos + 1);
    return ToLowerW(std::move(base));
}

std::unordered_map<std::string, RunningEntry> AppLauncher::RefreshRunningMap(
    const std::vector<DockItemTarget>& targets,
    DWORD selfPid) {
    std::unordered_map<std::string, RunningEntry> map;
    EnumCtx ctx;
    ctx.selfPid = selfPid;
    ctx.fgHwnd = GetForegroundWindow();
    ctx.targets = &targets;
    ctx.map = &map;
    EnumWindows(&EnumAppWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    for (auto& [id, entry] : map) {
        (void)id;
        std::sort(entry.windows.begin(), entry.windows.end(),
                  [](const AppWindowInfo& a, const AppWindowInfo& b) {
                      return reinterpret_cast<uintptr_t>(a.hwnd) < reinterpret_cast<uintptr_t>(b.hwnd);
                  });
    }
    return map;
}

void AppLauncher::ActivateOrLaunchItem(const DockItemTarget& target, const RunningEntry* running) {
    if (target.id == "explorer") {
        ShellExecuteW(nullptr, L"open", L"explorer.exe", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", nullptr, SW_SHOWNORMAL);
        return;
    }

    if (running && running->hwnd && IsWindow(running->hwnd)) {
        if (IsIconic(running->hwnd)) {
            ForceForeground(running->hwnd);
            return;
        }
        if (running->isForeground || GetForegroundWindow() == running->hwnd) {
            ShowWindow(running->hwnd, SW_MINIMIZE);
            return;
        }
        ForceForeground(running->hwnd);
        return;
    }

    if (!target.launchPath.empty()) {
        ShellExecuteW(nullptr, L"open", target.launchPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void AppLauncher::LaunchNewInstance(const DockItemTarget& target) {
    if (target.id == "explorer") {
        ShellExecuteW(nullptr, L"open", L"explorer.exe", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", nullptr, SW_SHOWNORMAL);
        return;
    }
    if (!target.launchPath.empty()) {
        ShellExecuteW(nullptr, L"open", target.launchPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void AppLauncher::FocusWindow(HWND hwnd) {
    ForceForeground(hwnd);
}

void AppLauncher::CloseWindowGracefully(HWND hwnd) {
    if (hwnd && IsWindow(hwnd)) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
}

void AppLauncher::OpenFileLocation(const DockItemTarget& target) {
    auto isLnk = [](const std::wstring& s) {
        return s.size() >= 4 && _wcsicmp(s.c_str() + (s.size() - 4), L".lnk") == 0;
    };

    std::wstring realPath;
    if (!target.resolvedExePath.empty() && !isLnk(target.resolvedExePath)) {
        if (GetFileAttributesW(target.resolvedExePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            realPath = target.resolvedExePath;
        }
    }
    if (realPath.empty() && !target.launchPath.empty()) {
        const std::wstring resolved = IconLoader::ResolveShortcutTarget(target.launchPath);
        if (!resolved.empty() && !isLnk(resolved) &&
            GetFileAttributesW(resolved.c_str()) != INVALID_FILE_ATTRIBUTES) {
            realPath = resolved;
        }
    }
    if (realPath.empty()) {
        realPath = !target.resolvedExePath.empty() ? target.resolvedExePath : target.launchPath;
    }
    if (realPath.empty()) return;

    const DWORD attrs = GetFileAttributesW(realPath.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        const std::wstring quotedDir = L"\"" + realPath + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", quotedDir.c_str(), nullptr, SW_SHOWNORMAL);
        return;
    }

    const std::wstring args = L"/select,\"" + realPath + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

void AppLauncher::OpenRecycleBin() {
    ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:RecycleBinFolder", nullptr, SW_SHOWNORMAL);
}

void AppLauncher::EmptyRecycleBin(HWND owner) {
    SHEmptyRecycleBinW(owner, nullptr, 0);
}

void AppLauncher::EmptyRecycleBinSilent(HWND owner) {
    SHEmptyRecycleBinW(owner, nullptr, SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
}

bool AppLauncher::MoveFilesToRecycleBin(HWND owner, const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    std::wstring multiNull;
    for (const auto& p : paths) {
        if (p.empty()) continue;
        multiNull.append(p);
        multiNull.push_back(L'\0');
    }
    if (multiNull.empty()) return false;
    multiNull.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.hwnd = owner;
    op.wFunc = FO_DELETE;
    op.pFrom = multiNull.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

ForegroundHideMode AppLauncher::QueryForegroundHideMode(HWND dockHwnd) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == dockHwnd) return ForegroundHideMode::Normal;

    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == GetCurrentProcessId()) return ForegroundHideMode::SelfWindow;

    if (!IsWindowVisible(fg) || IsIconic(fg)) return ForegroundHideMode::Normal;

    wchar_t cls[128]{};
    if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
            wcscmp(cls, L"TaskListThumbnailWnd") == 0) {
            return ForegroundHideMode::Normal;
        }
    }

    HMONITOR dockMon = MonitorFromWindow(dockHwnd ? dockHwnd : fg, MONITOR_DEFAULTTOPRIMARY);
    HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (fgMon != dockMon) return ForegroundHideMode::Normal;

    RECT wr{};
    if (!GetWindowRect(fg, &wr)) return ForegroundHideMode::Normal;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(dockMon, &mi)) return ForegroundHideMode::Normal;

    const RECT& mr = mi.rcMonitor;
    const RECT& wk = mi.rcWork;
    const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    const bool isCaptionedZoomed = (IsZoomed(fg) && (style & WS_CAPTION) == WS_CAPTION);

    const bool coversFullMonitor =
        wr.left <= mr.left + 1 &&
        wr.top <= mr.top + 1 &&
        wr.right >= mr.right - 1 &&
        wr.bottom >= mr.bottom - 1;
    if (coversFullMonitor && !isCaptionedZoomed) {
        return ForegroundHideMode::TrueFullscreen;
    }

    if (IsZoomed(fg)) {
        return ForegroundHideMode::Maximized;
    }

    const int wkW = (std::max)(1L, wk.right - wk.left);
    const int wkH = (std::max)(1L, wk.bottom - wk.top);
    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;
    if (winW >= static_cast<int>(wkW * 0.96) &&
        winH >= static_cast<int>(wkH * 0.96) &&
        wr.bottom >= wk.bottom - 8) {
        return ForegroundHideMode::Maximized;
    }

    return ForegroundHideMode::Normal;
}

bool AppLauncher::IsForegroundFullscreen(HWND dockHwnd) {
    return QueryForegroundHideMode(dockHwnd) == ForegroundHideMode::TrueFullscreen;
}

namespace {

HWND FindDesktopSysListView() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) {
        HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (defView) {
            HWND lv = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
            if (lv) return lv;
        }
    }
    HWND found = nullptr;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        HWND defView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
        if (defView) {
            HWND lv = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
            if (lv) {
                *reinterpret_cast<HWND*>(lp) = lv;
                return FALSE;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}

} // namespace

int AppLauncher::PushDesktopIconsOutOfRect(const RECT& forbiddenScreenRect) {
    // Never fight the user while dragging a desktop icon.
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return 0;
    if (forbiddenScreenRect.right <= forbiddenScreenRect.left ||
        forbiddenScreenRect.bottom <= forbiddenScreenRect.top) {
        return 0;
    }

    HWND lv = FindDesktopSysListView();
    if (!lv || !IsWindow(lv)) return 0;

    DWORD pid = 0;
    GetWindowThreadProcessId(lv, &pid);
    if (!pid) return 0;

    const int count = static_cast<int>(SendMessageW(lv, LVM_GETITEMCOUNT, 0, 0));
    if (count <= 0 || count > 512) return 0;

    HANDLE hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
    if (!hProc) return 0;

    POINT* remotePt = static_cast<POINT*>(
        VirtualAllocEx(hProc, nullptr, sizeof(POINT), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!remotePt) {
        CloseHandle(hProc);
        return 0;
    }

    const UINT dpi = GetDpiForWindow(lv);
    const float scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const int tileW = static_cast<int>(std::round(76.0f * scale));
    const int tileH = static_cast<int>(std::round(96.0f * scale));
    const int stepX = static_cast<int>(std::round(92.0f * scale));
    const int stepY = static_cast<int>(std::round(104.0f * scale));
    const int pad = static_cast<int>(std::round(10.0f * scale));

    const RECT zone{
        forbiddenScreenRect.left - pad,
        forbiddenScreenRect.top - pad,
        forbiddenScreenRect.right + pad,
        forbiddenScreenRect.bottom + pad
    };

    HMONITOR mon = MonitorFromRect(&forbiddenScreenRect, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    std::vector<POINT> screenPts(static_cast<size_t>(count));
    std::vector<bool> valid(static_cast<size_t>(count), false);
    for (int i = 0; i < count; ++i) {
        SendMessageW(lv, LVM_GETITEMPOSITION, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remotePt));
        POINT clientPt{};
        SIZE_T br = 0;
        if (ReadProcessMemory(hProc, remotePt, &clientPt, sizeof(clientPt), &br) && br == sizeof(clientPt)) {
            POINT sp = clientPt;
            ClientToScreen(lv, &sp);
            screenPts[static_cast<size_t>(i)] = sp;
            valid[static_cast<size_t>(i)] = true;
        }
    }

    auto collidesOther = [&](int selfIdx, int sx, int sy) -> bool {
        const RECT r{sx, sy, sx + tileW, sy + tileH};
        for (int j = 0; j < count; ++j) {
            if (j == selfIdx || !valid[static_cast<size_t>(j)]) continue;
            const POINT& o = screenPts[static_cast<size_t>(j)];
            const RECT orct{o.x, o.y, o.x + tileW - 8, o.y + tileH - 8};
            RECT inter{};
            if (IntersectRect(&inter, &r, &orct)) return true;
        }
        return false;
    };

    int moved = 0;
    for (int i = 0; i < count; ++i) {
        if (!valid[static_cast<size_t>(i)]) continue;
        const POINT sp = screenPts[static_cast<size_t>(i)];
        const RECT iconRc{sp.x, sp.y, sp.x + tileW, sp.y + tileH};
        RECT inter{};
        if (!IntersectRect(&inter, &iconRc, &zone)) continue;

        // Find nearest free slot strictly above the Dock forbidden zone.
        int bestX = sp.x;
        int bestY = (std::max)(static_cast<int>(mi.rcWork.top + 8), static_cast<int>(zone.top - tileH - 8));
        bool foundSlot = false;

        for (int row = 0; row < 12 && !foundSlot; ++row) {
            const int candY = static_cast<int>(zone.top - tileH - 8) - row * stepY;
            if (candY < mi.rcWork.top + 8) break;
            for (int colOffset = 0; colOffset < 16 && !foundSlot; ++colOffset) {
                const int tries[2] = {sp.x + colOffset * stepX, sp.x - colOffset * stepX};
                const int nTries = (colOffset == 0) ? 1 : 2;
                for (int t = 0; t < nTries; ++t) {
                    const int cx = tries[t];
                    if (cx < mi.rcWork.left + 6 || cx + tileW > mi.rcWork.right - 6) continue;
                    if (!collidesOther(i, cx, candY)) {
                        bestX = cx;
                        bestY = candY;
                        foundSlot = true;
                        break;
                    }
                }
            }
        }

        POINT newScreen{bestX, bestY};
        POINT newClient = newScreen;
        ScreenToClient(lv, &newClient);
        SIZE_T bw = 0;
        if (WriteProcessMemory(hProc, remotePt, &newClient, sizeof(newClient), &bw) && bw == sizeof(newClient)) {
            SendMessageW(lv, LVM_SETITEMPOSITION32, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remotePt));
            screenPts[static_cast<size_t>(i)] = newScreen;
            ++moved;
        }
    }

    VirtualFreeEx(hProc, remotePt, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return moved;
}

void AppLauncher::KeepForegroundWindowAboveDock(HWND dockHwnd, const RECT& dockShelfScreenRect) {
    // Never fight the user while dragging/resizing a window.
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    if (dockShelfScreenRect.right <= dockShelfScreenRect.left ||
        dockShelfScreenRect.bottom <= dockShelfScreenRect.top) {
        return;
    }

    HWND fg = GetForegroundWindow();
    if (!fg || fg == dockHwnd) return;

    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == 0 || fgPid == GetCurrentProcessId()) return;

    if (!IsWindowVisible(fg) || IsWindowCloaked(fg) || IsIconic(fg) || IsZoomed(fg)) return;

    const LONG_PTR exStyle = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return;
    if (GetWindow(fg, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) return;

    wchar_t cls[128]{};
    if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
            wcscmp(cls, L"TaskListThumbnailWnd") == 0 ||
            wcscmp(cls, L"#32768") == 0) {
            return;
        }
    }

    HMONITOR dockMon = MonitorFromWindow(dockHwnd ? dockHwnd : fg, MONITOR_DEFAULTTOPRIMARY);
    HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (fgMon != dockMon) return;

    RECT wr{};
    if (!GetWindowRect(fg, &wr)) return;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(dockMon, &mi)) return;

    const LONG winW = wr.right - wr.left;
    const LONG winH = wr.bottom - wr.top;
    if (winW < 240 || winH < 160) return;

    // Only adjust windows that horizontally overlap the Dock shelf.
    if (wr.right <= dockShelfScreenRect.left || wr.left >= dockShelfScreenRect.right) return;

    const LONG safeBottom = dockShelfScreenRect.top - 8;
    const LONG safeTop = mi.rcWork.top + 4;
    if (wr.bottom <= safeBottom + 1) return;

    static HWND s_lastFailedHwnd = nullptr;
    static LONG s_lastFailedBottom = 0;
    if (fg == s_lastFailedHwnd && wr.bottom == s_lastFailedBottom) return;

    const LONG overlap = wr.bottom - safeBottom;
    const bool resizable = (GetWindowLongPtrW(fg, GWL_STYLE) & WS_THICKFRAME) != 0;

    LONG newTop = wr.top;
    LONG newH = winH;
    if (wr.top - overlap >= safeTop) {
        newTop = wr.top - overlap;
        newH = winH;
    } else if (resizable) {
        newTop = (wr.top < safeTop) ? wr.top : safeTop;
        newH = (std::max)(220L, safeBottom - newTop);
    } else {
        newTop = (std::max)(safeTop, safeBottom - winH);
        newH = winH;
    }

    if (newTop == wr.top && newH == winH) {
        s_lastFailedHwnd = fg;
        s_lastFailedBottom = wr.bottom;
        return;
    }

    SetWindowPos(fg, nullptr, wr.left, newTop, winW, newH, SWP_NOZORDER | SWP_NOACTIVATE);

    RECT after{};
    if (GetWindowRect(fg, &after)) {
        if (after.bottom >= wr.bottom - 2) {
            s_lastFailedHwnd = fg;
            s_lastFailedBottom = after.bottom;
        } else if (after.bottom <= safeBottom + 1 && s_lastFailedHwnd == fg) {
            s_lastFailedHwnd = nullptr;
            s_lastFailedBottom = 0;
        }
    }
}

} // namespace dg
