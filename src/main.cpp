#include <Windows.h>
#include <ShObjIdl.h>
#include <ShlObj.h>
#include <Psapi.h>
#include <dwmapi.h>
#include <ole2.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "app/config_store.h"
#include "app/logger.h"
#include "app/single_instance.h"
#include "gfx/d2d_context.h"
#include "sys/desktop_organizer.h"
#include "sys/file_index.h"
#include "sys/notification_center.h"
#include "sys/system_status.h"
#include "sys/taskbar_shield.h"
#include "sys/update_checker.h"
#include "ui/dock_window.h"
#include "ui/desktop_widgets.h"
#include "ui/folder_stack_popup.h"
#include "ui/glass_confirm_dialog.h"
#include "ui/group_drawer_popup.h"
#include "ui/menubar_window.h"
#include "ui/notification_banner.h"
#include "ui/organizer_popup.h"
#include "ui/settings_window.h"
#include "ui/spotlight_window.h"

namespace {

double BytesToMB(SIZE_T bytes) {
    return std::round((static_cast<double>(bytes) / (1024.0 * 1024.0)) * 100.0) / 100.0;
}

void WriteStdoutLine(const std::string& line) {
    DWORD written = 0;
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        WriteFile(hOut, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* dummy = nullptr;
        freopen_s(&dummy, "CONOUT$", "w", stdout);
        std::cout << line << std::flush;
    }
}

LONG WINAPI DeskGridUnhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    unsigned long code = 0;
    if (ep && ep->ExceptionRecord) {
        code = ep->ExceptionRecord->ExceptionCode;
    }
    char buf[128]{};
    snprintf(buf, sizeof(buf), "Unhandled exception 0x%08lX - cleaning up AppBar and taskbar", code);
    dg::Logger::Instance().Error(buf);
    dg::MenuBarWindow::CleanupOrphanedAppBar();
    dg::TaskbarShield::Instance().ForceRestoreIfCloaked();
    return EXCEPTION_CONTINUE_SEARCH;
}

int RunSmoke(HINSTANCE hInstance) {
    const auto t0 = std::chrono::steady_clock::now();

    dg::D2DContext ctx;
    HRESULT hr = ctx.Initialize();
    if (FAILED(hr)) {
        WriteStdoutLine(nlohmann::json{{"ok", false}, {"stage", "d2d_init"}, {"hr", static_cast<unsigned long>(hr)}}.dump() + "\n");
        return 2;
    }

    dg::DesktopOrganizer::Instance().LoadManifest();
    dg::AppConfig cfg;
    std::string cfgErr;
    const bool cfgOk = dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg, &cfgErr);
    if (!cfgOk) {
        WriteStdoutLine(nlohmann::json{{"ok", false}, {"stage", "config_load"}, {"error", cfgErr}}.dump() + "\n");
        return 3;
    }

    const auto tCore = std::chrono::steady_clock::now();
    dg::DockWindow dock(ctx);
    const bool initOk = dock.Initialize(hInstance, cfg, /*showWindow=*/false, /*addTrayIcon=*/false);
    if (!initOk) {
        WriteStdoutLine(nlohmann::json{{"ok", false}, {"stage", "dock_init"}}.dump() + "\n");
        return 4;
    }

    // Off-screen MenuBar initialization (no AppBar registration, never touches user's taskbar).
    dg::MenuBarWindow menubar(ctx);
    const bool mbOk = menubar.Initialize(hInstance, dock.IsDarkTheme(), /*registerAppBar=*/false, /*showWindow=*/false);
    const auto t1 = std::chrono::steady_clock::now();

    auto& ss = dg::SystemStatus::Instance();
    const auto vol = ss.GetVolumeState(true);
    const auto bat = ss.GetBatteryState();
    const auto net = ss.GetNetworkState(true);
    const auto wifiNets = net.hasWifiHardware ? ss.ListWifiNetworks(false) : std::vector<dg::WifiNetworkEntry>{};
    const auto ime = ss.GetImeState(nullptr);
    const auto trays = ss.ListTrayIcons(true, true);

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));

    const double coreMs = std::round(std::chrono::duration<double, std::milli>(tCore - t0).count() * 100.0) / 100.0;
    const double uiInitMs = std::round(std::chrono::duration<double, std::milli>(t1 - tCore).count() * 100.0) / 100.0;
    const double totalMs = std::round(std::chrono::duration<double, std::milli>(t1 - t0).count() * 100.0) / 100.0;

    // 60-frame continuous Draw + UpdateLayeredWindow throughput benchmark.
    const auto bf0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) {
        dock.RenderWithHoverIndex(i % static_cast<int>((std::max)(size_t{1}, cfg.items.size())), true);
    }
    const auto bf1 = std::chrono::steady_clock::now();
    const double avgFrameMs = std::round((std::chrono::duration<double, std::milli>(bf1 - bf0).count() / 60.0) * 100.0) / 100.0;
    const double maxFps = avgFrameMs > 0.001 ? std::round((1000.0 / avgFrameMs) * 10.0) / 10.0 : 0.0;

    nlohmann::json out = {
        {"ok", true},
        {"menubarOk", mbOk},
        {"renderer", ctx.RendererNameUtf8()},
        {"displayHz", std::round(dock.DisplayRefreshHz() * 10.0) / 10.0},
        {"targetHz", std::round(dock.TargetRefreshHz() * 10.0) / 10.0},
        {"effectiveDivisor", dock.EffectiveDivisor()},
        {"syncMode", dock.ShouldUseDwmFlush() ? "dwm-vsync" : "high-res-timer"},
        {"coreInitMs", coreMs},
        {"uiInitMs", uiInitMs},
        {"startupMs", totalMs},
        {"avgFrameMs", avgFrameMs},
        {"maxFpsCapacity", maxFps},
        {"privateMB", BytesToMB(pmc.PrivateUsage)},
        {"workingSetMB", BytesToMB(pmc.WorkingSetSize)},
        {"itemsCount", cfg.items.size()},
        {"loadedIcons", dock.LoadedIconCount()},
        {"trayIconCount", trays.size()},
        {"volume", vol.volume},
        {"muted", vol.muted},
        {"batteryPct", bat.percent},
        {"hasBattery", bat.hasBattery},
        {"networkType", net.type},
        {"hasWifiHardware", net.hasWifiHardware},
        {"wifiRadioOn", net.wifiRadioOn},
        {"wifiConnected", net.wifiConnected},
        {"wifiNetworksCount", wifiNets.size()},
        {"imeLabel", dg::AppLauncher::WideToUtf8(ime.label)},
    };
    menubar.Destroy();
    dock.Destroy();
    WriteStdoutLine(out.dump() + "\n");
    return 0;
}

int RunRenderPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark, int hoverIndex) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;

    dg::DesktopOrganizer::Instance().LoadManifest();
    dg::AppConfig cfg;
    if (!dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg)) return 3;
    cfg.settings.theme = forceDark ? "dark" : "light";

    dg::DockWindow dock(ctx);
    if (!dock.Initialize(hInstance, cfg, /*showWindow=*/false, /*addTrayIcon=*/false)) return 4;

    dock.SetPreviewRunningStatesForRender(/*activeIndex=*/1, /*minimizedIndex=*/3);
    dock.RenderWithHoverIndex(hoverIndex, /*updateWindow=*/false);

    const bool saved = dock.SavePreviewPng(outPath);
    dock.Destroy();
    WriteStdoutLine(nlohmann::json{{"ok", saved}, {"saved", saved}}.dump() + "\n");
    return saved ? 0 : 5;
}

int RunRenderMenuBarPreview(
    HINSTANCE hInstance,
    const std::wstring& outPath,
    bool forceDark,
    const std::wstring& popupName) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;

    dg::MenuBarPopup popup = dg::MenuBarPopup::ControlCenter;
    if (popupName == L"tray") popup = dg::MenuBarPopup::Tray;
    else if (popupName == L"volume") popup = dg::MenuBarPopup::Volume;
    else if (popupName == L"battery") popup = dg::MenuBarPopup::Battery;
    else if (popupName == L"network") popup = dg::MenuBarPopup::Network;
    else if (popupName == L"clock") popup = dg::MenuBarPopup::Clock;
    else if (popupName == L"weather") popup = dg::MenuBarPopup::Weather;
    else if (popupName == L"power") popup = dg::MenuBarPopup::Power;
    else if (popupName == L"notifications") popup = dg::MenuBarPopup::Notifications;
    else if (popupName == L"none") popup = dg::MenuBarPopup::None;

    dg::MenuBarCallbacks cbs;
    cbs.getDisplayHz = []() { return 200.0; };
    cbs.getTargetHz = []() { return 200.0; };
    cbs.getDivisor = []() { return 1; };
    cbs.getTaskbarHidden = []() { return true; };

    dg::MenuBarWindow mb(ctx);
    if (!mb.Initialize(hInstance, forceDark, /*registerAppBar=*/false, /*showWindow=*/false, cbs)) return 4;

    const bool saved = mb.RenderPreview(popup, forceDark, outPath);
    mb.Destroy();
    WriteStdoutLine(nlohmann::json{{"ok", saved}, {"trayCount", mb.LastTrayCount()}}.dump() + "\n");
    return saved ? 0 : 5;
}

void ApplyLaunchAtLogin(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    // Always remove stale duplicate entry if present.
    RegDeleteValueW(hKey, L"DeskGridDock");
    if (enable) {
        std::wstring livePath = dg::DesktopOrganizer::Instance().CurrentSelfExeDiskPath();
        if (livePath.empty()) {
            wchar_t exePath[MAX_PATH * 2]{};
            const DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
            if (len > 0 && len < std::size(exePath)) {
                livePath.assign(exePath, len);
            }
        }
        if (!livePath.empty()) {
            const std::wstring quoted = L"\"" + livePath + L"\"";
            RegSetValueExW(
                hKey, L"DeskGridDockNative", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(quoted.c_str()),
                static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
        }
        // Eliminate Windows' default ~10s artificial delay for HKCU\Run startup items.
        HKEY hSer = nullptr;
        if (RegCreateKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Serialize",
                0, nullptr, 0, KEY_SET_VALUE, nullptr, &hSer, nullptr) == ERROR_SUCCESS && hSer) {
            const DWORD zero = 0;
            RegSetValueExW(hSer, L"StartupDelayInMSec", 0, REG_DWORD,
                           reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
            RegCloseKey(hSer);
        }
    } else {
        RegDeleteValueW(hKey, L"DeskGridDockNative");
    }
    RegCloseKey(hKey);
}

void PerformCleanUninstallArtifacts(const std::string& organizeStorageDir, bool scheduleSelfDelete) {
    // 1. Clean up orphaned AppBar and restore Windows taskbar.
    dg::MenuBarWindow::CleanupOrphanedAppBar();
    dg::TaskbarShield::Instance().ForceRestoreIfCloaked();

    // 2. Remove all known autostart Run key entries.
    HKEY hRunKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &hRunKey) == ERROR_SUCCESS) {
        RegDeleteValueW(hRunKey, L"DeskGridDockNative");
        RegDeleteValueW(hRunKey, L"DeskGridDock");
        RegDeleteValueW(hRunKey, L"DeskGrid");
        RegCloseKey(hRunKey);
    }

    // 3. Remove per-user uninstall registry entry and shortcuts (safe for both portable and installed builds).
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DeskGrid");

    std::error_code ec;
    const auto userDesk = dg::DesktopOrganizer::UserDesktopDir();
    if (!userDesk.empty()) {
        std::filesystem::remove(userDesk / L"DeskGrid.lnk", ec);
    }

    PWSTR appDataRaw = nullptr;
    std::filesystem::path appDataDir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appDataRaw)) && appDataRaw) {
        appDataDir = std::filesystem::path(appDataRaw);
        CoTaskMemFree(appDataRaw);
    }
    if (!appDataDir.empty()) {
        std::filesystem::remove_all(appDataDir / L"Microsoft" / L"Windows" / L"Start Menu" / L"Programs" / L"DeskGrid", ec);
    }

    // 4. Remove organizer storage directories ONLY if completely empty (never delete user files).
    const auto filesDir = dg::DesktopOrganizer::ResolveFilesStorageDir(organizeStorageDir);
    if (!filesDir.empty() && std::filesystem::exists(filesDir, ec)) {
        std::filesystem::remove(filesDir, ec);
    }
    const auto storageDir = dg::DesktopOrganizer::ResolveStorageDir(organizeStorageDir);
    if (!storageDir.empty() && std::filesystem::exists(storageDir, ec)) {
        std::filesystem::remove(storageDir, ec);
    }

    // 5. Remove %APPDATA%\deskgrid-dock-native (config, manifest, logs, backups).
    // IMPORTANT: Do NOT call dg::Logger after this point or it would recreate the directory.
    if (!appDataDir.empty()) {
        std::filesystem::remove_all(appDataDir / L"deskgrid-dock-native", ec);
    }

    // 6. Optionally schedule delayed self-deletion after this process exits.
    if (scheduleSelfDelete) {
        std::wstring livePath = dg::DesktopOrganizer::Instance().CurrentSelfExeDiskPath();
        if (livePath.empty()) {
            wchar_t exeBuf[MAX_PATH * 2]{};
            const DWORD len = GetModuleFileNameW(nullptr, exeBuf, static_cast<DWORD>(std::size(exeBuf)));
            if (len > 0 && len < std::size(exeBuf)) {
                livePath.assign(exeBuf, len);
            }
        }
        if (!livePath.empty()) {
            const std::filesystem::path exePath(livePath);
            bool isInstalledLayout = false;
            std::filesystem::path installDir;

            PWSTR localAppDataRaw = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppDataRaw)) && localAppDataRaw) {
                installDir = std::filesystem::path(localAppDataRaw) / L"Programs" / L"DeskGrid";
                CoTaskMemFree(localAppDataRaw);
                if (_wcsicmp(exePath.parent_path().wstring().c_str(), installDir.wstring().c_str()) == 0) {
                    isInstalledLayout = true;
                }
            }

            std::wstring cmdLine;
            if (isInstalledLayout) {
                const std::wstring dirStr = installDir.wstring();
                cmdLine = L"cmd.exe /c ping 127.0.0.1 -n 3 >nul"
                          L" & del /f /q \"" + (installDir / L"DeskGrid.exe").wstring() + L"\""
                          L" & del /f /q \"" + (installDir / L"Uninstall-DeskGrid.ps1").wstring() + L"\""
                          L" & del /f /q \"" + (installDir / L"卸载 DeskGrid.cmd").wstring() + L"\""
                          L" & rmdir \"" + dirStr + L"\"";
            } else {
                cmdLine = L"cmd.exe /c ping 127.0.0.1 -n 3 >nul & del /f /q \"" + exePath.wstring() + L"\"";
            }

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
    }
}

constexpr int kHotkeyOpenSettings = 1;
constexpr int kHotkeyDockReveal = 2;
constexpr int kHotkeySpotlight = 3;
constexpr UINT kMsgUpdateCheckDone = WM_APP + 61;
constexpr UINT_PTR kTimerStartupUpdate = 9101;

struct NotifyHostContext {
    std::function<void(bool userInitiated)> onUpdateCheckDone;
    std::function<void()> onStartupUpdateTimer;
};

LRESULT CALLBACK NotifyHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgUpdateCheckDone) {
        if (auto* ctx = reinterpret_cast<NotifyHostContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            if (ctx->onUpdateCheckDone) ctx->onUpdateCheckDone(wParam != 0);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerStartupUpdate) {
        KillTimer(hwnd, kTimerStartupUpdate);
        if (auto* ctx = reinterpret_cast<NotifyHostContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            if (ctx->onStartupUpdateTimer) ctx->onStartupUpdateTimer();
        }
        return 0;
    }
    if (dg::NotificationCenter::Instance().HandleHostMessage(msg, wParam, lParam)) {
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ParseHotkeyString(const std::string& spec, UINT& outMods, UINT& outVk) {
    outMods = 0;
    outVk = 0;
    if (spec.empty()) return false;

    size_t start = 0;
    std::vector<std::string> parts;
    while (start <= spec.size()) {
        const size_t plus = spec.find('+', start);
        std::string tok = (plus == std::string::npos) ? spec.substr(start) : spec.substr(start, plus - start);
        while (!tok.empty() && tok.front() == ' ') tok.erase(tok.begin());
        while (!tok.empty() && tok.back() == ' ') tok.pop_back();
        if (!tok.empty()) parts.push_back(tok);
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    if (parts.empty()) return false;

    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        std::string lower = parts[i];
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower == "ctrl" || lower == "control") outMods |= MOD_CONTROL;
        else if (lower == "alt" || lower == "menu") outMods |= MOD_ALT;
        else if (lower == "shift") outMods |= MOD_SHIFT;
        else if (lower == "win" || lower == "meta" || lower == "super") outMods |= MOD_WIN;
        else return false;
    }
    if (outMods == 0) return false;

    const std::string& key = parts.back();
    std::string kLower = key;
    std::transform(kLower.begin(), kLower.end(), kLower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (kLower.size() == 1) {
        const char ch = kLower[0];
        if (ch >= 'a' && ch <= 'z') { outVk = static_cast<UINT>(std::toupper(static_cast<unsigned char>(ch))); return true; }
        if (ch >= '0' && ch <= '9') { outVk = static_cast<UINT>(ch); return true; }
        if (ch == ',') { outVk = VK_OEM_COMMA; return true; }
        if (ch == '.') { outVk = VK_OEM_PERIOD; return true; }
        if (ch == '/') { outVk = VK_OEM_2; return true; }
        if (ch == ';') { outVk = VK_OEM_1; return true; }
        if (ch == '-') { outVk = VK_OEM_MINUS; return true; }
        if (ch == '=') { outVk = VK_OEM_PLUS; return true; }
        return false;
    }
    if (kLower == "space") { outVk = VK_SPACE; return true; }
    if (kLower == "tab") { outVk = VK_TAB; return true; }
    if (kLower.size() >= 2 && kLower[0] == 'f') {
        const int fnum = std::atoi(kLower.c_str() + 1);
        if (fnum >= 1 && fnum <= 12) { outVk = static_cast<UINT>(VK_F1 + fnum - 1); return true; }
    }
    return false;
}

int RunRenderOrganizerPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;
    dg::OrganizerPopup op(ctx);
    const bool ok = op.RenderPreview(hInstance, forceDark, outPath);
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

int RunRenderFolderStackPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;
    dg::FolderStackPopup fp(ctx);
    const bool ok = fp.RenderPreview(hInstance, forceDark, outPath);
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

int RunRenderGroupDrawerPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;
    dg::GroupDrawerPopup gp(ctx);
    const bool ok = gp.RenderPreview(hInstance, forceDark, outPath);
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

int RunRenderWidgetsPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;
    dg::DesktopWidgetsManager wm(ctx);
    const bool ok = wm.RenderPreviewShowcase(hInstance, forceDark, outPath);
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

int RunRenderSpotlightPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark, bool previewFolderSplit, bool previewEmptyBar) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;
    dg::SpotlightWindow sw(ctx);
    const bool ok = sw.RenderPreview(hInstance, forceDark, previewFolderSplit, outPath, previewEmptyBar);
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

int RunRenderSettingsPreview(
    HINSTANCE hInstance,
    const std::wstring& outPath,
    bool forceDark,
    const std::wstring& tabName) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;

    dg::DesktopOrganizer::Instance().LoadManifest();
    dg::AppConfig cfg;
    dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg);

    dg::SettingsTab tab = dg::SettingsTab::Dock;
    if (tabName == L"appearance") tab = dg::SettingsTab::Appearance;
    else if (tabName == L"bars") tab = dg::SettingsTab::Bars;
    else if (tabName == L"widgets") tab = dg::SettingsTab::Widgets;
    else if (tabName == L"system") tab = dg::SettingsTab::System;
    else if (tabName == L"shortcuts") tab = dg::SettingsTab::Shortcuts;
    else if (tabName == L"search") tab = dg::SettingsTab::SearchIndex;
    else if (tabName == L"about") tab = dg::SettingsTab::About;

    dg::SettingsWindow sw(ctx);
    const bool ok = sw.RenderPreview(hInstance, cfg.settings, tab, forceDark, outPath);
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

int RunRenderWifiDialogPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark, bool showError) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;
    dg::MenuBarWindow mb(ctx);
    if (!mb.Initialize(hInstance, forceDark, /*registerAppBar=*/false, /*showWindow=*/false)) return 4;
    const std::wstring err = showError ? L"密码不正确，请重试" : L"";
    const bool ok = mb.RenderWifiDialogPreview(L"HUAWEI-B91U6D", forceDark, outPath, err);
    mb.Destroy();
    WriteStdoutLine(nlohmann::json{{"ok", ok}}.dump() + "\n");
    return ok ? 0 : 5;
}

LONG WINAPI CrashRestoreTaskbarFilter(EXCEPTION_POINTERS*) {
    dg::TaskbarShield::Instance().ForceRestoreIfCloaked();
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetUnhandledExceptionFilter(&CrashRestoreTaskbarFilter);
    const HRESULT comHr = OleInitialize(nullptr);
    const bool comOwned = SUCCEEDED(comHr);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool smoke = false;
    bool renderPreview = false;
    bool renderMenuBarPreview = false;
    bool renderWifiDlgPreview = false;
    bool renderSettingsPreview = false;
    bool renderOrganizerPreview = false;
    bool renderFolderStackPreview = false;
    bool renderGroupDrawerPreview = false;
    bool renderWidgetsPreview = false;
    bool renderSpotlightPreview = false;
    bool renderConfirmPreview = false;
    bool renderNotifPreview = false;
    bool previewFolderSplit = false;
    bool previewEmptyBar = false;
    bool restoreDesktopAndExit = false;
    bool quitRunning = false;
    bool restoreTaskbarAndExit = false;
    bool cleanUninstallAndExit = false;
    bool selfDeleteOnClean = false;
    std::wstring elevatedBatchPath;
    bool forceDark = false;
    bool showError = false;
    int hoverIndex = 11;
    std::wstring previewPath;
    std::wstring popupName = L"control";
    std::wstring tabName = L"dock";

    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring arg(argv[i]);
            if (arg == L"--smoke") {
                smoke = true;
            } else if (arg == L"--render-preview" && i + 1 < argc) {
                renderPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-menubar-preview" && i + 1 < argc) {
                renderMenuBarPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-wifi-dialog-preview" && i + 1 < argc) {
                renderWifiDlgPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-settings-preview" && i + 1 < argc) {
                renderSettingsPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-organizer-preview" && i + 1 < argc) {
                renderOrganizerPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-folder-stack-preview" && i + 1 < argc) {
                renderFolderStackPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-group-drawer-preview" && i + 1 < argc) {
                renderGroupDrawerPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-widgets-preview" && i + 1 < argc) {
                renderWidgetsPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-spotlight-preview" && i + 1 < argc) {
                renderSpotlightPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-confirm-preview" && i + 1 < argc) {
                renderConfirmPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--render-notif-preview" && i + 1 < argc) {
                renderNotifPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--folder") {
                previewFolderSplit = true;
            } else if (arg == L"--empty") {
                previewEmptyBar = true;
            } else if (arg == L"--restore-desktop") {
                restoreDesktopAndExit = true;
            } else if (arg == L"--quit") {
                quitRunning = true;
            } else if (arg == L"--restore-taskbar") {
                restoreTaskbarAndExit = true;
            } else if (arg == L"--clean-uninstall") {
                cleanUninstallAndExit = true;
            } else if (arg == L"--self-delete") {
                selfDeleteOnClean = true;
            } else if (arg == L"--elevated-move-batch" && i + 1 < argc) {
                elevatedBatchPath = argv[++i];
            } else if (arg == L"--tab" && i + 1 < argc) {
                tabName = argv[++i];
            } else if (arg == L"--popup" && i + 1 < argc) {
                popupName = argv[++i];
            } else if (arg == L"--dark") {
                forceDark = true;
            } else if (arg == L"--error") {
                showError = true;
            } else if (arg == L"--hover" && i + 1 < argc) {
                hoverIndex = _wtoi(argv[++i]);
            }
        }
        LocalFree(argv);
    }

    if (smoke) {
        const int rc = RunSmoke(hInstance);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderPreview) {
        const int rc = RunRenderPreview(hInstance, previewPath, forceDark, hoverIndex);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderMenuBarPreview) {
        const int rc = RunRenderMenuBarPreview(hInstance, previewPath, forceDark, popupName);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderWifiDlgPreview) {
        const int rc = RunRenderWifiDialogPreview(hInstance, previewPath, forceDark, showError);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (!elevatedBatchPath.empty()) {
        const int rc = dg::DesktopOrganizer::ExecuteElevatedMoveBatchFile(elevatedBatchPath);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (quitRunning) {
        HWND dockHwnd = FindWindowW(L"DeskGridNativeV2_DockWindow", nullptr);
        bool closed = true;
        if (dockHwnd) {
            PostMessageW(dockHwnd, WM_CLOSE, 0, 0);
            closed = false;
            const ULONGLONG deadline = GetTickCount64() + 3000;
            while (GetTickCount64() < deadline) {
                if (!IsWindow(dockHwnd)) {
                    closed = true;
                    break;
                }
                Sleep(50);
            }
        }
        WriteStdoutLine(nlohmann::json{{"ok", closed}, {"found", dockHwnd != nullptr}}.dump() + "\n");
        if (comOwned) OleUninitialize();
        return closed ? 0 : 1;
    }

    if (restoreTaskbarAndExit) {
        dg::MenuBarWindow::CleanupOrphanedAppBar();
        dg::TaskbarShield::Instance().ForceRestoreIfCloaked();
        WriteStdoutLine(nlohmann::json{{"ok", true}}.dump() + "\n");
        if (comOwned) OleUninitialize();
        return 0;
    }

    if (restoreDesktopAndExit) {
        dg::DesktopOrganizer::Instance().LoadManifest();
        const int restored = dg::DesktopOrganizer::Instance().RestoreAllToDesktop(/*allowElevation=*/false);
        dg::DesktopOrganizer::Instance().SetRestoreOrganizedOnStartup(false);
        WriteStdoutLine(nlohmann::json{{"ok", true}, {"restored", restored}}.dump() + "\n");
        if (comOwned) OleUninitialize();
        return 0;
    }

    if (cleanUninstallAndExit) {
        HWND dockHwnd = FindWindowW(L"DeskGridNativeV2_DockWindow", nullptr);
        if (dockHwnd) {
            PostMessageW(dockHwnd, WM_CLOSE, 0, 0);
            const ULONGLONG deadline = GetTickCount64() + 3000;
            while (GetTickCount64() < deadline) {
                if (!IsWindow(dockHwnd)) break;
                Sleep(50);
            }
        }
        dg::AppConfig cleanCfg;
        dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cleanCfg);
        dg::DesktopOrganizer::Instance().LoadManifest();
        const int restored = dg::DesktopOrganizer::Instance().RestoreAllToDesktop(/*allowElevation=*/false);
        PerformCleanUninstallArtifacts(cleanCfg.settings.organizeStorageDir, selfDeleteOnClean);
        WriteStdoutLine(nlohmann::json{{"ok", true}, {"restored", restored}, {"selfDelete", selfDeleteOnClean}}.dump() + "\n");
        if (comOwned) OleUninitialize();
        return 0;
    }

    if (renderOrganizerPreview) {
        const int rc = RunRenderOrganizerPreview(hInstance, previewPath, forceDark);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderFolderStackPreview) {
        const int rc = RunRenderFolderStackPreview(hInstance, previewPath, forceDark);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderGroupDrawerPreview) {
        const int rc = RunRenderGroupDrawerPreview(hInstance, previewPath, forceDark);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderWidgetsPreview) {
        const int rc = RunRenderWidgetsPreview(hInstance, previewPath, forceDark);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderSpotlightPreview) {
        const int rc = RunRenderSpotlightPreview(hInstance, previewPath, forceDark, previewFolderSplit, previewEmptyBar);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderSettingsPreview) {
        const int rc = RunRenderSettingsPreview(hInstance, previewPath, forceDark, tabName);
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderConfirmPreview) {
        int rc = 2;
        {
            dg::D2DContext ctx;
            if (SUCCEEDED(ctx.Initialize())) {
                dg::GlassConfirmOptions opts;
                opts.title = L"确认关机？";
                opts.message = L"将关闭所有前后台运行中的程序并关机，请确保您的工作文档均已保存。";
                opts.confirmLabel = L"关机";
                opts.icon = dg::GlassConfirmIcon::PowerOff;
                opts.dangerConfirm = true;
                const bool saved = dg::RenderGlassConfirmDialogPreview(ctx, hInstance, forceDark, opts, previewPath);
                WriteStdoutLine(nlohmann::json{{"ok", saved}}.dump() + "\n");
                rc = saved ? 0 : 5;
            }
        }
        if (comOwned) OleUninitialize();
        return rc;
    }

    if (renderNotifPreview) {
        int rc = 2;
        {
            dg::D2DContext ctx;
            if (SUCCEEDED(ctx.Initialize())) {
                dg::AppNotification n1;
                n1.id = 1; n1.appId = L"qq"; n1.appName = L"QQ"; n1.title = L"W.";
                n1.body = L"下午 3 点评审会材料发你了，查收一下"; n1.exeStem = L"qq";
                n1.avatarPath = L"D:\\Tencent\\Tencent Files\\3054293947\\nt_qq\\nt_data\\avatar\\user\\00\\s_00730894c0ea6c96f32eb19b2da76ff0";
                n1.appExePath = L"D:\\Tencent\\QQ\\QQ.exe";
                n1.timestamp = std::chrono::system_clock::now();
                n1.count = 3; n1.unread = true; n1.isFlashOnly = false;

                dg::AppNotification n2;
                n2.id = 2; n2.appId = L"qq"; n2.appName = L"QQ"; n2.title = L"研发协作群";
                n2.body = L"无发送者头像时自动使用真实 QQ 应用图标"; n2.exeStem = L"qq";
                n2.appExePath = L"D:\\Tencent\\QQ\\QQ.exe";
                n2.timestamp = std::chrono::system_clock::now() - std::chrono::seconds(90);
                n2.count = 1; n2.unread = true; n2.isFlashOnly = false;

                dg::AppNotification n3;
                n3.id = 3; n3.appId = L"system"; n3.appName = L"系统通知"; n3.title = L"提醒";
                n3.body = L"无头像也无图标文件时使用中性玻璃铃铛"; n3.exeStem = L"nonexistent_app_xyz";
                n3.timestamp = std::chrono::system_clock::now() - std::chrono::minutes(4);
                n3.count = 1; n3.unread = true; n3.isFlashOnly = false;
                dg::NotificationBannerWindow nb;
                const bool saved = nb.RenderPreview(ctx, hInstance, forceDark, {n1, n2, n3}, previewPath);
                WriteStdoutLine(nlohmann::json{{"ok", saved}}.dump() + "\n");
                rc = saved ? 0 : 5;
            }
        }
        if (comOwned) OleUninitialize();
        return rc;
    }

    dg::SingleInstance single;
    if (!single.IsPrimary()) {
        if (comOwned) OleUninitialize();
        return 0;
    }

    SetUnhandledExceptionFilter(DeskGridUnhandledExceptionFilter);
    dg::Logger::Instance().Info("DeskGrid v1.0.1 starting");

    // 1. Recover any orphaned taskbar backup and AppBar from an abnormal prior exit.
    dg::TaskbarShield::Instance().RecoverOrphanBackupOnBoot();
    dg::MenuBarWindow::CleanupOrphanedAppBar();

    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) {
        dg::Logger::Instance().Error("Failed to initialize D2DContext");
        if (comOwned) OleUninitialize();
        return 1;
    }

    dg::DesktopOrganizer::Instance().LoadManifest();
    dg::AppConfig cfg;
    if (!dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg)) {
        dg::Logger::Instance().Warn("Failed to load config, using default with This PC");
    }
    if (cfg.items.empty()) {
        cfg.items.push_back(dg::DockItem{"explorer", "app", "此电脑", "explorer.exe", nlohmann::json::object()});
    }

    // Keep autostart Run key in sync with the current executable path (handles moved/renamed portable builds).
    ApplyLaunchAtLogin(cfg.settings.launchAtLogin);

    // Pre-organize desktop BEFORE initializing/showing Dock so it renders once with final icons (no flash or double-reload).
    if (dg::DesktopOrganizer::Instance().ShouldRestoreOrganizedOnStartup()) {
        dg::DesktopOrganizer::Instance().SetRestoreOrganizedOnStartup(false);
        const int organized = dg::DesktopOrganizer::Instance().OrganizeDesktopAll(cfg.settings.organizeStorageDir, /*allowElevation=*/false);
        if (organized > 0) {
            const auto pinnedIds = dg::DesktopOrganizer::Instance().TakeSnapshotPinnedIds();
            bool itemsChanged = false;
            for (const auto& id : pinnedIds) {
                const auto* e = dg::DesktopOrganizer::Instance().FindById(id);
                if (!e) continue;
                const bool exists = std::any_of(cfg.items.begin(), cfg.items.end(), [&](const dg::DockItem& it) {
                    return _wcsicmp(dg::AppLauncher::Utf8ToWide(it.path).c_str(), e->archivedPath.c_str()) == 0;
                });
                if (exists) continue;
                dg::DockItem item;
                item.id = "org_" + e->id;
                item.type = "app";
                item.name = dg::AppLauncher::WideToUtf8(e->displayName);
                item.path = dg::AppLauncher::WideToUtf8(e->archivedPath);
                cfg.items.push_back(std::move(item));
                itemsChanged = true;
            }
            if (itemsChanged) {
                dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
            }
            dg::Logger::Instance().Info("Auto-restored organized desktop state on startup (" + std::to_string(organized) + " items)");
        }
    }

    // 2. Apply taskbar Zero-Flash Triple Shield FIRST (before registering top AppBar).
    if (cfg.settings.hideTaskbar) {
        dg::TaskbarShield::Instance().Hide();
    }

    // 3. Initialize Dock, macOS MenuBar, Desktop Widgets & Settings with synchronized callbacks.
    dg::DockWindow dock(ctx);
    dg::MenuBarWindow menubar(ctx);
    dg::SettingsWindow settingsWin(ctx);
    dg::DesktopWidgetsManager widgets(ctx);
    dg::SpotlightWindow spotlightWin(ctx);
    dg::NotificationBannerWindow notifBanner;

    WNDCLASSEXW notifyWc{};
    notifyWc.cbSize = sizeof(notifyWc);
    notifyWc.lpfnWndProc = NotifyHostWndProc;
    notifyWc.hInstance = hInstance;
    notifyWc.lpszClassName = L"DeskGridNotifyHostClass";
    RegisterClassExW(&notifyWc);
    HWND notifyHostHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        notifyWc.lpszClassName, L"DeskGridNotifyHost",
        WS_POPUP, 0, 0, 0, 0,
        nullptr, nullptr, hInstance, nullptr);

    NotifyHostContext notifyHostCtx;
    notifyHostCtx.onUpdateCheckDone = [&](bool userInitiated) {
        const auto res = dg::UpdateChecker::Instance().LatestResult();
        settingsWin.RefreshIfVisible();
        if (userInitiated) {
            if (res.state == dg::UpdateState::UpdateAvailable && !res.latestVersion.empty()) {
                const std::wstring latestW = dg::AppLauncher::Utf8ToWide(res.latestVersion);
                settingsWin.ShowToast(
                    true,
                    L"发现新版本 v" + latestW,
                    res.changelog.empty() ? L"点击右上角「立即下载」获取最新版" : res.changelog);
            } else if (res.state == dg::UpdateState::UpToDate) {
                settingsWin.ShowToast(
                    true,
                    L"当前已是最新版本",
                    L"DeskGrid v" + std::wstring(dg::UpdateChecker::kCurrentVersionW) + L" 无需更新");
            } else if (res.state == dg::UpdateState::Error) {
                settingsWin.ShowToast(
                    false,
                    L"检查更新失败",
                    L"请检查网络后重试，或访问 www.rainyfun.com");
            }
        } else if (res.state == dg::UpdateState::UpdateAvailable && !res.latestVersion.empty()) {
            const std::wstring latestW = dg::AppLauncher::Utf8ToWide(res.latestVersion);
            const std::wstring targetUrl = !res.pageUrl.empty() ? res.pageUrl : res.downloadUrl;
            dg::NotificationCenter::Instance().PushSyntheticNotification(
                L"deskgrid",
                L"DeskGrid",
                L"发现新版本 v" + latestW,
                res.changelog.empty() ? L"前往 www.rainyfun.com 下载新版，原有配置会自动保留" : res.changelog,
                L"deskgrid",
                false,
                0,
                L"",
                targetUrl);
        }
    };
    notifyHostCtx.onStartupUpdateTimer = [&]() {
        dg::UpdateChecker::Instance().CheckAsync(notifyHostHwnd, kMsgUpdateCheckDone, /*userInitiated=*/false);
    };
    if (notifyHostHwnd) {
        SetWindowLongPtrW(notifyHostHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&notifyHostCtx));
    }

    dg::MenuBarCallbacks menuCbs;
    auto applyGlobalHotkeys = [&]() {
        UnregisterHotKey(nullptr, kHotkeyOpenSettings);
        UnregisterHotKey(nullptr, kHotkeyDockReveal);
        UnregisterHotKey(nullptr, kHotkeySpotlight);
        UINT mods = 0, vk = 0;
        if (ParseHotkeyString(cfg.settings.settingsShortcut, mods, vk)) {
            RegisterHotKey(nullptr, kHotkeyOpenSettings, mods | MOD_NOREPEAT, vk);
        }
        if (ParseHotkeyString(cfg.settings.dockRevealShortcut, mods, vk)) {
            RegisterHotKey(nullptr, kHotkeyDockReveal, mods | MOD_NOREPEAT, vk);
        }
        if (ParseHotkeyString(cfg.settings.spotlightShortcut, mods, vk)) {
            RegisterHotKey(nullptr, kHotkeySpotlight, mods | MOD_NOREPEAT, vk);
        }
    };
    auto reloadAll = [&]() {
        dg::AppConfig next;
        if (dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), next)) {
            cfg = next;
            dg::TaskbarShield::Instance().SetHidden(cfg.settings.hideTaskbar);
            applyGlobalHotkeys();
            dock.ReloadConfig(cfg);
            menubar.SetDarkTheme(dock.IsDarkTheme(), true);
            menubar.RefreshStateAndDraw(true);
            widgets.SetDarkTheme(dock.IsDarkTheme(), true);
            widgets.SetEnabled(cfg.settings.desktopWidgetsEnabled);
            widgets.RefreshWeather();
            settingsWin.UpdateTheme(dock.IsDarkTheme());
            settingsWin.UpdateSettingsSnapshot(cfg.settings);
            spotlightWin.UpdateTheme(dock.IsDarkTheme());
            dg::NotificationCenter::Instance().SetCustomNotificationsEnabled(cfg.settings.customNotificationsEnabled);
            dg::NotificationCenter::Instance().SetBadgeEnabled(cfg.settings.dockBadgeEnabled);
            dg::NotificationCenter::Instance().SetDoNotDisturb(cfg.settings.doNotDisturb);
            notifBanner.SetDarkTheme(dock.IsDarkTheme());
        }
    };

    auto syncFromDock = [&]() {
        cfg.items = dock.CurrentItems();
        cfg.settings.leftToolOrder = dock.LeftToolOrder();
        cfg.settings.rightStackOrder = dock.RightStackOrder();
    };

    auto openSettings = [&]() {
        if (settingsWin.IsVisible()) {
            settingsWin.Hide();
            return;
        }
        syncFromDock();
        dg::SettingsCallbacks sc;
        sc.onSettingsApplied = [&](const dg::AppSettings& nextSettings) {
            const bool prevBar = cfg.settings.topMenuBar;
            const bool prevHideTaskbar = cfg.settings.hideTaskbar;
            const bool prevLogin = cfg.settings.launchAtLogin;
            const bool prevWidgets = cfg.settings.desktopWidgetsEnabled;
            const bool prevDark = dock.IsDarkTheme();
            const bool hotkeysChanged =
                (nextSettings.settingsShortcut != cfg.settings.settingsShortcut ||
                 nextSettings.dockRevealShortcut != cfg.settings.dockRevealShortcut ||
                 nextSettings.spotlightShortcut != cfg.settings.spotlightShortcut);
            const bool indexRulesChanged =
                (nextSettings.indexDrives != cfg.settings.indexDrives ||
                 nextSettings.indexExcludedDirs != cfg.settings.indexExcludedDirs);
            const bool barOptsChanged =
                (nextSettings.topBarShowWeather != cfg.settings.topBarShowWeather ||
                 nextSettings.topBarShowNetwork != cfg.settings.topBarShowNetwork ||
                 nextSettings.topBarShowVolume != cfg.settings.topBarShowVolume ||
                 nextSettings.topBarShowBattery != cfg.settings.topBarShowBattery ||
                 nextSettings.topBarShowIme != cfg.settings.topBarShowIme ||
                 nextSettings.topBarShowSeconds != cfg.settings.topBarShowSeconds ||
                 nextSettings.topBarHideOnFullscreen != cfg.settings.topBarHideOnFullscreen);

            cfg.settings = nextSettings;
            syncFromDock();
            cfg.widgets.enabled = cfg.settings.desktopWidgetsEnabled;
            dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);

            if (indexRulesChanged) {
                dg::FileIndex::Instance().Configure(cfg.settings.indexDrives, cfg.settings.indexExcludedDirs);
                dg::FileIndex::Instance().RebuildNow();
            }

            if (cfg.settings.hideTaskbar != prevHideTaskbar) {
                dg::TaskbarShield::Instance().SetHidden(cfg.settings.hideTaskbar);
            }
            if (cfg.settings.launchAtLogin != prevLogin) {
                ApplyLaunchAtLogin(cfg.settings.launchAtLogin);
            }
            if (hotkeysChanged) {
                applyGlobalHotkeys();
            }

            dock.ReloadConfig(cfg);
            const bool curDark = dock.IsDarkTheme();
            if (curDark != prevDark) {
                menubar.SetDarkTheme(curDark, true);
                widgets.SetDarkTheme(curDark, true);
                settingsWin.UpdateTheme(curDark);
                notifBanner.SetDarkTheme(curDark);
            }
            dg::NotificationCenter::Instance().SetCustomNotificationsEnabled(cfg.settings.customNotificationsEnabled);
            dg::NotificationCenter::Instance().SetBadgeEnabled(cfg.settings.dockBadgeEnabled);
            dg::NotificationCenter::Instance().SetDoNotDisturb(cfg.settings.doNotDisturb);
            if (cfg.settings.desktopWidgetsEnabled != prevWidgets) {
                widgets.SetEnabled(cfg.settings.desktopWidgetsEnabled);
            }
            auto buildBarOpts = [](const dg::AppSettings& s) {
                dg::MenuBarOptions o;
                o.showWeather = s.topBarShowWeather;
                o.showNetwork = s.topBarShowNetwork;
                o.showVolume = s.topBarShowVolume;
                o.showBattery = s.topBarShowBattery;
                o.showIme = s.topBarShowIme;
                o.showSeconds = s.topBarShowSeconds;
                o.hideOnFullscreen = s.topBarHideOnFullscreen;
                return o;
            };
            if (cfg.settings.topMenuBar != prevBar) {
                if (cfg.settings.topMenuBar) {
                    if (!menubar.Handle()) {
                        menubar.SetOptions(buildBarOpts(cfg.settings), false);
                        menubar.Initialize(hInstance, curDark, /*registerAppBar=*/true, /*showWindow=*/true, menuCbs);
                    } else {
                        menubar.SetOptions(buildBarOpts(cfg.settings), true);
                        menubar.SetVisibleForFullscreen(false);
                    }
                } else {
                    menubar.Destroy();
                }
            } else if (barOptsChanged && menubar.Handle()) {
                menubar.SetOptions(buildBarOpts(cfg.settings), true);
            }
        };
        sc.onReloadConfig = reloadAll;
        sc.onOpenConfigDir = []() {
            const auto dir = dg::ConfigStore::DefaultNativeBackupConfigPath().parent_path();
            std::filesystem::create_directories(dir);
            ShellExecuteW(nullptr, L"open", L"explorer.exe", dir.wstring().c_str(), nullptr, SW_SHOWNORMAL);
        };
        sc.onExportConfig = [&]() {
            Microsoft::WRL::ComPtr<IFileSaveDialog> dlg;
            if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
                return;
            }
            const COMDLG_FILTERSPEC filters[] = {{L"DeskGrid 备份 (*.json)", L"*.json"}};
            dlg->SetFileTypes(1, filters);
            dlg->SetDefaultExtension(L"json");
            dlg->SetTitle(L"导出 DeskGrid 配置备份");
            std::time_t now = std::time(nullptr);
            std::tm tmLocal{};
            localtime_s(&tmLocal, &now);
            wchar_t defaultName[64]{};
            swprintf_s(defaultName, L"DeskGrid-Backup-%04d%02d%02d.json",
                       tmLocal.tm_year + 1900, tmLocal.tm_mon + 1, tmLocal.tm_mday);
            dlg->SetFileName(defaultName);

            if (SUCCEEDED(dlg->Show(settingsWin.Handle()))) {
                Microsoft::WRL::ComPtr<IShellItem> item;
                if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                    PWSTR pathPtr = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pathPtr)) && pathPtr) {
                        const std::filesystem::path savePath(pathPtr);
                        CoTaskMemFree(pathPtr);
                        try {
                            syncFromDock();
                            nlohmann::json bundle = {
                                {"format", "deskgrid-backup"},
                                {"version", 2},
                                {"config", nlohmann::json::parse(dg::ConfigStore::Serialize(cfg, 0))},
                            };
                            const std::filesystem::path wPath(dg::DesktopWidgetsManager::StateFilePath());
                            if (std::filesystem::exists(wPath)) {
                                std::ifstream winIn(wPath, std::ios::binary);
                                if (winIn.is_open()) {
                                    nlohmann::json wJson;
                                    winIn >> wJson;
                                    bundle["widgetsState"] = std::move(wJson);
                                }
                            }
                            std::ofstream out(savePath, std::ios::binary | std::ios::trunc);
                            if (out.is_open()) {
                                const std::string text = bundle.dump(2);
                                out.write(text.data(), static_cast<std::streamsize>(text.size()));
                                out.close();
                                settingsWin.ShowToast(true, L"配置备份已导出", savePath.filename().wstring());
                            } else {
                                settingsWin.ShowToast(false, L"导出失败", L"无法写入目标文件，请检查目录权限");
                            }
                        } catch (...) {
                            settingsWin.ShowToast(false, L"导出失败", L"生成备份数据时发生错误");
                        }
                    }
                }
            }
            if (settingsWin.Handle() && settingsWin.IsVisible()) {
                SetForegroundWindow(settingsWin.Handle());
            }
        };
        sc.onImportConfig = [&]() {
            Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
            if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
                return;
            }
            const COMDLG_FILTERSPEC filters[] = {{L"DeskGrid 备份 (*.json)", L"*.json"}};
            dlg->SetFileTypes(1, filters);
            dlg->SetTitle(L"导入 DeskGrid 配置备份");
            DWORD opts = 0;
            dlg->GetOptions(&opts);
            dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);

            if (SUCCEEDED(dlg->Show(settingsWin.Handle()))) {
                Microsoft::WRL::ComPtr<IShellItem> item;
                if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                    PWSTR pathPtr = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pathPtr)) && pathPtr) {
                        const std::filesystem::path loadPath(pathPtr);
                        CoTaskMemFree(pathPtr);
                        try {
                            std::ifstream in(loadPath, std::ios::binary);
                            std::ostringstream ss;
                            ss << in.rdbuf();
                            const nlohmann::json root = nlohmann::json::parse(ss.str());
                            std::string cfgText;
                            const nlohmann::json* widgetsStatePtr = nullptr;
                            if (root.is_object() && root.value("format", "") == "deskgrid-backup" &&
                                root.contains("config") && root["config"].is_object()) {
                                cfgText = root["config"].dump();
                                if (root.contains("widgetsState") && root["widgetsState"].is_object()) {
                                    widgetsStatePtr = &root["widgetsState"];
                                }
                            } else {
                                cfgText = ss.str();
                            }

                            dg::AppConfig imported;
                            std::string parseErr;
                            if (!dg::ConfigStore::Parse(cfgText, imported, &parseErr)) {
                                settingsWin.ShowToast(false, L"备份文件无效", L"文件格式不正确，未改动当前配置");
                            } else {
                                cfg = std::move(imported);
                                dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
                                if (widgetsStatePtr) {
                                    const std::filesystem::path wPath(dg::DesktopWidgetsManager::StateFilePath());
                                    std::filesystem::create_directories(wPath.parent_path());
                                    std::ofstream wOut(wPath, std::ios::binary | std::ios::trunc);
                                    if (wOut.is_open()) {
                                        const std::string wt = widgetsStatePtr->dump(2);
                                        wOut.write(wt.data(), static_cast<std::streamsize>(wt.size()));
                                    }
                                }
                                dg::TaskbarShield::Instance().SetHidden(cfg.settings.hideTaskbar);
                                ApplyLaunchAtLogin(cfg.settings.launchAtLogin);
                                applyGlobalHotkeys();
                                dg::FileIndex::Instance().Configure(cfg.settings.indexDrives, cfg.settings.indexExcludedDirs);
                                dg::FileIndex::Instance().RebuildNow();
                                dock.ReloadConfig(cfg);
                                const bool curDark = dock.IsDarkTheme();
                                dg::MenuBarOptions barOpts;
                                barOpts.showWeather = cfg.settings.topBarShowWeather;
                                barOpts.showNetwork = cfg.settings.topBarShowNetwork;
                                barOpts.showVolume = cfg.settings.topBarShowVolume;
                                barOpts.showBattery = cfg.settings.topBarShowBattery;
                                barOpts.showIme = cfg.settings.topBarShowIme;
                                barOpts.showSeconds = cfg.settings.topBarShowSeconds;
                                barOpts.hideOnFullscreen = cfg.settings.topBarHideOnFullscreen;
                                if (cfg.settings.topMenuBar) {
                                    menubar.SetOptions(barOpts, false);
                                    if (!menubar.Handle()) {
                                        menubar.Initialize(hInstance, curDark, true, true, menuCbs);
                                    } else {
                                        menubar.SetDarkTheme(curDark, true);
                                        menubar.SetOptions(barOpts, true);
                                    }
                                } else {
                                    menubar.Destroy();
                                }
                                widgets.Destroy();
                                dg::DesktopWidgetsCallbacks wCbs;
                                wCbs.onOpenWeatherLocation = [&]() {
                                    if (menubar.Handle()) menubar.OpenWeatherLocationPicker();
                                };
                                wCbs.onCardVisibilityChanged = [&]() {
                                    settingsWin.RefreshIfVisible();
                                };
                                widgets.Initialize(hInstance, curDark, cfg.settings.desktopWidgetsEnabled, std::move(wCbs));
                                settingsWin.UpdateTheme(curDark);
                                settingsWin.UpdateSettingsSnapshot(cfg.settings);
                                settingsWin.ShowToast(true, L"配置已导入并生效", loadPath.filename().wstring());
                            }
                        } catch (...) {
                            settingsWin.ShowToast(false, L"导入失败", L"读取或解析备份文件失败，未改动当前配置");
                        }
                    }
                }
            }
            if (settingsWin.Handle() && settingsWin.IsVisible()) {
                SetForegroundWindow(settingsWin.Handle());
            }
        };
        sc.onBrowseOrganizeDir = [&]() {
            Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) && dlg) {
                DWORD opts = 0;
                dlg->GetOptions(&opts);
                dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
                dlg->SetTitle(L"选择桌面收纳目录");
                if (SUCCEEDED(dlg->Show(settingsWin.Handle()))) {
                    Microsoft::WRL::ComPtr<IShellItem> item;
                    if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                        PWSTR pathPtr = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pathPtr)) && pathPtr) {
                            cfg.settings.organizeStorageDir = dg::AppLauncher::WideToUtf8(pathPtr);
                            CoTaskMemFree(pathPtr);
                            syncFromDock();
                            dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
                            dock.ReloadConfig(cfg);
                            settingsWin.UpdateSettingsSnapshot(cfg.settings);
                        }
                    }
                }
                if (settingsWin.Handle() && settingsWin.IsVisible()) {
                    SetForegroundWindow(settingsWin.Handle());
                }
            }
        };
        sc.onResetOrganizeDir = [&]() {
            cfg.settings.organizeStorageDir.clear();
            syncFromDock();
            dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
            dock.ReloadConfig(cfg);
            settingsWin.UpdateSettingsSnapshot(cfg.settings);
        };
        sc.getWidgetCardEnabled = [&](int kindIdx) {
            return widgets.IsCardEnabled(static_cast<dg::WidgetKind>(kindIdx));
        };
        sc.onWidgetCardToggled = [&](int kindIdx, bool enabled) {
            widgets.SetCardEnabled(static_cast<dg::WidgetKind>(kindIdx), enabled);
        };
        sc.onResetWidgetsLayout = [&]() {
            widgets.ResetDefaultPositions();
        };
        sc.getIndexedCount = []() { return dg::FileIndex::Instance().IndexedCount(); };
        sc.isIndexScanning = []() { return dg::FileIndex::Instance().IsScanning(); };
        sc.isIndexWatching = []() { return dg::FileIndex::Instance().IsWatching(); };
        sc.onRebuildIndex = [&]() {
            dg::FileIndex::Instance().Configure(cfg.settings.indexDrives, cfg.settings.indexExcludedDirs);
            dg::FileIndex::Instance().RebuildNow();
        };
        sc.onAddIndexExcludeDir = [&]() {
            Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) && dlg) {
                DWORD opts = 0;
                dlg->GetOptions(&opts);
                dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
                dlg->SetTitle(L"选择要排除索引的文件夹");
                if (SUCCEEDED(dlg->Show(settingsWin.Handle()))) {
                    Microsoft::WRL::ComPtr<IShellItem> item;
                    if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                        PWSTR pathPtr = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pathPtr)) && pathPtr) {
                            std::string utf8 = dg::AppLauncher::WideToUtf8(pathPtr);
                            CoTaskMemFree(pathPtr);
                            while (utf8.size() > 3 && (utf8.back() == '\\' || utf8.back() == '/')) utf8.pop_back();
                            if (!utf8.empty() &&
                                std::find(cfg.settings.indexExcludedDirs.begin(), cfg.settings.indexExcludedDirs.end(), utf8) == cfg.settings.indexExcludedDirs.end()) {
                                cfg.settings.indexExcludedDirs.push_back(std::move(utf8));
                                syncFromDock();
                                dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
                                dg::FileIndex::Instance().Configure(cfg.settings.indexDrives, cfg.settings.indexExcludedDirs);
                                dg::FileIndex::Instance().RebuildNow();
                                settingsWin.UpdateSettingsSnapshot(cfg.settings);
                            }
                        }
                    }
                }
                if (settingsWin.Handle() && settingsWin.IsVisible()) {
                    SetForegroundWindow(settingsWin.Handle());
                }
            }
        };
        sc.onRemoveIndexExcludeDir = [&](int idx) {
            if (idx >= 0 && static_cast<size_t>(idx) < cfg.settings.indexExcludedDirs.size()) {
                cfg.settings.indexExcludedDirs.erase(cfg.settings.indexExcludedDirs.begin() + idx);
                syncFromDock();
                dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
                dg::FileIndex::Instance().Configure(cfg.settings.indexDrives, cfg.settings.indexExcludedDirs);
                dg::FileIndex::Instance().RebuildNow();
                settingsWin.UpdateSettingsSnapshot(cfg.settings);
            }
        };
        sc.getDisplayHz = [&]() { return dock.DisplayRefreshHz(); };
        sc.getEffectiveIconSize = [&]() { return dock.LastBaseSize(); };
        sc.getPrivateMemMB = []() {
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
            return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        };
        sc.onCheckUpdate = [&]() {
            dg::UpdateChecker::Instance().CheckAsync(notifyHostHwnd, kMsgUpdateCheckDone, /*userInitiated=*/true);
        };
        sc.onOpenUpdateDownload = []() {
            dg::UpdateChecker::Instance().OpenDownloadPage();
        };
        sc.onOpenWebsite = []() {
            ShellExecuteW(nullptr, L"open", dg::UpdateChecker::kOfficialWebsiteUrl, nullptr, nullptr, SW_SHOWNORMAL);
        };
        settingsWin.ShowOrFocus(hInstance, cfg.settings, dock.IsDarkTheme(), std::move(sc));
    };

    dock.SetThemeChangedCallback([&](bool isDark) {
        menubar.SetDarkTheme(isDark, true);
        widgets.SetDarkTheme(isDark, true);
        settingsWin.UpdateTheme(isDark);
        spotlightWin.UpdateTheme(isDark);
    });
    dock.SetFullscreenChangedCallback([&](bool hideMenuBar) {
        menubar.SetVisibleForFullscreen(hideMenuBar);
    });
    dock.SetDisplayEnvironmentChangedCallback([&]() {
        if (menubar.Handle()) {
            menubar.OnDisplayOrDpiChanged(true);
        }
        widgets.OnDisplayOrDpiChanged();
    });
    dock.SetReloadCallback(reloadAll);
    dock.SetOpenSettingsCallback(openSettings);
    bool cleanUninstallOnExit = false;
    std::optional<dg::SystemPowerAction> pendingPowerAction;
    dock.SetRestoreTaskbarCallback([&]() {
        dg::TaskbarShield::Instance().ForceRestoreIfCloaked();
        cfg.settings.hideTaskbar = false;
        syncFromDock();
        dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
        settingsWin.UpdateSettingsSnapshot(cfg.settings);
    });
    dock.SetCleanUninstallCallback([&]() {
        cleanUninstallOnExit = true;
        PostQuitMessage(0);
    });
    dock.SetAdjustingSettingsCallback([&]() { return settingsWin.IsDraggingSlider(); });

    // Off-screen prepare Dock & MenuBar first, then reveal all UI surfaces together in one clean pass.
    if (!dock.Initialize(hInstance, cfg, /*showWindow=*/false, /*addTrayIcon=*/true)) {
        dg::Logger::Instance().Error("Failed to initialize DockWindow");
        dg::TaskbarShield::Instance().Restore();
        if (comOwned) OleUninitialize();
        return 2;
    }

    menuCbs.onThemeChanged = [&](bool isDark) {
        dock.SetDarkTheme(isDark);
        widgets.SetDarkTheme(isDark, true);
        settingsWin.UpdateTheme(isDark);
        spotlightWin.UpdateTheme(isDark);
        notifBanner.SetDarkTheme(isDark);
    };
    menuCbs.onHideTaskbarChanged = [&](bool hide) {
        cfg.settings.hideTaskbar = hide;
        dg::TaskbarShield::Instance().SetHidden(hide);
        settingsWin.UpdateSettingsSnapshot(cfg.settings);
    };
    menuCbs.onDndChanged = [&](bool dnd) {
        cfg.settings.doNotDisturb = dnd;
        if (dnd) notifBanner.ClearAll();
        syncFromDock();
        dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
    };
    menuCbs.onReloadConfig = reloadAll;
    menuCbs.onOpenSettings = openSettings;
    menuCbs.onWeatherUpdated = [&]() {
        widgets.RefreshWeather();
    };
    menuCbs.onSelfTrayContextMenu = [&](POINT anchorPt) {
        dock.ShowTrayContextMenu(&anchorPt);
    };
    menuCbs.onSystemPowerAction = [&](dg::SystemPowerAction action) {
        if (action == dg::SystemPowerAction::Sleep) {
            dg::SystemStatus::Instance().ExecutePowerAction(action);
            return;
        }
        pendingPowerAction = action;
        PostQuitMessage(0);
    };
    menuCbs.onQuit = []() {
        PostQuitMessage(0);
    };
    menuCbs.getDisplayHz = [&]() { return dock.DisplayRefreshHz(); };
    menuCbs.getTargetHz = [&]() { return dock.TargetRefreshHz(); };
    menuCbs.getDivisor = [&]() { return dock.EffectiveDivisor(); };
    menuCbs.getTaskbarHidden = []() { return dg::TaskbarShield::Instance().IsHidden(); };

    if (cfg.settings.topMenuBar) {
        dg::MenuBarOptions initBarOpts;
        initBarOpts.showWeather = cfg.settings.topBarShowWeather;
        initBarOpts.showNetwork = cfg.settings.topBarShowNetwork;
        initBarOpts.showVolume = cfg.settings.topBarShowVolume;
        initBarOpts.showBattery = cfg.settings.topBarShowBattery;
        initBarOpts.showIme = cfg.settings.topBarShowIme;
        initBarOpts.showSeconds = cfg.settings.topBarShowSeconds;
        initBarOpts.hideOnFullscreen = cfg.settings.topBarHideOnFullscreen;
        menubar.SetOptions(initBarOpts, false);
        menubar.Initialize(hInstance, dock.IsDarkTheme(), /*registerAppBar=*/true, /*showWindow=*/false, menuCbs);
    }

    // Atomic single-frame reveal of prepared Dock & MenuBar, followed by pre-rendered desktop widgets.
    dock.RevealPrepared();
    if (cfg.settings.topMenuBar) {
        menubar.RevealPrepared();
    }
    dg::DesktopWidgetsCallbacks widgetCbs;
    widgetCbs.onOpenWeatherLocation = [&]() {
        if (menubar.Handle()) {
            menubar.OpenWeatherLocationPicker();
        }
    };
    widgetCbs.onCardVisibilityChanged = [&]() {
        settingsWin.RefreshIfVisible();
    };
    widgets.Initialize(hInstance, dock.IsDarkTheme(), cfg.settings.desktopWidgetsEnabled, std::move(widgetCbs));
    dg::DesktopOrganizer::Instance().SetRestoreLifecycleCallbacks(
        [&]() { widgets.BeginOrganizerRestore(); },
        [&](int restored) { widgets.EndOrganizerRestore(restored > 0); });

    // Start verified Windows 10 Notification takeover + Dock unread badges.
    notifBanner.Create(ctx, hInstance, dock.IsDarkTheme());
    notifBanner.SetOnActivate([](const dg::AppNotification& n) {
        dg::NotificationCenter::Instance().ActivateNotification(n);
    });
    dg::NotificationCenter::Instance().SetCustomNotificationsEnabled(cfg.settings.customNotificationsEnabled);
    dg::NotificationCenter::Instance().SetBadgeEnabled(cfg.settings.dockBadgeEnabled);
    dg::NotificationCenter::Instance().SetDoNotDisturb(cfg.settings.doNotDisturb);
    dg::NotificationCenter::Instance().SetAppPathResolver([&](const std::wstring& exeStem) -> std::wstring {
        const std::wstring want = dg::NotificationCenter::NormalizeKey(exeStem);
        if (want.empty()) return {};
        for (const auto& it : dock.CurrentItems()) {
            const std::wstring wPath = dg::AppLauncher::Utf8ToWide(it.path);
            const std::wstring wName = dg::AppLauncher::Utf8ToWide(it.name);
            if (dg::NotificationCenter::NormalizeKey(wPath) == want ||
                dg::NotificationCenter::NormalizeKey(wName) == want) {
                return wPath;
            }
        }
        return {};
    });
    dg::NotificationCenter::Instance().SetCallbacks(
        [&](const dg::AppNotification& n) {
            if (cfg.settings.customNotificationsEnabled &&
                !dg::NotificationCenter::Instance().IsDoNotDisturb()) {
                notifBanner.PushNotification(n);
                dock.TriggerBadgeBounceForApp(!n.exeStem.empty() ? n.exeStem : n.appName);
            }
        },
        [&]() {
            dock.RefreshNotificationBadges();
            if (menubar.Handle()) {
                menubar.RefreshStateAndDraw(true);
            }
        });
    if (notifyHostHwnd) {
        dg::NotificationCenter::Instance().Start(notifyHostHwnd);
        SetTimer(notifyHostHwnd, kTimerStartupUpdate, 10000, nullptr);
    }

    applyGlobalHotkeys();
    dg::FileIndex::Instance().Configure(cfg.settings.indexDrives, cfg.settings.indexExcludedDirs);
    dg::FileIndex::Instance().StartBackgroundScan();

    auto openSpotlight = [&]() {
        dg::SpotlightCallbacks spCbs;
        spCbs.onOpenSettings = openSettings;
        spCbs.onToggleTheme = [&]() {
            const bool nextDark = !dock.IsDarkTheme();
            cfg.settings.theme = nextDark ? "dark" : "light";
            syncFromDock();
            dg::ConfigStore::SaveToPath(dg::ConfigStore::DefaultNativeBackupConfigPath(), cfg);
            dock.SetDarkTheme(nextDark);
            menubar.SetDarkTheme(nextDark, true);
            widgets.SetDarkTheme(nextDark, true);
            settingsWin.UpdateTheme(nextDark);
            settingsWin.UpdateSettingsSnapshot(cfg.settings);
            spotlightWin.UpdateTheme(nextDark);
        };
        spCbs.onResetWidgets = [&]() {
            widgets.ResetDefaultPositions();
        };
        spCbs.onOpenOrganizer = [&]() {
            dock.ToggleOrganizerPopup();
        };
        spCbs.onEmptyTrash = []() {
            SHEmptyRecycleBinW(nullptr, nullptr, 0);
        };
        spCbs.getDockItems = [&]() {
            return dock.CurrentItems();
        };
        spotlightWin.ShowOrToggle(hInstance, dock.IsDarkTheme(), cfg.settings.spotlightShortcut, std::move(spCbs));
    };
    dock.SetOpenSpotlightCallback(openSpotlight);

    HANDLE waitTimer = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS);
    auto sleepRemainingSec = [&](double sec) {
        if (sec <= 0.0002) return;
        if (waitTimer) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(sec * 10000000.0);
            if (SetWaitableTimer(waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(waitTimer, 50);
                return;
            }
        }
        if (sec >= 0.001) {
            Sleep(static_cast<DWORD>(sec * 1000.0));
        }
    };

    MSG msg{};
    bool running = true;
    auto lastTick = std::chrono::steady_clock::now();
    auto safeDispatch = [](const MSG& m) {
        try {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        } catch (const std::exception& ex) {
            dg::Logger::Instance().Error(std::string("Uncaught exception in message loop: ") + ex.what());
        } catch (...) {
            dg::Logger::Instance().Error("Uncaught unknown exception in message loop");
        }
    };

    auto isAnyAnimating = [&]() {
        return dock.IsAnimating() || notifBanner.IsAnimating();
    };

    while (running) {
        if (!isAnyAnimating()) {
            const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
            if (gm <= 0) break;
            if (msg.message == WM_HOTKEY) {
                if (msg.wParam == kHotkeyOpenSettings) openSettings();
                else if (msg.wParam == kHotkeyDockReveal) dock.ToggleRevealByHotkey();
                else if (msg.wParam == kHotkeySpotlight) openSpotlight();
                lastTick = std::chrono::steady_clock::now();
                continue;
            }
            safeDispatch(msg);
            lastTick = std::chrono::steady_clock::now();
            continue;
        }

        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            if (msg.message == WM_HOTKEY) {
                if (msg.wParam == kHotkeyOpenSettings) openSettings();
                else if (msg.wParam == kHotkeyDockReveal) dock.ToggleRevealByHotkey();
                else if (msg.wParam == kHotkeySpotlight) openSpotlight();
                continue;
            }
            safeDispatch(msg);
        }
        if (!running) break;

        const auto frameStart = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(frameStart - lastTick).count();
        lastTick = frameStart;

        if (dock.IsAnimating()) dock.StepFrame(dt);
        if (notifBanner.IsAnimating()) notifBanner.StepAnimation(dt);

        if (isAnyAnimating()) {
            const int divisor = (std::max)(1, dock.EffectiveDivisor());
            bool synced = false;
            if (dock.ShouldUseDwmFlush()) {
                synced = true;
                for (int k = 0; k < divisor && running && isAnyAnimating(); ++k) {
                    if (FAILED(DwmFlush())) {
                        synced = false;
                        break;
                    }
                    if (k + 1 < divisor) {
                        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                            if (msg.message == WM_QUIT) {
                                running = false;
                                break;
                            }
                            if (msg.message == WM_HOTKEY) {
                                if (msg.wParam == kHotkeyOpenSettings) openSettings();
                                else if (msg.wParam == kHotkeyDockReveal) dock.ToggleRevealByHotkey();
                                else if (msg.wParam == kHotkeySpotlight) openSpotlight();
                                continue;
                            }
                            safeDispatch(msg);
                        }
                    }
                }
            }
            if (!synced && running && isAnyAnimating()) {
                const double workSec = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - frameStart).count();
                const double budgetSec = 1.0 / (std::max)(1.0, dock.TargetRefreshHz());
                sleepRemainingSec(budgetSec - workSec);
            }
        }
    }

    if (waitTimer) {
        CloseHandle(waitTimer);
    }

    // Strict shutdown teardown order: destroy notification banner & restore native Toast window FIRST.
    dg::UpdateChecker::Instance().Stop();
    notifBanner.Destroy();
    dg::NotificationCenter::Instance().Stop();
    if (notifyHostHwnd) {
        KillTimer(notifyHostHwnd, kTimerStartupUpdate);
        SetWindowLongPtrW(notifyHostHwnd, GWLP_USERDATA, 0);
        DestroyWindow(notifyHostHwnd);
        notifyHostHwnd = nullptr;
    }
    UnregisterHotKey(nullptr, kHotkeyOpenSettings);
    UnregisterHotKey(nullptr, kHotkeyDockReveal);
    UnregisterHotKey(nullptr, kHotkeySpotlight);
    // Strict shutdown order: stop background file indexer -> destroy Spotlight, Settings & Widgets -> remove top AppBar FIRST -> restore Windows taskbar -> restore organized desktop items -> destroy Dock.
    dg::DesktopOrganizer::Instance().SetRestoreLifecycleCallbacks(nullptr, nullptr);
    dg::FileIndex::Instance().Stop();
    spotlightWin.Destroy();
    settingsWin.Destroy();
    widgets.Destroy();
    menubar.Destroy();
    dg::TaskbarShield::Instance().Restore();
    if (!dg::DesktopOrganizer::Instance().Entries().empty() ||
        dg::DesktopOrganizer::Instance().HasHiddenSystemIcons()) {
        const auto exitEntries = dg::DesktopOrganizer::Instance().Entries();
        const int restored = dg::DesktopOrganizer::Instance().RestoreAllToDesktop(/*allowElevation=*/false);
        if (!cleanUninstallOnExit) {
            if (restored > 0) {
                dock.PurgeOrganizedItems(exitEntries);
                dg::DesktopOrganizer::Instance().SetRestoreOrganizedOnStartup(true);
            }
            dg::Logger::Instance().Info("Restored " + std::to_string(restored) + " organized desktop items on exit");
        }
    }
    dock.Destroy();
    if (cleanUninstallOnExit) {
        PerformCleanUninstallArtifacts(cfg.settings.organizeStorageDir, /*scheduleSelfDelete=*/true);
    }

    if (pendingPowerAction.has_value()) {
        dg::SystemStatus::Instance().ExecutePowerAction(*pendingPowerAction);
    }

    if (comOwned) OleUninitialize();
    return 0;
}
