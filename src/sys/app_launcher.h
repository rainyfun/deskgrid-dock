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

struct DockItemTarget {
    std::string id;
    std::wstring launchPath;
    std::wstring resolvedExePath;
    std::wstring exeBaseNameLower;
};

struct RunningEntry {
    RunningStatus status = RunningStatus::None;
    HWND hwnd = nullptr;
    bool isForeground = false;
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

    static void OpenFileLocation(const DockItemTarget& target);
    static void OpenRecycleBin();
    static void EmptyRecycleBin(HWND owner);
    static void EmptyRecycleBinSilent(HWND owner);

    static bool IsForegroundFullscreen(HWND dockHwnd);
};

} // namespace dg
