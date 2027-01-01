#include "sys/taskbar_shield.h"

#include <ShlObj.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/logger.h"

namespace dg {

namespace {

constexpr UINT kAbmGetState = 0x00000004;
constexpr UINT kAbmSetState = 0x0000000A;
constexpr LPARAM kAbsAutoHide = 0x00000001;

void SetHwndDwmCloak(HWND hwnd, bool cloak) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const BOOL val = cloak ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &val, sizeof(val));
}

bool IsHwndDwmCloaked(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

// Cloak/uncloak Win11 XAML taskbar island bridge children so acrylic/1px hover line never bleeds through.
void SetWin11TaskbarBridgeCloak(HWND taskbar, bool cloak) {
    if (!taskbar || !IsWindow(taskbar)) return;
    HWND child = nullptr;
    while ((child = FindWindowExW(taskbar, child, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr)) != nullptr) {
        SetHwndDwmCloak(child, cloak);
        ShowWindow(child, cloak ? SW_HIDE : SW_SHOW);
    }
}

std::vector<HWND> CollectTaskbarWindows() {
    std::vector<HWND> list;
    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (primary) list.push_back(primary);

    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        list.push_back(sec);
    }
    return list;
}

UINT GetTaskbarAbmState(HWND primary) {
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = primary;
    return static_cast<UINT>(SHAppBarMessage(kAbmGetState, &abd));
}

void SetTaskbarAbmState(HWND primary, UINT state) {
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = primary;
    abd.lParam = static_cast<LPARAM>(state);
    SHAppBarMessage(kAbmSetState, &abd);
}

} // namespace

TaskbarShield& TaskbarShield::Instance() {
    static TaskbarShield inst;
    return inst;
}

TaskbarShield::~TaskbarShield() {
    if (hidden_ || hasBackup_) {
        Restore();
    }
}

std::wstring TaskbarShield::BackupFilePath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock-native";
        CoTaskMemFree(appData);
    } else {
        dir = std::filesystem::temp_directory_path() / L"deskgrid-dock-native";
    }
    return (dir / L"taskbar-backup.json").wstring();
}

void TaskbarShield::SaveBackup() {
    const std::filesystem::path fp(BackupFilePath());
    std::error_code ec;
    std::filesystem::create_directories(fp.parent_path(), ec);

    nlohmann::json j = {
        {"origAbmState", origAbmState_},
        {"hasOrigPrimaryExStyle", hasOrigPrimaryExStyle_},
        {"origPrimaryExStyle", origPrimaryExStyle_},
        {"origWorkArea", {
            {"left", origWorkArea_.left},
            {"top", origWorkArea_.top},
            {"right", origWorkArea_.right},
            {"bottom", origWorkArea_.bottom},
        }},
        {"monitorRect", {
            {"left", monitorRect_.left},
            {"top", monitorRect_.top},
            {"right", monitorRect_.right},
            {"bottom", monitorRect_.bottom},
        }},
    };

    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        const std::string text = j.dump(2);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
}

bool TaskbarShield::LoadBackup() {
    const std::filesystem::path fp(BackupFilePath());
    std::ifstream in(fp, std::ios::binary);
    if (!in.is_open()) return false;
    try {
        nlohmann::json j;
        in >> j;
        origAbmState_ = j.value("origAbmState", 0u);
        hasOrigPrimaryExStyle_ = j.value("hasOrigPrimaryExStyle", false);
        origPrimaryExStyle_ = j.value("origPrimaryExStyle", 0L);
        if (j.contains("origWorkArea") && j["origWorkArea"].is_object()) {
            const auto& wa = j["origWorkArea"];
            origWorkArea_.left = wa.value("left", 0L);
            origWorkArea_.top = wa.value("top", 0L);
            origWorkArea_.right = wa.value("right", 0L);
            origWorkArea_.bottom = wa.value("bottom", 0L);
        }
        if (j.contains("monitorRect") && j["monitorRect"].is_object()) {
            const auto& mr = j["monitorRect"];
            monitorRect_.left = mr.value("left", 0L);
            monitorRect_.top = mr.value("top", 0L);
            monitorRect_.right = mr.value("right", 0L);
            monitorRect_.bottom = mr.value("bottom", 0L);
        }
        hasBackup_ = true;
        return true;
    } catch (...) {
        return false;
    }
}

void TaskbarShield::DeleteBackup() {
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(BackupFilePath()), ec);
    hasBackup_ = false;
}

void TaskbarShield::RecoverOrphanBackupOnBoot() {
    if (!std::filesystem::exists(std::filesystem::path(BackupFilePath()))) return;
    if (LoadBackup()) {
        Logger::Instance().Warn("Recovering orphaned native taskbar backup from previous run");
        Restore();
    } else {
        DeleteBackup();
    }
}

void TaskbarShield::ForceRestoreIfCloaked() {
    const bool hadBackup = std::filesystem::exists(std::filesystem::path(BackupFilePath()));
    RecoverOrphanBackupOnBoot();

    bool anyCloaked = false;
    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    for (HWND tb : CollectTaskbarWindows()) {
        RECT box{};
        const bool rgnNull = (GetWindowRgnBox(tb, &box) == NULLREGION);
        const LONG ex = GetWindowLongW(tb, GWL_EXSTYLE);
        const bool transparent = (ex & WS_EX_TRANSPARENT) != 0;
        const bool hiddenWin = !IsWindowVisible(tb);
        const bool dwmCloaked = IsHwndDwmCloaked(tb);
        if (rgnNull || transparent || hiddenWin || dwmCloaked) {
            anyCloaked = true;
            UncloakHwnd(tb);
        }
    }
    if (primary && (anyCloaked || hadBackup)) {
        const UINT curState = GetTaskbarAbmState(primary);
        if ((curState & static_cast<UINT>(kAbsAutoHide)) != 0) {
            SetTaskbarAbmState(primary, curState & ~static_cast<UINT>(kAbsAutoHide));
        }
        ShowWindow(primary, SW_SHOW);
        UpdateWindow(primary);
    }
}

void TaskbarShield::CloakHwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(hwnd);
    const LONG curEx = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (origExStyles_.find(key) == origExStyles_.end() && (curEx & WS_EX_TRANSPARENT) == 0) {
        origExStyles_[key] = curEx;
    }

    const LONG wantEx = curEx | WS_EX_LAYERED | WS_EX_TRANSPARENT;
    if (wantEx != curEx) {
        SetWindowLongW(hwnd, GWL_EXSTYLE, wantEx);
    }
    SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);

    RECT box{};
    if (GetWindowRgnBox(hwnd, &box) != NULLREGION) {
        HRGN emptyRgn = CreateRectRgn(0, 0, 0, 0);
        if (emptyRgn) {
            if (!SetWindowRgn(hwnd, emptyRgn, TRUE)) {
                DeleteObject(emptyRgn);
            }
        }
    }

    SetHwndDwmCloak(hwnd, true);
    SetWin11TaskbarBridgeCloak(hwnd, true);
    if (IsWindowVisible(hwnd)) {
        ShowWindow(hwnd, SW_HIDE);
    }
}

void TaskbarShield::UncloakHwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    SetHwndDwmCloak(hwnd, false);
    SetWin11TaskbarBridgeCloak(hwnd, false);
    SetWindowRgn(hwnd, nullptr, TRUE);
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);

    const uintptr_t key = reinterpret_cast<uintptr_t>(hwnd);
    auto it = origExStyles_.find(key);
    if (it != origExStyles_.end()) {
        SetWindowLongW(hwnd, GWL_EXSTYLE, it->second);
    } else if (hwnd == FindWindowW(L"Shell_TrayWnd", nullptr) && hasOrigPrimaryExStyle_) {
        SetWindowLongW(hwnd, GWL_EXSTYLE, origPrimaryExStyle_);
    } else {
        const LONG curEx = GetWindowLongW(hwnd, GWL_EXSTYLE);
        const LONG cleanEx = curEx & ~(WS_EX_TRANSPARENT | WS_EX_LAYERED);
        if (cleanEx != curEx) {
            SetWindowLongW(hwnd, GWL_EXSTYLE, cleanEx);
        }
    }

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    ShowWindow(hwnd, SW_SHOW);
}

bool TaskbarShield::Hide() {
    if (hidden_) {
        GuardTick();
        return true;
    }

    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!primary) return false;

    origAbmState_ = GetTaskbarAbmState(primary);
    origPrimaryExStyle_ = GetWindowLongW(primary, GWL_EXSTYLE);
    const bool alreadyCloaked = ((origPrimaryExStyle_ & WS_EX_TRANSPARENT) != 0) || !IsWindowVisible(primary);
    if (alreadyCloaked) {
        // Never let a prior abnormal exit poison the saved taskbar state with ABS_AUTOHIDE.
        origAbmState_ &= ~static_cast<UINT>(kAbsAutoHide);
    }
    if ((origPrimaryExStyle_ & WS_EX_TRANSPARENT) != 0) {
        origPrimaryExStyle_ &= ~(WS_EX_LAYERED | WS_EX_TRANSPARENT);
    }
    hasOrigPrimaryExStyle_ = true;

    SystemParametersInfoW(SPI_GETWORKAREA, 0, &origWorkArea_, 0);
    HMONITOR mon = MonitorFromWindow(primary, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        monitorRect_ = mi.rcMonitor;
    } else {
        monitorRect_ = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    hasBackup_ = true;
    SaveBackup();

    // 1. Switch Windows taskbar into auto-hide so the OS releases full screen work area cleanly.
    SetTaskbarAbmState(primary, origAbmState_ | static_cast<UINT>(kAbsAutoHide));

    // 2. Apply Zero-Flash Triple Shield to primary & all secondary taskbars.
    for (HWND tb : CollectTaskbarWindows()) {
        CloakHwnd(tb);
    }

    // 3. Ensure primary work area spans full monitor (AppBar registration happens after Hide()).
    if (monitorRect_.right > monitorRect_.left && monitorRect_.bottom > monitorRect_.top) {
        SystemParametersInfoW(SPI_SETWORKAREA, 0, &monitorRect_, SPIF_SENDCHANGE);
    }

    hidden_ = true;
    return true;
}

bool TaskbarShield::Restore() {
    if (!hidden_ && !hasBackup_) {
        return true;
    }

    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (primary) {
        SetTaskbarAbmState(primary, origAbmState_);
    }

    for (HWND tb : CollectTaskbarWindows()) {
        UncloakHwnd(tb);
    }

    if (origWorkArea_.right > origWorkArea_.left && origWorkArea_.bottom > origWorkArea_.top) {
        SystemParametersInfoW(SPI_SETWORKAREA, 0, &origWorkArea_, SPIF_SENDCHANGE);
    }
    if (primary && IsWindow(primary)) {
        ShowWindow(primary, SW_SHOW);
        UpdateWindow(primary);
    }

    origExStyles_.clear();
    hidden_ = false;
    DeleteBackup();
    return true;
}

bool TaskbarShield::SetHidden(bool hidden) {
    return hidden ? Hide() : Restore();
}

void TaskbarShield::GuardTick() {
    if (!hidden_) return;
    for (HWND tb : CollectTaskbarWindows()) {
        RECT box{};
        const bool rgnOk = (GetWindowRgnBox(tb, &box) == NULLREGION);
        const LONG ex = GetWindowLongW(tb, GWL_EXSTYLE);
        const bool bitsOk = ((ex & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) == (WS_EX_LAYERED | WS_EX_TRANSPARENT));
        const bool dwmOk = IsHwndDwmCloaked(tb);
        if (!rgnOk || !bitsOk || !dwmOk || IsWindowVisible(tb)) {
            CloakHwnd(tb);
        }
    }
}

} // namespace dg
