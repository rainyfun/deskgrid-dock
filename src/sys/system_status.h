#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "sys/icon_loader.h"

namespace dg {

struct VolumeState {
    bool ok = false;
    int volume = 0; // 0..100
    bool muted = false;
};

struct BatteryState {
    bool hasBattery = false;
    int percent = 100;
    bool charging = false;
    bool acOnline = true;
    int remainingSec = -1;
    std::string powerPlan = "balanced"; // "saver" | "balanced" | "performance"
};

struct WifiNetworkEntry {
    std::wstring ssid;
    std::string ssidUtf8;
    std::wstring profileName;
    int signalQuality = 0; // 0..100
    bool secured = false;
    bool hasProfile = false;
    bool connected = false;
    DWORD authAlgo = 0;   // DOT11_AUTH_ALGORITHM
    DWORD cipherAlgo = 0; // DOT11_CIPHER_ALGORITHM
};

struct NetworkState {
    bool connected = false;
    std::string type = "offline"; // "wifi" | "ethernet" | "offline"
    std::wstring adapterName;
    std::wstring ipv4;

    bool ethernetConnected = false;
    std::wstring ethernetAdapter;
    std::wstring ethernetIpv4;

    bool hasWifiHardware = false;
    bool wifiRadioOn = false;
    bool wifiConnected = false;
    std::wstring wifiSsid;
    int wifiSignal = 0;
    std::wstring wifiAdapterName;
    std::wstring wifiIpv4;
    GUID wifiInterfaceGuid{};
};

enum class SystemPowerAction {
    Sleep,
    LogOff,
    Restart,
    ShutDown,
};

struct ImeState {
    bool isChinese = false;
    std::wstring label = L"英";
};

struct TrayIconEntry {
    std::string id;
    HWND ownerHwnd = nullptr;
    DWORD ownerPid = 0;
    UINT uID = 0;
    UINT uCallbackMessage = 0;
    UINT uVersion = 0;
    HICON hIcon = nullptr;
    std::wstring tooltip;
    std::wstring label;
    std::wstring exePath;
    std::string source; // "overflow" | "tray" | "win11-uia" | "win11-reg" | "self"
    std::wstring win11RegSubkey;
    bool isUiaTray = false;
    IconPixels icon;
};

class SystemStatus {
public:
    static SystemStatus& Instance();

    VolumeState GetVolumeState(bool force = false);
    VolumeState SetVolumeLevel(int percent);
    VolumeState SetVolumeMuted(bool muted);

    BatteryState GetBatteryState();
    bool SetPowerPlan(const std::string& plan);

    NetworkState GetNetworkState(bool force = false);
    std::vector<WifiNetworkEntry> ListWifiNetworks(bool triggerScan = false);
    bool SetWifiRadioEnabled(bool on);
    bool ConnectWifiSavedOrOpen(const WifiNetworkEntry& net, std::wstring* errorOut = nullptr);
    bool ConnectWifiWithPassword(const WifiNetworkEntry& net, const std::wstring& password, std::wstring* errorOut = nullptr);
    bool DisconnectWifi();
    bool ForgetWifiNetwork(const std::wstring& ssid, const std::wstring& profileName = L"");
    static const wchar_t* WifiSignalLabel(int signalQuality);

    ImeState GetImeState(HWND externalFgHwnd);
    bool ToggleIme(HWND externalFgHwnd);

    std::vector<TrayIconEntry> ListTrayIcons(bool force = false, bool withIcons = false);
    static std::wstring ResolveNotifyIconExePath(const std::wstring& rawPath);
    void SetSelfTrayIcon(HWND ownerHwnd, UINT uID, UINT uCallbackMessage, const std::wstring& tooltip);
    void ClearSelfTrayIcon();
    bool ActivateTrayIcon(const TrayIconEntry& entry, bool rightClick, const POINT* anchorScreenPt = nullptr);
    bool WakeTrayEntry(HWND ownerHwnd, DWORD ownerPid, UINT uID, UINT uCallbackMsg, UINT uVersion);
    bool WakeTrayResidentApp(const std::wstring& resolvedExePath, const std::wstring& appName);
    const TrayIconEntry* FindTrayIconForExe(
        const std::vector<TrayIconEntry>& cache,
        const std::wstring& resolvedExePath,
        const std::wstring& exeBaseLower);
    std::vector<TrayIconEntry> FindAllTrayIconsForExe(
        const std::vector<TrayIconEntry>& cache,
        const std::wstring& resolvedExePath,
        const std::wstring& exeBaseLower);
    void OpenNativeTrayOverflow();

    std::wstring GetActiveAppName(HWND fgHwnd, DWORD selfPid);
    bool ToggleShowDesktop(DWORD selfPid);
    bool IsDesktopShown() const { return desktopShown_; }
    void OpenMsSettings(const wchar_t* uri);
    bool ExecutePowerAction(SystemPowerAction action);

private:
    SystemStatus() = default;

    std::vector<TrayIconEntry> ReadToolbarRaw(HWND tbHwnd, const char* source);
    IconPixels ExtractTrayIconPixels(const TrayIconEntry& entry);

    VolumeState volumeCache_{};
    ULONGLONG volumeCacheAt_ = 0;

    NetworkState netCache_{};
    ULONGLONG netCacheAt_ = 0;

    std::string powerPlanCache_ = "balanced";
    ULONGLONG powerPlanAt_ = 0;

    std::vector<TrayIconEntry> trayCache_;
    std::string trayCountSig_;
    ULONGLONG trayCacheAt_ = 0;

    HWND selfTrayHwnd_ = nullptr;
    UINT selfTrayUid_ = 0;
    UINT selfTrayCallbackMsg_ = 0;
    std::wstring selfTrayTooltip_;

    std::vector<HWND> minimizedForDesktop_;
    bool desktopShown_ = false;
};

} // namespace dg
