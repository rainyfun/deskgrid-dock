#pragma once

#include <Windows.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace dg {

enum class RunningStatus {
    None,
    Running,
    Minimized,
};

enum class ForegroundHideMode {
    Normal,         // Desktop or fixed-size/normal window -> show Dock & MenuBar
    Maximized,      // Maximized window on Dock monitor -> hide Dock, keep MenuBar
    TrueFullscreen, // Exclusive/borderless fullscreen covering full monitor -> hide Dock & MenuBar
    SelfWindow,     // DeskGrid's own window is foreground -> keep prior state (no flicker)
};

struct DockItemTarget {
    std::string id;
    std::wstring launchPath;
    std::wstring resolvedExePath;
    std::wstring exeBaseNameLower;
};

struct AppWindowInfo {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring title;
    bool minimized = false;
    bool isForeground = false;
    bool isTrayOnly = false;
    HWND trayOwnerHwnd = nullptr;
    UINT trayUid = 0;
    UINT trayCallbackMsg = 0;
    UINT trayVersion = 0;
    HICON hIcon = nullptr;
    std::wstring customAlias;
    int slotOrderIndex = 0;
};

struct RunningEntry {
    RunningStatus status = RunningStatus::None;
    HWND hwnd = nullptr;
    bool isForeground = false;
    std::vector<AppWindowInfo> windows;
};

class AppLauncher {
public:
    static std::wstring Utf8ToWide(const std::string& utf8);
    static std::string WideToUtf8(const std::wstring& wide);
    static std::wstring LowerBaseName(const std::wstring& path);

    static std::unordered_map<std::string, RunningEntry> RefreshRunningMap(
        const std::vector<DockItemTarget>& targets,
        DWORD selfPid);

    static void ActivateOrLaunchItem(
        const DockItemTarget& target,
        const RunningEntry* running);
    static void LaunchNewInstance(const DockItemTarget& target);
    static void FocusWindow(HWND hwnd);
    static void CloseWindowGracefully(HWND hwnd);

    static void OpenFileLocation(const DockItemTarget& target);
    static void OpenRecycleBin();
    static void EmptyRecycleBin(HWND owner);
    static void EmptyRecycleBinSilent(HWND owner);
    static bool MoveFilesToRecycleBin(HWND owner, const std::vector<std::wstring>& paths);

    static ForegroundHideMode QueryForegroundHideMode(HWND dockHwnd);
    static bool IsForegroundFullscreen(HWND dockHwnd);
    static int PushDesktopIconsOutOfRect(const RECT& forbiddenScreenRect);
    static void KeepForegroundWindowAboveDock(HWND dockHwnd, const RECT& dockShelfScreenRect);
};

} // namespace dg
