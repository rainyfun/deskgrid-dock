#include "sys/app_launcher.h"
#include "sys/icon_loader.h"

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
        } else if (!t.exeBaseNameLower.empty() && baseLower == t.exeBaseNameLower) {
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
        auto it = ctx->map->find(t.id);
        if (it == ctx->map->end()) {
            RunningEntry entry;
            entry.hwnd = hwnd;
            entry.status = minimized ? RunningStatus::Minimized : RunningStatus::Running;
            entry.isForeground = isFg;
            (*ctx->map)[t.id] = entry;
        } else {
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

bool AppLauncher::IsForegroundFullscreen(HWND dockHwnd) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == dockHwnd) return false;

    wchar_t cls[128]{};
    if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            return false;
        }
    }

    // Maximized window with a caption bar is NOT exclusive fullscreen.
    const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    if (IsZoomed(fg) && (style & WS_CAPTION) == WS_CAPTION) {
        return false;
    }

    RECT wr{};
    if (!GetWindowRect(fg, &wr)) return false;

    HMONITOR mon = MonitorFromWindow(dockHwnd ? dockHwnd : fg, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    const RECT& mr = mi.rcMonitor;
    return wr.left <= mr.left + 1 &&
           wr.top <= mr.top + 1 &&
           wr.right >= mr.right - 1 &&
           wr.bottom >= mr.bottom - 1;
}

} // namespace dg
