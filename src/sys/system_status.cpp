#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "sys/system_status.h"

#include <ShlObj.h>
#include <TlHelp32.h>
#include <UIAutomation.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <endpointvolume.h>
#include <imm.h>
#include <mmdeviceapi.h>
#include <powrprof.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wlanapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <unordered_set>

#include "sys/app_launcher.h"

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kTbGetButton = 0x0417;
constexpr UINT kTbButtonCount = 0x0418;
constexpr BYTE kTbStateHidden = 0x08;
constexpr DWORD kProcessVmAll = 0x0038;
constexpr UINT kNinSelect = 0x0400;
constexpr UINT kImcGetConversionMode = 0x0001;
constexpr UINT kImcSetConversionMode = 0x0002;
constexpr DWORD kImeCmodeNative = 0x0001;

// Power scheme GUIDs (standard Windows).
const GUID kGuidPowerSaver = {0xA1841308, 0x3541, 0x4FAB, {0xBC, 0x81, 0xF7, 0x15, 0x56, 0xF2, 0x0B, 0x4A}};
const GUID kGuidBalanced   = {0x381B4222, 0xF694, 0x41F0, {0x96, 0x85, 0xFF, 0x5B, 0xB2, 0x60, 0xDF, 0x2E}};
const GUID kGuidHighPerf   = {0x8C5E7FDA, 0xE8BF, 0x4A96, {0x9A, 0x85, 0xA6, 0xE2, 0x3A, 0x8C, 0x63, 0x5C}};

std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

std::wstring QueryProcessPath(DWORD pid) {
    if (!pid) return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD sz = static_cast<DWORD>(std::size(buf));
    std::wstring out;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz) && sz > 0) {
        out.assign(buf, sz);
    }
    CloseHandle(h);
    return out;
}

bool IsRedundantSystemTrayItem(const std::wstring& tooltip, const std::wstring& exePath) {
    const std::wstring base = AppLauncher::LowerBaseName(exePath);
    if (base != L"explorer.exe") return false;
    const std::wstring low = ToLowerW(tooltip);
    static const wchar_t* kRedundant[] = {
        L"扬声器", L"音量", L"volume", L"speakers",
        L"电量", L"电池", L"battery", L"power",
        L"网络", L"internet", L"wi-fi", L"wlan", L"以太网", L"ethernet",
        L"麦克风", L"microphone", L"立即开会", L"meet now",
    };
    for (const wchar_t* kw : kRedundant) {
        if (low.find(kw) != std::wstring::npos) return true;
    }
    return false;
}

std::wstring ShortTrayLabel(const std::wstring& tooltip, const std::wstring& exePath) {
    std::wstring firstLine;
    size_t start = 0;
    while (start < tooltip.size()) {
        const size_t end = tooltip.find_first_of(L"\r\n", start);
        std::wstring seg = (end == std::wstring::npos) ? tooltip.substr(start) : tooltip.substr(start, end - start);
        while (!seg.empty() && std::iswspace(seg.front())) seg.erase(seg.begin());
        while (!seg.empty() && std::iswspace(seg.back())) seg.pop_back();
        if (!seg.empty()) {
            firstLine = std::move(seg);
            break;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }

    if (firstLine.empty() && !exePath.empty()) {
        firstLine = std::filesystem::path(exePath).stem().wstring();
    }
    if (firstLine.empty()) firstLine = L"后台应用";

    // Strip common status suffixes like " - 不需要执行操作" or account IDs like ": 303429994"
    const size_t dash = firstLine.find(L" - 不需要执行操作");
    if (dash != std::wstring::npos) firstLine.resize(dash);
    const size_t dashEn = firstLine.find(L" - No actions needed");
    if (dashEn != std::wstring::npos) firstLine.resize(dashEn);
    const size_t colon = firstLine.find_first_of(L":：");
    if (colon != std::wstring::npos && colon > 0 && colon + 1 < firstLine.size()) {
        const std::wstring after = firstLine.substr(colon + 1);
        const bool looksNumeric = std::any_of(after.begin(), after.end(), [](wchar_t c) { return std::iswdigit(c); });
        if (looksNumeric) firstLine.resize(colon);
    }
    while (!firstLine.empty() && std::iswspace(firstLine.back())) firstLine.pop_back();
    if (firstLine.find(L"Windows 安全中心") == 0) {
        firstLine = L"安全中心";
    }
    if (firstLine.size() > 11) {
        firstLine = firstLine.substr(0, 10) + L"…";
    }
    return firstLine;
}

std::wstring GetFileDescriptionW(const std::wstring& exePath) {
    if (exePath.empty()) return {};
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
    if (size == 0) return {};
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(exePath.c_str(), 0, size, data.data())) return {};

    struct LangAndCodePage { WORD wLanguage; WORD wCodePage; };
    LangAndCodePage* lpTranslate = nullptr;
    UINT cbTranslate = 0;
    if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation",
                       reinterpret_cast<LPVOID*>(&lpTranslate), &cbTranslate) &&
        cbTranslate >= sizeof(LangAndCodePage) && lpTranslate) {
        wchar_t subBlock[128]{};
        swprintf_s(subBlock, L"\\StringFileInfo\\%04x%04x\\FileDescription",
                   lpTranslate[0].wLanguage, lpTranslate[0].wCodePage);
        wchar_t* desc = nullptr;
        UINT descLen = 0;
        if (VerQueryValueW(data.data(), subBlock, reinterpret_cast<LPVOID*>(&desc), &descLen) &&
            desc && descLen > 0 && desc[0] != L'\0') {
            return std::wstring(desc);
        }
    }
    return {};
}

bool WithEndpointVolume(const std::function<bool(IAudioEndpointVolume*)>& fn) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator)))) {
        return false;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
        return false;
    }
    ComPtr<IAudioEndpointVolume> epVol;
    if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(epVol.GetAddressOf())))) {
        return false;
    }
    return fn(epVol.Get());
}

bool RenderHIconDualBuffer(HICON hIcon, int size, IconPixels& out) {
    if (!hIcon || size <= 0) return false;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size;
    bmi.bmiHeader.biHeight = -size;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDC = GetDC(nullptr);
    HDC dcB = CreateCompatibleDC(screenDC);
    HDC dcW = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);

    void* bitsB = nullptr;
    void* bitsW = nullptr;
    HBITMAP bmB = CreateDIBSection(dcB, &bmi, DIB_RGB_COLORS, &bitsB, nullptr, 0);
    HBITMAP bmW = CreateDIBSection(dcW, &bmi, DIB_RGB_COLORS, &bitsW, nullptr, 0);

    bool ok = false;
    if (dcB && dcW && bmB && bmW && bitsB && bitsW) {
        HGDIOBJ oldB = SelectObject(dcB, bmB);
        HGDIOBJ oldW = SelectObject(dcW, bmW);
        const size_t bytes = static_cast<size_t>(size) * static_cast<size_t>(size) * 4;
        std::memset(bitsB, 0x00, bytes);
        std::memset(bitsW, 0xFF, bytes);

        if (DrawIconEx(dcB, 0, 0, hIcon, size, size, 0, nullptr, DI_NORMAL)) {
            DrawIconEx(dcW, 0, 0, hIcon, size, size, 0, nullptr, DI_NORMAL);
            const auto* pb = static_cast<const uint8_t*>(bitsB);
            const auto* pw = static_cast<const uint8_t*>(bitsW);
            std::vector<uint8_t> res(bytes);
            bool anyVisible = false;
            for (size_t i = 0; i < bytes; i += 4) {
                const int db = static_cast<int>(pw[i]) - static_cast<int>(pb[i]);
                const int dg = static_cast<int>(pw[i + 1]) - static_cast<int>(pb[i + 1]);
                const int dr = static_cast<int>(pw[i + 2]) - static_cast<int>(pb[i + 2]);
                const int alpha = std::clamp(255 - (db + dg + dr) / 3, 0, 255);
                if (alpha > 0) anyVisible = true;
                res[i]     = static_cast<uint8_t>((std::min)(static_cast<int>(pb[i]), alpha));
                res[i + 1] = static_cast<uint8_t>((std::min)(static_cast<int>(pb[i + 1]), alpha));
                res[i + 2] = static_cast<uint8_t>((std::min)(static_cast<int>(pb[i + 2]), alpha));
                res[i + 3] = static_cast<uint8_t>(alpha);
            }
            if (anyVisible) {
                out.width = size;
                out.height = size;
                out.bgra = std::move(res);
                ok = true;
            }
        }

        SelectObject(dcB, oldB);
        SelectObject(dcW, oldW);
    }

    if (bmB) DeleteObject(bmB);
    if (bmW) DeleteObject(bmW);
    if (dcB) DeleteDC(dcB);
    if (dcW) DeleteDC(dcW);
    return ok;
}

bool SameGuid(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::wstring XmlEscape(const std::wstring& in) {
    std::wstring out;
    out.reserve(in.size() + 8);
    for (wchar_t ch : in) {
        switch (ch) {
            case L'&':  out += L"&amp;"; break;
            case L'<':  out += L"&lt;"; break;
            case L'>':  out += L"&gt;"; break;
            case L'"':  out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default:    out.push_back(ch); break;
        }
    }
    return out;
}

std::wstring Utf8BytesToWide(const UCHAR* data, ULONG len) {
    if (!data || len == 0) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), nullptr, 0);
    if (needed > 0) {
        std::wstring out(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), out.data(), needed);
        return out;
    }
    // Fallback to ACP if SSID bytes are non-UTF8.
    const int acp = MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), nullptr, 0);
    if (acp > 0) {
        std::wstring out(static_cast<size_t>(acp), L'\0');
        MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), out.data(), acp);
        return out;
    }
    return {};
}

std::wstring BuildWlanProfileXml(const WifiNetworkEntry& net, const std::wstring& password) {
    const std::wstring ssidEsc = XmlEscape(net.ssid);
    const std::wstring passEsc = XmlEscape(password);

    const bool isOpen = (!net.secured || net.authAlgo == DOT11_AUTH_ALGO_80211_OPEN);
    if (isOpen) {
        return L"<?xml version=\"1.0\"?>"
               L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">"
               L"<name>" + ssidEsc + L"</name>"
               L"<SSIDConfig><SSID><name>" + ssidEsc + L"</name></SSID></SSIDConfig>"
               L"<connectionType>ESS</connectionType>"
               L"<connectionMode>auto</connectionMode>"
               L"<MSM><security><authEncryption>"
               L"<authentication>open</authentication>"
               L"<encryption>none</encryption>"
               L"<useOneX>false</useOneX>"
               L"</authEncryption></security></MSM></WLANProfile>";
    }

    std::wstring authStr = L"WPA2PSK";
    if (net.authAlgo == DOT11_AUTH_ALGO_WPA3_SAE) authStr = L"WPA3SAE";
    else if (net.authAlgo == DOT11_AUTH_ALGO_WPA_PSK) authStr = L"WPAPSK";

    std::wstring encStr = (net.cipherAlgo == DOT11_CIPHER_ALGO_TKIP) ? L"TKIP" : L"AES";

    return L"<?xml version=\"1.0\"?>"
           L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">"
           L"<name>" + ssidEsc + L"</name>"
           L"<SSIDConfig><SSID><name>" + ssidEsc + L"</name></SSID></SSIDConfig>"
           L"<connectionType>ESS</connectionType>"
           L"<connectionMode>auto</connectionMode>"
           L"<MSM><security><authEncryption>"
           L"<authentication>" + authStr + L"</authentication>"
           L"<encryption>" + encStr + L"</encryption>"
           L"<useOneX>false</useOneX>"
           L"</authEncryption><sharedKey>"
           L"<keyType>passPhrase</keyType>"
           L"<protected>false</protected>"
           L"<keyMaterial>" + passEsc + L"</keyMaterial>"
           L"</sharedKey></security></MSM></WLANProfile>";
}

bool OpenFirstWlanInterface(HANDLE& hClientOut, GUID& guidOut, std::wstring* descOut = nullptr) {
    hClientOut = nullptr;
    DWORD negotiated = 0;
    if (WlanOpenHandle(2, nullptr, &negotiated, &hClientOut) != ERROR_SUCCESS || !hClientOut) {
        return false;
    }
    PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
    if (WlanEnumInterfaces(hClientOut, nullptr, &pIfList) != ERROR_SUCCESS || !pIfList || pIfList->dwNumberOfItems == 0) {
        if (pIfList) WlanFreeMemory(pIfList);
        WlanCloseHandle(hClientOut, nullptr);
        hClientOut = nullptr;
        return false;
    }
    guidOut = pIfList->InterfaceInfo[0].InterfaceGuid;
    if (descOut) *descOut = pIfList->InterfaceInfo[0].strInterfaceDescription;
    WlanFreeMemory(pIfList);
    return true;
}

} // namespace

SystemStatus& SystemStatus::Instance() {
    static SystemStatus inst;
    return inst;
}

VolumeState SystemStatus::GetVolumeState(bool force) {
    const ULONGLONG now = GetTickCount64();
    if (!force && volumeCacheAt_ != 0 && (now - volumeCacheAt_ < 2500)) {
        return volumeCache_;
    }

    VolumeState st{};
    const bool ok = WithEndpointVolume([&](IAudioEndpointVolume* ep) {
        float lvl = 0.0f;
        BOOL muted = FALSE;
        const HRESULT hrV = ep->GetMasterVolumeLevelScalar(&lvl);
        const HRESULT hrM = ep->GetMute(&muted);
        if (FAILED(hrV) && FAILED(hrM)) return false;
        st.ok = true;
        st.volume = std::clamp(static_cast<int>(std::round(lvl * 100.0f)), 0, 100);
        st.muted = (muted != FALSE);
        return true;
    });
    if (!ok) {
        st = VolumeState{false, volumeCache_.volume, volumeCache_.muted};
    }
    volumeCache_ = st;
    volumeCacheAt_ = now;
    return st;
}

VolumeState SystemStatus::SetVolumeLevel(int percent) {
    const int clamped = std::clamp(percent, 0, 100);
    const float scalar = static_cast<float>(clamped) / 100.0f;
    VolumeState st{false, clamped, false};
    WithEndpointVolume([&](IAudioEndpointVolume* ep) {
        ep->SetMasterVolumeLevelScalar(scalar, nullptr);
        if (clamped > 0) {
            BOOL muted = FALSE;
            if (SUCCEEDED(ep->GetMute(&muted)) && muted) {
                ep->SetMute(FALSE, nullptr);
            }
        }
        BOOL mutedAfter = FALSE;
        ep->GetMute(&mutedAfter);
        st.ok = true;
        st.muted = (mutedAfter != FALSE);
        return true;
    });
    volumeCache_ = st;
    volumeCacheAt_ = GetTickCount64();
    return st;
}

VolumeState SystemStatus::SetVolumeMuted(bool muted) {
    VolumeState st = volumeCache_;
    WithEndpointVolume([&](IAudioEndpointVolume* ep) {
        ep->SetMute(muted ? TRUE : FALSE, nullptr);
        float lvl = 0.0f;
        ep->GetMasterVolumeLevelScalar(&lvl);
        st.ok = true;
        st.volume = std::clamp(static_cast<int>(std::round(lvl * 100.0f)), 0, 100);
        st.muted = muted;
        return true;
    });
    volumeCache_ = st;
    volumeCacheAt_ = GetTickCount64();
    return st;
}

BatteryState SystemStatus::GetBatteryState() {
    BatteryState st{};
    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps)) {
        st.acOnline = (sps.ACLineStatus == 1);
        const bool noBat = (sps.BatteryFlag == 128 || sps.BatteryLifePercent == 255);
        st.hasBattery = !noBat;
        if (st.hasBattery) {
            st.percent = std::clamp(static_cast<int>(sps.BatteryLifePercent), 0, 100);
            st.charging = (sps.ACLineStatus == 1 && ((sps.BatteryFlag & 8) != 0 || st.percent < 100));
            if (sps.BatteryLifeTime != 0xFFFFFFFF) {
                st.remainingSec = static_cast<int>(sps.BatteryLifeTime);
            }
        }
    }

    const ULONGLONG now = GetTickCount64();
    if (powerPlanAt_ == 0 || (now - powerPlanAt_ > 5000)) {
        GUID* activeGuid = nullptr;
        if (PowerGetActiveScheme(nullptr, &activeGuid) == ERROR_SUCCESS && activeGuid) {
            if (SameGuid(*activeGuid, kGuidPowerSaver)) {
                powerPlanCache_ = "saver";
            } else if (SameGuid(*activeGuid, kGuidHighPerf)) {
                powerPlanCache_ = "performance";
            } else {
                powerPlanCache_ = "balanced";
            }
            LocalFree(activeGuid);
        }
        powerPlanAt_ = now;
    }
    st.powerPlan = powerPlanCache_;
    return st;
}

bool SystemStatus::SetPowerPlan(const std::string& plan) {
    const GUID* guid = &kGuidBalanced;
    if (plan == "saver") guid = &kGuidPowerSaver;
    else if (plan == "performance") guid = &kGuidHighPerf;

    const DWORD err = PowerSetActiveScheme(nullptr, guid);
    if (err == ERROR_SUCCESS) {
        powerPlanCache_ = plan;
        powerPlanAt_ = GetTickCount64();
        return true;
    }
    return false;
}

namespace {

bool IsVirtualAdapter(const wchar_t* friendlyName, const wchar_t* description) {
    std::wstring combined;
    if (friendlyName) {
        combined += friendlyName;
        combined.push_back(L' ');
    }
    if (description) {
        combined += description;
    }
    const std::wstring low = ToLowerW(std::move(combined));
    static const wchar_t* kVirtualKeywords[] = {
        L"vethernet", L"hyper-v", L"vmware", L"vmnet", L"virtualbox", L"vbox",
        L"wsl", L"docker", L"tailscale", L"zerotier", L"wireguard", L"wintun",
        L"tap-windows", L"bluetooth", L"npcap", L"virtual",
    };
    for (const wchar_t* kw : kVirtualKeywords) {
        if (low.find(kw) != std::wstring::npos) return true;
    }
    return false;
}

bool HasIpv4Gateway(PIP_ADAPTER_ADDRESSES addr) {
    if (!addr) return false;
    auto* gw = addr->FirstGatewayAddress;
    while (gw) {
        if (gw->Address.lpSockaddr && gw->Address.lpSockaddr->sa_family == AF_INET) {
            auto* sin = reinterpret_cast<sockaddr_in*>(gw->Address.lpSockaddr);
            if (sin->sin_addr.s_addr != 0) return true;
        }
        gw = gw->Next;
    }
    return false;
}

} // namespace

NetworkState SystemStatus::GetNetworkState(bool force) {
    const ULONGLONG now = GetTickCount64();
    if (!force && netCacheAt_ != 0 && (now - netCacheAt_ < 4000)) {
        return netCache_;
    }

    NetworkState out{};

    // 1. Inspect physical Ethernet & Wi-Fi IPv4 adapters via GetAdaptersAddresses (exclude virtual NICs,
    //    prefer adapters with a real IPv4 default gateway and lowest Ipv4Metric).
    constexpr ULONG kAdapterFlags =
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG bufLen = 16384;
    std::vector<BYTE> buf(bufLen);
    DWORD ret = GetAdaptersAddresses(
        AF_INET,
        kAdapterFlags,
        nullptr,
        reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
        &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        ret = GetAdaptersAddresses(
            AF_INET,
            kAdapterFlags,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
            &bufLen);
    }

    if (ret == NO_ERROR) {
        int bestEthGw = -1;
        ULONG bestEthMetric = UINT_MAX;
        int bestWifiGw = -1;
        ULONG bestWifiMetric = UINT_MAX;

        auto* addr = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        while (addr) {
            if (addr->OperStatus == IfOperStatusUp &&
                addr->IfType != IF_TYPE_SOFTWARE_LOOPBACK &&
                addr->IfType != IF_TYPE_TUNNEL &&
                !IsVirtualAdapter(addr->FriendlyName, addr->Description)) {
                std::wstring ipv4;
                auto* ua = addr->FirstUnicastAddress;
                while (ua) {
                    if (ua->Address.lpSockaddr && ua->Address.lpSockaddr->sa_family == AF_INET) {
                        auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
                        wchar_t ipBuf[64]{};
                        if (InetNtopW(AF_INET, &sin->sin_addr, ipBuf, 64)) {
                            ipv4 = ipBuf;
                            if (ipv4.rfind(L"169.254.", 0) != 0) break;
                        }
                    }
                    ua = ua->Next;
                }
                if (!ipv4.empty() && ipv4.rfind(L"169.254.", 0) != 0) {
                    const int gwScore = HasIpv4Gateway(addr) ? 1 : 0;
                    const ULONG metric = addr->Ipv4Metric;
                    if (addr->IfType == IF_TYPE_IEEE80211) {
                        if (gwScore > bestWifiGw || (gwScore == bestWifiGw && metric < bestWifiMetric)) {
                            bestWifiGw = gwScore;
                            bestWifiMetric = metric;
                            out.wifiConnected = true;
                            out.wifiAdapterName = addr->FriendlyName ? addr->FriendlyName : L"WLAN";
                            out.wifiIpv4 = ipv4;
                        }
                    } else if (addr->IfType == IF_TYPE_ETHERNET_CSMACD) {
                        if (gwScore > bestEthGw || (gwScore == bestEthGw && metric < bestEthMetric)) {
                            bestEthGw = gwScore;
                            bestEthMetric = metric;
                            out.ethernetConnected = true;
                            out.ethernetAdapter = addr->FriendlyName ? addr->FriendlyName : L"以太网";
                            out.ethernetIpv4 = ipv4;
                        }
                    }
                }
            }
            addr = addr->Next;
        }
    }

    // 2. Dynamically detect real Wi-Fi hardware & radio state via Windows Native WLAN API.
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    std::wstring ifDesc;
    if (OpenFirstWlanInterface(hWlan, ifGuid, &ifDesc)) {
        out.hasWifiHardware = true;
        out.wifiInterfaceGuid = ifGuid;
        if (out.wifiAdapterName.empty()) out.wifiAdapterName = ifDesc;

        // Query radio on/off state.
        DWORD dataSize = 0;
        PWLAN_RADIO_STATE pRadio = nullptr;
        if (WlanQueryInterface(hWlan, &ifGuid, wlan_intf_opcode_radio_state, nullptr,
                               &dataSize, reinterpret_cast<PVOID*>(&pRadio), nullptr) == ERROR_SUCCESS &&
            pRadio) {
            bool hwOn = true;
            bool swOn = true;
            if (pRadio->dwNumberOfPhys > 0) {
                hwOn = (pRadio->PhyRadioState[0].dot11HardwareRadioState != dot11_radio_state_off);
                swOn = (pRadio->PhyRadioState[0].dot11SoftwareRadioState != dot11_radio_state_off);
            }
            out.wifiRadioOn = hwOn && swOn;
            WlanFreeMemory(pRadio);
        }

        // Query active SSID & signal if connected.
        PWLAN_CONNECTION_ATTRIBUTES pConn = nullptr;
        if (WlanQueryInterface(hWlan, &ifGuid, wlan_intf_opcode_current_connection, nullptr,
                               &dataSize, reinterpret_cast<PVOID*>(&pConn), nullptr) == ERROR_SUCCESS &&
            pConn) {
            if (pConn->isState == wlan_interface_state_connected) {
                out.wifiConnected = true;
                out.wifiSsid = Utf8BytesToWide(
                    pConn->wlanAssociationAttributes.dot11Ssid.ucSSID,
                    pConn->wlanAssociationAttributes.dot11Ssid.uSSIDLength);
                out.wifiSignal = static_cast<int>(pConn->wlanAssociationAttributes.wlanSignalQuality);
            }
            WlanFreeMemory(pConn);
        }

        WlanCloseHandle(hWlan, nullptr);
    }

    // 3. Populate primary summary fields (Ethernet preferred when both connected).
    if (out.ethernetConnected) {
        out.connected = true;
        out.type = "ethernet";
        out.adapterName = out.ethernetAdapter;
        out.ipv4 = out.ethernetIpv4;
    } else if (out.wifiConnected) {
        out.connected = true;
        out.type = "wifi";
        out.adapterName = out.wifiSsid.empty() ? out.wifiAdapterName : out.wifiSsid;
        out.ipv4 = out.wifiIpv4;
    } else {
        out.connected = false;
        out.type = "offline";
    }

    netCache_ = out;
    netCacheAt_ = now;
    return out;
}

std::vector<WifiNetworkEntry> SystemStatus::ListWifiNetworks(bool triggerScan) {
    std::vector<WifiNetworkEntry> results;
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    if (!OpenFirstWlanInterface(hWlan, ifGuid)) {
        return results;
    }

    if (triggerScan) {
        WlanScan(hWlan, &ifGuid, nullptr, nullptr, nullptr);
    }

    PWLAN_AVAILABLE_NETWORK_LIST pList = nullptr;
    const DWORD rc = WlanGetAvailableNetworkList(
        hWlan,
        &ifGuid,
        WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES,
        nullptr,
        &pList);

    if (rc == ERROR_SUCCESS && pList) {
        std::unordered_map<std::wstring, WifiNetworkEntry> dedup;
        for (DWORD i = 0; i < pList->dwNumberOfItems; ++i) {
            const WLAN_AVAILABLE_NETWORK& n = pList->Network[i];
            if (n.dot11Ssid.uSSIDLength == 0) continue; // skip hidden blank SSIDs

            WifiNetworkEntry entry;
            entry.ssid = Utf8BytesToWide(n.dot11Ssid.ucSSID, n.dot11Ssid.uSSIDLength);
            if (entry.ssid.empty()) continue;
            entry.ssidUtf8 = AppLauncher::WideToUtf8(entry.ssid);
            entry.profileName = n.strProfileName;
            entry.signalQuality = std::clamp(static_cast<int>(n.wlanSignalQuality), 0, 100);
            entry.secured = (n.bSecurityEnabled != FALSE);
            entry.hasProfile = ((n.dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) != 0);
            entry.connected = ((n.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0);
            entry.authAlgo = static_cast<DWORD>(n.dot11DefaultAuthAlgorithm);
            entry.cipherAlgo = static_cast<DWORD>(n.dot11DefaultCipherAlgorithm);

            auto it = dedup.find(entry.ssid);
            if (it == dedup.end()) {
                dedup[entry.ssid] = std::move(entry);
            } else {
                auto& cur = it->second;
                const bool replace =
                    (entry.connected && !cur.connected) ||
                    (entry.connected == cur.connected && entry.hasProfile && !cur.hasProfile) ||
                    (entry.connected == cur.connected && entry.hasProfile == cur.hasProfile &&
                     entry.signalQuality > cur.signalQuality);
                if (replace) {
                    cur = std::move(entry);
                }
            }
        }
        WlanFreeMemory(pList);

        results.reserve(dedup.size());
        for (auto& kv : dedup) {
            results.push_back(std::move(kv.second));
        }

        std::sort(results.begin(), results.end(), [](const WifiNetworkEntry& a, const WifiNetworkEntry& b) {
            if (a.connected != b.connected) return a.connected > b.connected;
            if (a.hasProfile != b.hasProfile) return a.hasProfile > b.hasProfile;
            if (a.signalQuality != b.signalQuality) return a.signalQuality > b.signalQuality;
            return a.ssid < b.ssid;
        });
    }

    WlanCloseHandle(hWlan, nullptr);
    return results;
}

bool SystemStatus::SetWifiRadioEnabled(bool on) {
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    if (!OpenFirstWlanInterface(hWlan, ifGuid)) return false;

    WLAN_PHY_RADIO_STATE state{};
    state.dwPhyIndex = 0;
    state.dot11SoftwareRadioState = on ? dot11_radio_state_on : dot11_radio_state_off;
    const DWORD rc = WlanSetInterface(
        hWlan,
        &ifGuid,
        wlan_intf_opcode_radio_state,
        sizeof(state),
        &state,
        nullptr);
    WlanCloseHandle(hWlan, nullptr);
    netCacheAt_ = 0;
    return (rc == ERROR_SUCCESS);
}

bool SystemStatus::ConnectWifiSavedOrOpen(const WifiNetworkEntry& net, std::wstring* errorOut) {
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    if (!OpenFirstWlanInterface(hWlan, ifGuid)) {
        if (errorOut) *errorOut = L"未检测到 Wi-Fi 网卡";
        return false;
    }

    std::wstring profileName = net.profileName;
    if (!net.hasProfile) {
        if (net.secured) {
            WlanCloseHandle(hWlan, nullptr);
            if (errorOut) *errorOut = L"需要密码";
            return false;
        }
        const std::wstring xml = BuildWlanProfileXml(net, L"");
        DWORD reason = 0;
        const DWORD setRc = WlanSetProfile(hWlan, &ifGuid, 0, xml.c_str(), nullptr, TRUE, nullptr, &reason);
        if (setRc != ERROR_SUCCESS) {
            WlanCloseHandle(hWlan, nullptr);
            if (errorOut) *errorOut = L"写入开放网络配置失败";
            return false;
        }
        profileName = net.ssid;
    }

    WLAN_CONNECTION_PARAMETERS params{};
    params.wlanConnectionMode = wlan_connection_mode_profile;
    params.strProfile = profileName.c_str();
    params.dot11BssType = dot11_BSS_type_infrastructure;

    const DWORD rc = WlanConnect(hWlan, &ifGuid, &params, nullptr);
    WlanCloseHandle(hWlan, nullptr);
    netCacheAt_ = 0;
    if (rc != ERROR_SUCCESS && errorOut) {
        *errorOut = L"连接请求失败";
    }
    return (rc == ERROR_SUCCESS);
}

namespace {

struct WlanConnectWaitCtx {
    GUID targetIfGuid{};
    std::wstring targetSsid;
    HANDLE doneEvent = nullptr;
    std::atomic<bool> finished{false};
    std::atomic<bool> succeeded{false};
    std::atomic<DWORD> reasonCode{0};
};

VOID WINAPI WlanAcmNotifyCallback(PWLAN_NOTIFICATION_DATA data, PVOID context) {
    if (!data || !context) return;
    auto* ctx = static_cast<WlanConnectWaitCtx*>(context);
    if (data->NotificationSource != WLAN_NOTIFICATION_SOURCE_ACM) return;
    if (!SameGuid(data->InterfaceGuid, ctx->targetIfGuid)) return;

    if (data->NotificationCode == wlan_notification_acm_connection_complete) {
        DWORD reason = WLAN_REASON_CODE_SUCCESS;
        bool ssidMatch = true;
        if (data->pData && data->dwDataSize >= sizeof(WLAN_CONNECTION_NOTIFICATION_DATA)) {
            const auto* cdata = static_cast<const WLAN_CONNECTION_NOTIFICATION_DATA*>(data->pData);
            reason = cdata->wlanReasonCode;
            if (cdata->dot11Ssid.uSSIDLength > 0) {
                const std::wstring evSsid = Utf8BytesToWide(
                    cdata->dot11Ssid.ucSSID, cdata->dot11Ssid.uSSIDLength);
                if (!evSsid.empty() && evSsid != ctx->targetSsid) {
                    ssidMatch = false;
                }
            }
        }
        if (ssidMatch && !ctx->finished.exchange(true)) {
            ctx->reasonCode.store(reason);
            ctx->succeeded.store(reason == WLAN_REASON_CODE_SUCCESS);
            if (ctx->doneEvent) SetEvent(ctx->doneEvent);
        }
    } else if (data->NotificationCode == wlan_notification_acm_connection_attempt_fail) {
        DWORD reason = 1;
        bool ssidMatch = true;
        if (data->pData && data->dwDataSize >= sizeof(WLAN_CONNECTION_NOTIFICATION_DATA)) {
            const auto* cdata = static_cast<const WLAN_CONNECTION_NOTIFICATION_DATA*>(data->pData);
            reason = cdata->wlanReasonCode;
            if (cdata->dot11Ssid.uSSIDLength > 0) {
                const std::wstring evSsid = Utf8BytesToWide(
                    cdata->dot11Ssid.ucSSID, cdata->dot11Ssid.uSSIDLength);
                if (!evSsid.empty() && evSsid != ctx->targetSsid) {
                    ssidMatch = false;
                }
            }
        }
        if (ssidMatch && !ctx->finished.exchange(true)) {
            ctx->reasonCode.store(reason);
            ctx->succeeded.store(false);
            if (ctx->doneEvent) SetEvent(ctx->doneEvent);
        }
    }
}

std::wstring FormatWifiFailureReason(DWORD reasonCode, bool timedOut) {
    if (timedOut) {
        return L"连接超时，请检查密码或信号";
    }
    if (reasonCode == 0) {
        return L"无法加入此网络，请重试";
    }
    return L"密码不正确，请重试";
}

} // namespace

const wchar_t* SystemStatus::WifiSignalLabel(int signalQuality) {
    if (signalQuality >= 75) return L"信号极强";
    if (signalQuality >= 45) return L"信号良好";
    return L"信号较弱";
}

bool SystemStatus::ConnectWifiWithPassword(const WifiNetworkEntry& net, const std::wstring& password, std::wstring* errorOut) {
    if (password.empty()) {
        if (errorOut) *errorOut = L"密码不能为空";
        return false;
    }
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    if (!OpenFirstWlanInterface(hWlan, ifGuid)) {
        if (errorOut) *errorOut = L"未检测到 Wi-Fi 网卡";
        return false;
    }

    WlanConnectWaitCtx waitCtx;
    waitCtx.targetIfGuid = ifGuid;
    waitCtx.targetSsid = net.ssid;
    waitCtx.doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    DWORD prevSource = 0;
    const DWORD regRc = WlanRegisterNotification(
        hWlan,
        WLAN_NOTIFICATION_SOURCE_ACM,
        TRUE,
        &WlanAcmNotifyCallback,
        &waitCtx,
        nullptr,
        &prevSource);
    const bool hasNotify = (regRc == ERROR_SUCCESS && waitCtx.doneEvent != nullptr);

    const std::wstring xml = BuildWlanProfileXml(net, password);
    DWORD reason = 0;
    const DWORD setRc = WlanSetProfile(hWlan, &ifGuid, 0, xml.c_str(), nullptr, TRUE, nullptr, &reason);
    if (setRc != ERROR_SUCCESS) {
        if (hasNotify) {
            WlanRegisterNotification(hWlan, WLAN_NOTIFICATION_SOURCE_NONE, FALSE, nullptr, nullptr, nullptr, &prevSource);
        }
        if (waitCtx.doneEvent) CloseHandle(waitCtx.doneEvent);
        WlanCloseHandle(hWlan, nullptr);
        if (errorOut) *errorOut = L"密码格式无效，请检查后重试";
        return false;
    }

    WLAN_CONNECTION_PARAMETERS params{};
    params.wlanConnectionMode = wlan_connection_mode_profile;
    params.strProfile = net.ssid.c_str();
    params.dot11BssType = dot11_BSS_type_infrastructure;

    const DWORD connRc = WlanConnect(hWlan, &ifGuid, &params, nullptr);
    if (connRc != ERROR_SUCCESS) {
        if (!net.hasProfile) {
            WlanDeleteProfile(hWlan, &ifGuid, net.ssid.c_str(), nullptr);
        }
        if (hasNotify) {
            WlanRegisterNotification(hWlan, WLAN_NOTIFICATION_SOURCE_NONE, FALSE, nullptr, nullptr, nullptr, &prevSource);
        }
        if (waitCtx.doneEvent) CloseHandle(waitCtx.doneEvent);
        WlanCloseHandle(hWlan, nullptr);
        if (errorOut) *errorOut = L"无法发起连接，请重试";
        return false;
    }

    bool ok = false;
    bool timedOut = false;
    DWORD failReason = 0;

    if (hasNotify) {
        const DWORD waitRc = WaitForSingleObject(waitCtx.doneEvent, 8000);
        // Unregister BEFORE touching waitCtx destruction so no callback can race.
        WlanRegisterNotification(hWlan, WLAN_NOTIFICATION_SOURCE_NONE, FALSE, nullptr, nullptr, nullptr, &prevSource);
        if (waitRc == WAIT_OBJECT_0 && waitCtx.finished.load()) {
            ok = waitCtx.succeeded.load();
            failReason = waitCtx.reasonCode.load();
        } else {
            timedOut = true;
            // Final state verification in case notification arrived right at timeout.
            DWORD dataSize = 0;
            PWLAN_CONNECTION_ATTRIBUTES pConn = nullptr;
            if (WlanQueryInterface(hWlan, &ifGuid, wlan_intf_opcode_current_connection, nullptr,
                                   &dataSize, reinterpret_cast<PVOID*>(&pConn), nullptr) == ERROR_SUCCESS && pConn) {
                if (pConn->isState == wlan_interface_state_connected) {
                    const std::wstring curSsid = Utf8BytesToWide(
                        pConn->wlanAssociationAttributes.dot11Ssid.ucSSID,
                        pConn->wlanAssociationAttributes.dot11Ssid.uSSIDLength);
                    if (curSsid == net.ssid) {
                        ok = true;
                        timedOut = false;
                    }
                }
                WlanFreeMemory(pConn);
            }
        }
    } else {
        // Fallback polling if WlanRegisterNotification could not be registered.
        const ULONGLONG deadline = GetTickCount64() + 8000;
        timedOut = true;
        while (GetTickCount64() < deadline) {
            Sleep(250);
            DWORD dataSize = 0;
            PWLAN_CONNECTION_ATTRIBUTES pConn = nullptr;
            if (WlanQueryInterface(hWlan, &ifGuid, wlan_intf_opcode_current_connection, nullptr,
                                   &dataSize, reinterpret_cast<PVOID*>(&pConn), nullptr) == ERROR_SUCCESS && pConn) {
                if (pConn->isState == wlan_interface_state_connected) {
                    const std::wstring curSsid = Utf8BytesToWide(
                        pConn->wlanAssociationAttributes.dot11Ssid.ucSSID,
                        pConn->wlanAssociationAttributes.dot11Ssid.uSSIDLength);
                    if (curSsid == net.ssid) {
                        ok = true;
                        timedOut = false;
                        WlanFreeMemory(pConn);
                        break;
                    }
                }
                WlanFreeMemory(pConn);
            }
        }
    }

    if (!ok && !net.hasProfile) {
        WlanDeleteProfile(hWlan, &ifGuid, net.ssid.c_str(), nullptr);
    }
    if (waitCtx.doneEvent) CloseHandle(waitCtx.doneEvent);
    WlanCloseHandle(hWlan, nullptr);
    netCacheAt_ = 0;

    if (!ok && errorOut) {
        *errorOut = FormatWifiFailureReason(failReason, timedOut);
    }
    return ok;
}

bool SystemStatus::DisconnectWifi() {
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    if (!OpenFirstWlanInterface(hWlan, ifGuid)) return false;
    const DWORD rc = WlanDisconnect(hWlan, &ifGuid, nullptr);
    WlanCloseHandle(hWlan, nullptr);
    netCacheAt_ = 0;
    return (rc == ERROR_SUCCESS);
}

bool SystemStatus::ForgetWifiNetwork(const std::wstring& ssid, const std::wstring& profileName) {
    if (ssid.empty() && profileName.empty()) return false;
    HANDLE hWlan = nullptr;
    GUID ifGuid{};
    if (!OpenFirstWlanInterface(hWlan, ifGuid)) return false;

    // Disconnect first if currently connected to this SSID.
    if (!ssid.empty()) {
        DWORD dataSize = 0;
        PWLAN_CONNECTION_ATTRIBUTES pConn = nullptr;
        if (WlanQueryInterface(hWlan, &ifGuid, wlan_intf_opcode_current_connection, nullptr,
                               &dataSize, reinterpret_cast<PVOID*>(&pConn), nullptr) == ERROR_SUCCESS && pConn) {
            if (pConn->isState == wlan_interface_state_connected) {
                const std::wstring curSsid = Utf8BytesToWide(
                    pConn->wlanAssociationAttributes.dot11Ssid.ucSSID,
                    pConn->wlanAssociationAttributes.dot11Ssid.uSSIDLength);
                if (curSsid == ssid) {
                    WlanDisconnect(hWlan, &ifGuid, nullptr);
                }
            }
            WlanFreeMemory(pConn);
        }
    }

    const std::wstring targetProfile = !profileName.empty() ? profileName : ssid;
    DWORD rc = WlanDeleteProfile(hWlan, &ifGuid, targetProfile.c_str(), nullptr);
    if (rc != ERROR_SUCCESS && !ssid.empty() && targetProfile != ssid) {
        rc = WlanDeleteProfile(hWlan, &ifGuid, ssid.c_str(), nullptr);
    }

    WlanCloseHandle(hWlan, nullptr);
    netCacheAt_ = 0;
    return (rc == ERROR_SUCCESS);
}

ImeState SystemStatus::GetImeState(HWND externalFgHwnd) {
    ImeState st{};
    HWND target = externalFgHwnd ? externalFgHwnd : GetForegroundWindow();
    if (!target) return st;

    const DWORD tid = GetWindowThreadProcessId(target, nullptr);
    const HKL hkl = GetKeyboardLayout(tid);
    const LANGID lang = LOWORD(reinterpret_cast<uintptr_t>(hkl));
    const WORD primaryLang = PRIMARYLANGID(lang);
    const bool isCjk = (primaryLang == LANG_CHINESE);

    if (!isCjk) {
        st.isChinese = false;
        st.label = L"英";
        return st;
    }

    HWND imeWnd = ImmGetDefaultIMEWnd(target);
    if (imeWnd) {
        DWORD_PTR conv = 0;
        if (SendMessageTimeoutW(imeWnd, WM_IME_CONTROL, kImcGetConversionMode, 0,
                                SMTO_ABORTIFHUNG, 60, &conv)) {
            st.isChinese = ((conv & kImeCmodeNative) != 0);
            st.label = st.isChinese ? L"中" : L"英";
            return st;
        }
    }

    st.isChinese = true;
    st.label = L"中";
    return st;
}

bool SystemStatus::ToggleIme(HWND externalFgHwnd) {
    HWND target = externalFgHwnd ? externalFgHwnd : GetForegroundWindow();
    if (target) {
        HWND imeWnd = ImmGetDefaultIMEWnd(target);
        if (imeWnd) {
            DWORD_PTR conv = 0;
            if (SendMessageTimeoutW(imeWnd, WM_IME_CONTROL, kImcGetConversionMode, 0,
                                    SMTO_ABORTIFHUNG, 60, &conv)) {
                const DWORD_PTR nextConv = (conv & kImeCmodeNative)
                    ? (conv & ~kImeCmodeNative)
                    : (conv | kImeCmodeNative);
                SendMessageTimeoutW(imeWnd, WM_IME_CONTROL, kImcSetConversionMode, nextConv,
                                    SMTO_ABORTIFHUNG, 60, nullptr);
                return true;
            }
        }
    }

    // Fallback: synthesize Shift tap for modern Microsoft Pinyin.
    keybd_event(VK_SHIFT, 0, 0, 0);
    keybd_event(VK_SHIFT, 0, KEYEVENTF_KEYUP, 0);
    return true;
}

std::vector<TrayIconEntry> SystemStatus::ReadToolbarRaw(HWND tbHwnd, const char* source) {
    std::vector<TrayIconEntry> out;
    if (!tbHwnd) return out;

    const LRESULT count = SendMessageW(tbHwnd, kTbButtonCount, 0, 0);
    if (count <= 0 || count > 80) return out;

    DWORD explorerPid = 0;
    GetWindowThreadProcessId(tbHwnd, &explorerPid);
    if (!explorerPid) return out;

    HANDLE hProc = OpenProcess(kProcessVmAll, FALSE, explorerPid);
    if (!hProc) return out;

    void* remoteMem = VirtualAllocEx(hProc, nullptr, 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        CloseHandle(hProc);
        return out;
    }

    constexpr UINT kTbGetButtonTextW = WM_USER + 75;
    BYTE* remoteStr = static_cast<BYTE*>(remoteMem) + 64;

    BYTE tbBuf[32]{};
    BYTE tdBuf[48]{};
    wchar_t strBuf[260]{};
    SIZE_T readBytes = 0;

    for (int i = 0; i < static_cast<int>(count); ++i) {
        SendMessageW(tbHwnd, kTbGetButton, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remoteMem));
        std::memset(tbBuf, 0, sizeof(tbBuf));
        if (!ReadProcessMemory(hProc, remoteMem, tbBuf, sizeof(tbBuf), &readBytes)) continue;

        const BYTE fsState = tbBuf[8];
        if ((fsState & kTbStateHidden) != 0) continue;

        int idCommand = 0;
        uint64_t dwData = 0;
        uint64_t iString = 0;
        std::memcpy(&idCommand, tbBuf + 4, sizeof(idCommand));
        std::memcpy(&dwData, tbBuf + 16, sizeof(dwData));
        std::memcpy(&iString, tbBuf + 24, sizeof(iString));

        std::wstring tooltip;
        const LRESULT textLen = SendMessageW(
            tbHwnd, kTbGetButtonTextW,
            static_cast<WPARAM>(idCommand),
            reinterpret_cast<LPARAM>(remoteStr));
        if (textLen > 0 && textLen < 256) {
            std::memset(strBuf, 0, sizeof(strBuf));
            const SIZE_T wantBytes = (static_cast<SIZE_T>(textLen) + 1) * sizeof(wchar_t);
            if (ReadProcessMemory(hProc, remoteStr, strBuf, wantBytes, &readBytes) && readBytes >= sizeof(wchar_t)) {
                strBuf[textLen] = L'\0';
                tooltip = strBuf;
            }
        }
        if (tooltip.empty() && iString > 0xFFFF) {
            std::memset(strBuf, 0, sizeof(strBuf));
            BYTE* dst = reinterpret_cast<BYTE*>(strBuf);
            size_t totalBytes = 0;
            bool hitNull = false;
            while (totalBytes + 64 <= 512 && !hitNull) {
                SIZE_T chunkRead = 0;
                if (!ReadProcessMemory(
                        hProc,
                        reinterpret_cast<LPCVOID>(iString + totalBytes),
                        dst + totalBytes,
                        64,
                        &chunkRead) || chunkRead == 0) {
                    break;
                }
                const size_t wStart = totalBytes / sizeof(wchar_t);
                const size_t wEnd = (totalBytes + chunkRead) / sizeof(wchar_t);
                for (size_t wi = wStart; wi < wEnd; ++wi) {
                    if (strBuf[wi] == L'\0') {
                        hitNull = true;
                        break;
                    }
                }
                totalBytes += chunkRead;
            }
            strBuf[259] = L'\0';
            if (strBuf[0] != L'\0') {
                tooltip = strBuf;
            }
        }

        if (dwData <= 0xFFFF) continue;
        std::memset(tdBuf, 0, sizeof(tdBuf));
        if (!ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(dwData), tdBuf, sizeof(tdBuf), &readBytes)) continue;

        uint64_t ownerHwndVal = 0;
        uint32_t uID = 0;
        uint32_t uCallbackMessage = 0;
        uint32_t uVersion = 0;
        uint64_t hIconVal = 0;
        std::memcpy(&ownerHwndVal, tdBuf + 0, sizeof(ownerHwndVal));
        std::memcpy(&uID, tdBuf + 8, sizeof(uID));
        std::memcpy(&uCallbackMessage, tdBuf + 12, sizeof(uCallbackMessage));
        std::memcpy(&uVersion, tdBuf + 20, sizeof(uVersion));
        std::memcpy(&hIconVal, tdBuf + 24, sizeof(hIconVal));

        HWND ownerHwnd = reinterpret_cast<HWND>(ownerHwndVal);
        if (!ownerHwnd || !IsWindow(ownerHwnd)) continue;

        DWORD ownerPid = 0;
        GetWindowThreadProcessId(ownerHwnd, &ownerPid);
        const std::wstring exePath = QueryProcessPath(ownerPid);
        if (IsRedundantSystemTrayItem(tooltip, exePath)) continue;

        TrayIconEntry entry;
        entry.id = std::to_string(ownerHwndVal) + ":" + std::to_string(uID);
        entry.ownerHwnd = ownerHwnd;
        entry.ownerPid = ownerPid;
        entry.uID = uID;
        entry.uCallbackMessage = uCallbackMessage;
        entry.uVersion = uVersion;
        entry.hIcon = reinterpret_cast<HICON>(hIconVal);
        entry.tooltip = tooltip;
        entry.exePath = exePath;
        entry.source = source;
        if (ownerPid == GetCurrentProcessId()) {
            entry.label = L"DeskGrid";
        } else {
            entry.label = ShortTrayLabel(tooltip, exePath);
        }
        out.push_back(std::move(entry));
    }

    VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return out;
}

namespace {

bool ExeHasEmbeddedIcons(const std::wstring& exePath) {
    if (exePath.empty()) return false;
    return PrivateExtractIconsW(exePath.c_str(), 0, 0, 0, nullptr, nullptr, 0, 0) > 0;
}

int QueryHIconNativeSize(HICON hIcon) {
    if (!hIcon) return 32;
    ICONINFO ii{};
    if (!GetIconInfo(hIcon, &ii)) return 32;
    int sz = 0;
    if (ii.hbmColor) {
        BITMAP bm{};
        if (GetObjectW(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
            sz = (std::max)(static_cast<int>(bm.bmWidth), std::abs(static_cast<int>(bm.bmHeight)));
        }
    } else if (ii.hbmMask) {
        BITMAP bm{};
        if (GetObjectW(ii.hbmMask, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
            // Monochrome mask stores AND + XOR stacked vertically.
            sz = (std::max)(static_cast<int>(bm.bmWidth), std::abs(static_cast<int>(bm.bmHeight)) / 2);
        }
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return (sz > 0) ? sz : 32;
}

void CropPaddedTrayIcon(IconPixels& px) {
    if (!px.IsValid() || px.width <= 0 || px.height <= 0 || px.bgra.size() < static_cast<size_t>(px.width) * px.height * 4) {
        return;
    }
    int minX = px.width;
    int minY = px.height;
    int maxX = -1;
    int maxY = -1;
    for (int y = 0; y < px.height; ++y) {
        const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(px.width) * 4;
        for (int x = 0; x < px.width; ++x) {
            if (px.bgra[rowBase + static_cast<size_t>(x) * 4 + 3] >= 16) {
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
        }
    }
    if (maxX < minX || maxY < minY) return;
    const int visW = maxX - minX + 1;
    const int visH = maxY - minY + 1;
    const int visMax = (std::max)(visW, visH);
    if (visMax <= 0 || visMax * 100 >= px.width * 58) {
        return;
    }

    const int side = (std::min)((std::min)(px.width, px.height), visMax + 2);
    const int cx = (minX + maxX) / 2;
    const int cy = (minY + maxY) / 2;
    const int x0 = std::clamp(cx - side / 2, 0, px.width - side);
    const int y0 = std::clamp(cy - side / 2, 0, px.height - side);

    IconPixels cropped;
    cropped.width = side;
    cropped.height = side;
    cropped.bgra.resize(static_cast<size_t>(side) * static_cast<size_t>(side) * 4);
    const size_t srcStride = static_cast<size_t>(px.width) * 4;
    const size_t dstStride = static_cast<size_t>(side) * 4;
    for (int row = 0; row < side; ++row) {
        const size_t srcOff = (static_cast<size_t>(y0 + row) * srcStride) + static_cast<size_t>(x0) * 4;
        const size_t dstOff = static_cast<size_t>(row) * dstStride;
        std::memcpy(cropped.bgra.data() + dstOff, px.bgra.data() + srcOff, dstStride);
    }
    px = std::move(cropped);
}

bool ReadRegBinaryValue(HKEY hKey, const wchar_t* valueName, std::vector<BYTE>& out) {
    out.clear();
    DWORD type = 0;
    DWORD cb = 0;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        type != REG_BINARY || cb == 0 || cb > 512 * 1024) {
        return false;
    }
    out.resize(cb);
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, out.data(), &cb) != ERROR_SUCCESS ||
        type != REG_BINARY || cb == 0) {
        out.clear();
        return false;
    }
    out.resize(cb);
    return true;
}

bool DecodePngBytesWic(const std::vector<BYTE>& blob, IconPixels& out) {
    static const BYTE kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (blob.size() < 24) return false;
    size_t off = std::string::npos;
    for (size_t i = 0; i + sizeof(kPngSig) <= blob.size(); ++i) {
        if (std::memcmp(blob.data() + i, kPngSig, sizeof(kPngSig)) == 0) {
            off = i;
            break;
        }
    }
    if (off == std::string::npos) return false;

    const DWORD remSize = static_cast<DWORD>(blob.size() - off);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(blob.data() + off), remSize))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(
            frame.Get(), GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0 || w > 512 || h > 512) return false;

    IconPixels px;
    px.width = static_cast<int>(w);
    px.height = static_cast<int>(h);
    const UINT stride = w * 4;
    px.bgra.resize(static_cast<size_t>(stride) * h);
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(px.bgra.size()), px.bgra.data()))) {
        return false;
    }
    CropPaddedTrayIcon(px);
    if (!px.HasVisiblePixels()) return false;
    out = std::move(px);
    return true;
}

bool LoadWin11IconSnapshot(const std::wstring& regSubkey, IconPixels& out) {
    if (regSubkey.empty()) return false;
    const std::wstring fullKey = L"Control Panel\\NotifyIconSettings\\" + regSubkey;
    HKEY hSub = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, fullKey.c_str(), 0, KEY_READ, &hSub) != ERROR_SUCCESS || !hSub) {
        return false;
    }
    std::vector<BYTE> snapBytes;
    const bool ok = ReadRegBinaryValue(hSub, L"IconSnapshot", snapBytes);
    RegCloseKey(hSub);
    return ok && DecodePngBytesWic(snapBytes, out);
}

} // namespace

IconPixels SystemStatus::ExtractTrayIconPixels(const TrayIconEntry& entry) {
    IconPixels px;
    const std::wstring baseLower = AppLauncher::LowerBaseName(entry.exePath);

    // 1. Own process icon is drawn as a crisp vector macOS DeskGrid emblem directly in MenuBarWindow.
    if (entry.ownerPid == GetCurrentProcessId()) {
        return px;
    }

    // 1.5. Universal Win11 source of truth: exact live tray PNG snapshot from NotifyIconSettings.
    if (!entry.win11RegSubkey.empty() && LoadWin11IconSnapshot(entry.win11RegSubkey, px)) {
        return px;
    }

    // 2. Universal strategy (zero third-party app hardcoding):
    //    For non-generic hosts that ACTUALLY embed icon resources in their EXE, extract 96x96 HD
    //    so MenuBarWindow supersamples cleanly down to 28x28 DIP.
    //    Skip SecurityHealthSystray.exe because its live tray HICON carries dynamic green/red status.
    const bool isGenericHost =
        baseLower.empty() ||
        baseLower == L"explorer.exe" ||
        baseLower == L"svchost.exe" ||
        baseLower == L"rundll32.exe" ||
        baseLower == L"dllhost.exe" ||
        baseLower == L"applicationframehost.exe" ||
        baseLower == L"securityhealthsystray.exe";
    if (!isGenericHost && ExeHasEmbeddedIcons(entry.exePath)) {
        px = IconLoader::LoadFromPath(entry.exePath, 96);
        if (px.HasVisiblePixels()) {
            CropPaddedTrayIcon(px);
            return px;
        }
    }

    // 3. Explorer-hosted system Bluetooth / Safely Remove Hardware icons.
    if (baseLower == L"explorer.exe") {
        const std::wstring tipLow = ToLowerW(entry.tooltip);
        if (tipLow.find(L"蓝牙") != std::wstring::npos || tipLow.find(L"bluetooth") != std::wstring::npos) {
            px = IconLoader::LoadFromPath(L"C:\\Windows\\System32\\fsquirt.exe", 96);
            if (px.HasVisiblePixels()) {
                CropPaddedTrayIcon(px);
                return px;
            }
            px = IconLoader::LoadFromPath(L"C:\\Windows\\System32\\bthprops.cpl", 96);
            if (px.HasVisiblePixels()) {
                CropPaddedTrayIcon(px);
                return px;
            }
        }
        if (tipLow.find(L"安全删除") != std::wstring::npos || tipLow.find(L"safely remove") != std::wstring::npos) {
            px = IconLoader::LoadFromPath(L"C:\\Windows\\System32\\hotplug.dll", 96);
            if (px.HasVisiblePixels()) {
                CropPaddedTrayIcon(px);
                return px;
            }
        }
    }

    // 4. Live tray HICON fallback (any current or future app): extract at its EXACT native pixel size
    //    so GDI never upscales 16px/20px icons into blurry 32px/64px bitmaps.
    if (entry.hIcon) {
        const int nativeSz = std::clamp(QueryHIconNativeSize(entry.hIcon), 16, 128);
        if (RenderHIconDualBuffer(entry.hIcon, nativeSz, px) && px.HasVisiblePixels()) {
            CropPaddedTrayIcon(px);
            return px;
        }
    }
    if (!entry.exePath.empty() && ExeHasEmbeddedIcons(entry.exePath)) {
        px = IconLoader::LoadFromPath(entry.exePath, 96);
        if (px.HasVisiblePixels()) {
            CropPaddedTrayIcon(px);
        }
    }
    return px;
}

namespace {

bool IsWin11SystemTrayChromeButton(const std::wstring& name) {
    if (name.empty()) return true;
    const std::wstring lo = ToLowerW(name);
    // Skip clock/date patterns (e.g. "2027/1/1", "19:30", "1月1日")
    int digits = 0;
    for (wchar_t ch : lo) {
        if (ch >= L'0' && ch <= L'9') ++digits;
    }
    if (digits >= 4 && (lo.find(L':') != std::wstring::npos || lo.find(L'/') != std::wstring::npos ||
                        lo.find(L'月') != std::wstring::npos || lo.find(L'年') != std::wstring::npos)) {
        return true;
    }
    static const wchar_t* const kSkipTokens[] = {
        L"显示桌面", L"show desktop",
        L"显示隐藏的图标", L"show hidden icons",
        L"系统托盘溢出", L"system tray overflow",
        L"隐藏的图标", L"hidden icons",
        L"通知中心", L"notification center",
        L"没有新通知", L"no new notifications",
        L"个新通知", L"new notification",
        L"快速设置", L"quick settings",
        L"输入指示器", L"input indicator",
        L"中文模式", L"英语模式", L"拼", L"英",
        L"扬声器", L"speakers", L"音量", L"volume", L"静音", L"muted",
        L"电池", L"battery", L"电源", L"power",
        L"网络", L"network", L"internet", L"无 internet", L"wi-fi", L"以太网", L"ethernet",
        L"开始", L"start", L"搜索", L"search", L"任务视图", L"task view", L"小组件", L"widgets",
        L"触摸键盘", L"touch keyboard", L"虚拟触摸板", L"pen menu", L"copilot",
    };
    for (const wchar_t* tok : kSkipTokens) {
        if (lo == tok || (wcslen(tok) >= 3 && lo.find(tok) != std::wstring::npos)) {
            return true;
        }
    }
    return false;
}

bool InvokeWin11UiaButtonByName(const std::wstring& targetName, bool matchChevron) {
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&uia))) || !uia) {
        return false;
    }

    auto tryRoot = [&](HWND rootHwnd) -> bool {
        if (!rootHwnd || !IsWindow(rootHwnd)) return false;
        ComPtr<IUIAutomationElement> root;
        if (FAILED(uia->ElementFromHandle(rootHwnd, &root)) || !root) return false;
        VARIANT varBtn{};
        varBtn.vt = VT_I4;
        varBtn.lVal = UIA_ButtonControlTypeId;
        ComPtr<IUIAutomationCondition> cond;
        if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, varBtn, &cond)) || !cond) {
            return false;
        }
        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) || !arr) return false;
        int len = 0;
        arr->get_Length(&len);
        for (int i = 0; i < len; ++i) {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(arr->GetElement(i, &el)) || !el) continue;
            BSTR bName = nullptr;
            std::wstring nm;
            if (SUCCEEDED(el->get_CurrentName(&bName)) && bName) {
                nm.assign(bName, SysStringLen(bName));
                SysFreeString(bName);
            }
            const std::wstring lo = ToLowerW(nm);
            bool hit = false;
            if (matchChevron) {
                hit = (lo.find(L"显示隐藏的图标") != std::wstring::npos ||
                       lo.find(L"show hidden icons") != std::wstring::npos ||
                       lo.find(L"系统托盘溢出") != std::wstring::npos ||
                       lo.find(L"system tray overflow") != std::wstring::npos);
            } else {
                hit = (!targetName.empty() && nm == targetName);
            }
            if (!hit) continue;
            ComPtr<IUIAutomationInvokePattern> inv;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&inv))) && inv) {
                return SUCCEEDED(inv->Invoke());
            }
        }
        return false;
    };

    if (matchChevron) {
        return tryRoot(FindWindowW(L"Shell_TrayWnd", nullptr));
    }
    if (tryRoot(FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr))) return true;
    return tryRoot(FindWindowW(L"Shell_TrayWnd", nullptr));
}

std::wstring TrimTrayQuotesAndSpaces(std::wstring s) {
    while (!s.empty() && (std::iswspace(s.front()) || s.front() == L'"')) s.erase(s.begin());
    while (!s.empty() && (std::iswspace(s.back()) || s.back() == L'"')) s.pop_back();
    return s;
}

std::wstring ReadRegStringValue(HKEY hKey, const wchar_t* valueName) {
    DWORD type = 0;
    DWORD cb = 0;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(cb / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(hKey, valueName, nullptr, &type,
                         reinterpret_cast<LPBYTE>(buf.data()), &cb) != ERROR_SUCCESS) {
        return {};
    }
    const size_t nullPos = buf.find(L'\0');
    if (nullPos != std::wstring::npos) buf.resize(nullPos);
    return buf;
}

DWORD ReadRegDwordValue(HKEY hKey, const wchar_t* valueName, DWORD defaultValue = 0) {
    DWORD type = 0;
    DWORD val = defaultValue;
    DWORD cb = sizeof(val);
    if (RegQueryValueExW(hKey, valueName, nullptr, &type,
                         reinterpret_cast<LPBYTE>(&val), &cb) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return val;
    }
    return defaultValue;
}

bool IsIgnoredWin11NotifyHost(const std::wstring& baseLower) {
    static const wchar_t* const kIgnored[] = {
        L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe",
        L"searchhost.exe",
        L"textinputhost.exe",
        L"sihost.exe",
        L"runtimebroker.exe",
        L"applicationframehost.exe",
        L"dllhost.exe",
        L"svchost.exe",
    };
    for (const wchar_t* name : kIgnored) {
        if (baseLower == name) return true;
    }
    return false;
}

void SetTrayWindowCloak(HWND hwnd, bool cloak) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const BOOL val = cloak ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &val, sizeof(val));
    EnumChildWindows(hwnd, [](HWND child, LPARAM lp) -> BOOL {
        wchar_t cls[128]{};
        if (GetClassNameW(child, cls, static_cast<int>(std::size(cls))) > 0 &&
            wcscmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") == 0) {
            const BOOL v = (lp != 0) ? TRUE : FALSE;
            DwmSetWindowAttribute(child, DWMWA_CLOAK, &v, sizeof(v));
        }
        return TRUE;
    }, static_cast<LPARAM>(val));
}

int ScoreUiaTrayMatch(const std::wstring& uiaName, const TrayIconEntry& entry) {
    if (uiaName.empty()) return 0;
    const std::wstring nmLo = ToLowerW(uiaName);
    const std::wstring tipLo = ToLowerW(entry.tooltip);
    const std::wstring lblLo = ToLowerW(entry.label);

    std::wstring firstLo;
    size_t start = 0;
    while (start < entry.tooltip.size()) {
        const size_t end = entry.tooltip.find_first_of(L"\r\n", start);
        std::wstring seg = (end == std::wstring::npos) ? entry.tooltip.substr(start) : entry.tooltip.substr(start, end - start);
        while (!seg.empty() && std::iswspace(seg.front())) seg.erase(seg.begin());
        while (!seg.empty() && std::iswspace(seg.back())) seg.pop_back();
        if (!seg.empty()) {
            firstLo = ToLowerW(std::move(seg));
            break;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }

    std::wstring stemLo;
    if (!entry.exePath.empty()) {
        stemLo = ToLowerW(std::filesystem::path(entry.exePath).stem().wstring());
    }

    if (!tipLo.empty() && nmLo == tipLo) return 3;
    if (!firstLo.empty() && firstLo.size() >= 2 &&
        (nmLo.find(firstLo) != std::wstring::npos || firstLo.find(nmLo) != std::wstring::npos)) {
        return 2;
    }
    if (!lblLo.empty() && lblLo.size() >= 2 && lblLo != L"后台应用" &&
        (nmLo.find(lblLo) != std::wstring::npos || lblLo.find(nmLo) != std::wstring::npos)) {
        return 2;
    }
    if (stemLo.size() >= 3 && nmLo.find(stemLo) != std::wstring::npos) {
        return 1;
    }
    if (stemLo == L"securityhealthsystray" &&
        (nmLo.find(L"安全中心") != std::wstring::npos || nmLo.find(L"windows security") != std::wstring::npos)) {
        return 1;
    }
    if (stemLo == L"vmtoolsd" && nmLo.find(L"vmware") != std::wstring::npos) {
        return 1;
    }
    if (stemLo == L"explorer" &&
        (tipLo.find(L"安全删除") != std::wstring::npos || tipLo.find(L"safely remove") != std::wstring::npos) &&
        (nmLo.find(L"安全删除") != std::wstring::npos || nmLo.find(L"safely remove") != std::wstring::npos)) {
        return 1;
    }
    return 0;
}

void FindBestUiaTrayButton(
    IUIAutomation* uia,
    HWND rootHwnd,
    const TrayIconEntry& entry,
    bool requireNotifyIconPeer,
    ComPtr<IUIAutomationElement>& bestEl,
    int& bestScore) {
    if (!uia || !rootHwnd || !IsWindow(rootHwnd)) return;

    std::vector<HWND> roots;
    roots.push_back(rootHwnd);
    EnumChildWindows(rootHwnd, [](HWND child, LPARAM lp) -> BOOL {
        wchar_t cls[128]{};
        if (GetClassNameW(child, cls, static_cast<int>(std::size(cls))) > 0 &&
            wcscmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") == 0) {
            reinterpret_cast<std::vector<HWND>*>(lp)->push_back(child);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&roots));

    VARIANT varBtn{};
    varBtn.vt = VT_I4;
    varBtn.lVal = UIA_ButtonControlTypeId;
    ComPtr<IUIAutomationCondition> cond;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, varBtn, &cond)) || !cond) {
        return;
    }

    for (HWND r : roots) {
        ComPtr<IUIAutomationElement> rootEl;
        if (FAILED(uia->ElementFromHandle(r, &rootEl)) || !rootEl) continue;
        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(rootEl->FindAll(TreeScope_Descendants, cond.Get(), &arr)) || !arr) continue;
        int len = 0;
        arr->get_Length(&len);
        for (int i = 0; i < len; ++i) {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(arr->GetElement(i, &el)) || !el) continue;

            BSTR bAutoId = nullptr;
            std::wstring autoIdLo;
            if (SUCCEEDED(el->get_CurrentAutomationId(&bAutoId)) && bAutoId) {
                autoIdLo = ToLowerW(std::wstring(bAutoId, SysStringLen(bAutoId)));
                SysFreeString(bAutoId);
            }
            BSTR bClassName = nullptr;
            std::wstring clsLo;
            if (SUCCEEDED(el->get_CurrentClassName(&bClassName)) && bClassName) {
                clsLo = ToLowerW(std::wstring(bClassName, SysStringLen(bClassName)));
                SysFreeString(bClassName);
            }
            if (autoIdLo.rfind(L"appid:", 0) == 0 || clsLo.rfind(L"taskbar.", 0) == 0) {
                continue;
            }
            if (requireNotifyIconPeer) {
                if (clsLo.find(L"notifyicon") == std::wstring::npos &&
                    autoIdLo.find(L"notifyitemicon") == std::wstring::npos) {
                    continue;
                }
            }

            BSTR bName = nullptr;
            std::wstring nm;
            if (SUCCEEDED(el->get_CurrentName(&bName)) && bName) {
                nm.assign(bName, SysStringLen(bName));
                SysFreeString(bName);
            }
            if (IsWin11SystemTrayChromeButton(nm)) continue;
            const int sc = ScoreUiaTrayMatch(nm, entry);
            if (sc > bestScore) {
                bestScore = sc;
                bestEl = el;
            }
        }
    }
}

bool InvokeWin11UiaTrayAction(const TrayIconEntry& entry, bool rightClick, const POINT* anchorScreenPt) {
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&uia))) || !uia) {
        return false;
    }

    auto dispatchEl = [&](IUIAutomationElement* el) -> bool {
        if (!el) return false;
        AllowSetForegroundWindow(entry.ownerPid ? entry.ownerPid : ASFW_ANY);
        if (rightClick) {
            ComPtr<IUIAutomationElement3> el3;
            if (SUCCEEDED(el->QueryInterface(IID_PPV_ARGS(&el3))) && el3) {
                return SUCCEEDED(el3->ShowContextMenu());
            }
            return false;
        }
        ComPtr<IUIAutomationInvokePattern> inv;
        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&inv))) && inv) {
            return SUCCEEDED(inv->Invoke());
        }
        return false;
    };

    // Pass 1: Zero awakening (check visible overflow island + Shell_TrayWnd notify icons).
    {
        ComPtr<IUIAutomationElement> bestEl;
        int bestScore = 0;
        HWND hOvVis = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
        if (hOvVis && IsWindowVisible(hOvVis)) {
            FindBestUiaTrayButton(uia.Get(), hOvVis, entry, false, bestEl, bestScore);
        }
        HWND trayVis = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (trayVis) {
            FindBestUiaTrayButton(uia.Get(), trayVis, entry, true, bestEl, bestScore);
        }
        if (bestScore >= 1 && dispatchEl(bestEl.Get())) {
            return true;
        }
    }

    // Pass 2: Invisible DWM-cloaked awakening of TopLevelWindowForOverflowXamlIsland.
    {
        HWND hOv = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
        if (!hOv) {
            InvokeWin11UiaButtonByName(L"", /*matchChevron=*/true);
            for (int i = 0; i < 4 && !hOv; ++i) {
                Sleep(40);
                hOv = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
            }
        }
        if (hOv) {
            const bool wasVis = (IsWindowVisible(hOv) != FALSE);
            RECT origRc{};
            GetWindowRect(hOv, &origRc);
            SetTrayWindowCloak(hOv, true);
            bool moved = false;
            if (anchorScreenPt) {
                SetWindowPos(hOv, nullptr, anchorScreenPt->x - 40, anchorScreenPt->y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                moved = true;
            }
            ShowWindowAsync(hOv, SW_SHOWNOACTIVATE);

            ComPtr<IUIAutomationElement> bestEl;
            int bestScore = 0;
            for (int i = 0; i < 5; ++i) {
                FindBestUiaTrayButton(uia.Get(), hOv, entry, false, bestEl, bestScore);
                if (bestScore >= 1) break;
                Sleep(40);
            }
            bool ok = false;
            if (bestScore >= 1) {
                ok = dispatchEl(bestEl.Get());
                if (ok) Sleep(50);
            }
            if (!wasVis) {
                ShowWindowAsync(hOv, SW_HIDE);
            }
            if (moved) {
                SetWindowPos(hOv, nullptr, origRc.left, origRc.top, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            SetTrayWindowCloak(hOv, false);
            if (ok) return true;
        }
    }

    // Pass 3: Invisible DWM-cloaked awakening of Shell_TrayWnd (for promoted icons when taskbar is hidden).
    {
        HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (tray && !IsWindowVisible(tray)) {
            SetTrayWindowCloak(tray, true);
            ShowWindowAsync(tray, SW_SHOWNOACTIVATE);

            ComPtr<IUIAutomationElement> bestEl;
            int bestScore = 0;
            for (int i = 0; i < 3; ++i) {
                FindBestUiaTrayButton(uia.Get(), tray, entry, true, bestEl, bestScore);
                if (bestScore >= 1) break;
                Sleep(40);
            }
            bool ok = false;
            if (bestScore >= 1) {
                ok = dispatchEl(bestEl.Get());
                if (ok) Sleep(50);
            }
            // Keep DWMWA_CLOAK = TRUE because TaskbarShield owns the hidden taskbar.
            ShowWindowAsync(tray, SW_HIDE);
            if (ok) return true;
        }
    }

    return false;
}

std::vector<TrayIconEntry> ReadWin11NotifyIconRegistryItems(bool withIcons) {
    std::vector<TrayIconEntry> out;

    DWORD mySess = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &mySess)) {
        mySess = 0;
    }

    // Snapshot running processes strictly in the current user session.
    std::unordered_map<std::wstring, std::vector<DWORD>> byFullPath;
    std::unordered_map<std::wstring, std::vector<std::pair<DWORD, std::wstring>>> byBaseName;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                DWORD pSess = 0;
                if (!ProcessIdToSessionId(pe.th32ProcessID, &pSess) || pSess != mySess) continue;
                const std::wstring fp = QueryProcessPath(pe.th32ProcessID);
                if (fp.empty()) continue;
                const std::wstring fullLo = ToLowerW(fp);
                const std::wstring baseLo = AppLauncher::LowerBaseName(fp);
                byFullPath[fullLo].push_back(pe.th32ProcessID);
                if (!baseLo.empty()) {
                    byBaseName[baseLo].emplace_back(pe.th32ProcessID, fp);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    HKEY hRoot = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hRoot) != ERROR_SUCCESS || !hRoot) {
        return out;
    }

    struct SubkeyInfo {
        std::wstring name;
        FILETIME lastWrite{};
    };
    std::vector<SubkeyInfo> subkeys;
    for (DWORD idx = 0;; ++idx) {
        wchar_t keyName[256]{};
        DWORD keyLen = static_cast<DWORD>(std::size(keyName));
        FILETIME ft{};
        const LONG rc = RegEnumKeyExW(hRoot, idx, keyName, &keyLen, nullptr, nullptr, nullptr, &ft);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS) continue;
        subkeys.push_back({std::wstring(keyName, keyLen), ft});
    }

    std::sort(subkeys.begin(), subkeys.end(), [](const SubkeyInfo& a, const SubkeyInfo& b) {
        return CompareFileTime(&a.lastWrite, &b.lastWrite) > 0; // newest first
    });

    const DWORD selfPid = GetCurrentProcessId();
    std::unordered_set<std::wstring> seenExeUid;
    std::unordered_map<std::wstring, size_t> usedCountPerExe;

    for (const auto& sk : subkeys) {
        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hRoot, sk.name.c_str(), 0, KEY_READ, &hSub) != ERROR_SUCCESS || !hSub) {
            continue;
        }
        const std::wstring rawExe = ReadRegStringValue(hSub, L"ExecutablePath");
        const std::wstring initTip = ReadRegStringValue(hSub, L"InitialTooltip");
        const UINT uid = static_cast<UINT>(ReadRegDwordValue(hSub, L"UID", 0));
        std::vector<BYTE> snapBytes;
        if (withIcons) {
            ReadRegBinaryValue(hSub, L"IconSnapshot", snapBytes);
        }
        RegCloseKey(hSub);

        const std::wstring resolvedPath = SystemStatus::ResolveNotifyIconExePath(rawExe);
        if (resolvedPath.empty()) continue;

        const std::wstring baseLo = AppLauncher::LowerBaseName(resolvedPath);
        if (baseLo.empty() || IsIgnoredWin11NotifyHost(baseLo)) continue;
        if (IsRedundantSystemTrayItem(initTip, resolvedPath)) continue;
        if (baseLo == L"explorer.exe") {
            const std::wstring tipLo = ToLowerW(initTip);
            const bool isBt = (tipLo.find(L"蓝牙") != std::wstring::npos || tipLo.find(L"bluetooth") != std::wstring::npos);
            const bool isEject = (tipLo.find(L"安全删除") != std::wstring::npos || tipLo.find(L"safely remove") != std::wstring::npos);
            if (!isBt && !isEject) {
                continue;
            }
        }

        // Match against live current-session processes (exact path first, basename fallback).
        std::vector<std::pair<DWORD, std::wstring>> liveMatches;
        const std::wstring resolvedLo = ToLowerW(resolvedPath);
        auto itFull = byFullPath.find(resolvedLo);
        if (itFull != byFullPath.end()) {
            for (DWORD pid : itFull->second) {
                liveMatches.emplace_back(pid, resolvedPath);
            }
        } else {
            auto itBase = byBaseName.find(baseLo);
            if (itBase != byBaseName.end()) {
                liveMatches = itBase->second;
            }
        }
        if (liveMatches.empty()) continue;

        const std::wstring matchKey = ToLowerW(liveMatches.front().second);
        if (uid != 0) {
            const std::wstring dedupKey = matchKey + L"#" + std::to_wstring(uid);
            if (!seenExeUid.insert(dedupKey).second) continue;
        }

        size_t& used = usedCountPerExe[matchKey];
        if (used >= liveMatches.size()) continue;
        const DWORD ownerPid = liveMatches[used].first;
        const std::wstring matchedExe = liveMatches[used].second;
        ++used;

        std::wstring tooltip = TrimTrayQuotesAndSpaces(initTip);
        if (tooltip.empty()) {
            tooltip = GetFileDescriptionW(matchedExe);
        }

        TrayIconEntry entry;
        entry.id = std::string("w11reg:") +
                   std::to_string(std::hash<std::wstring>{}(sk.name)) + ":" +
                   std::to_string(uid) + ":" +
                   std::to_string(ownerPid);
        entry.ownerPid = ownerPid;
        entry.uID = uid;
        entry.exePath = matchedExe;
        entry.tooltip = tooltip;
        entry.label = (ownerPid == selfPid) ? L"DeskGrid" : ShortTrayLabel(tooltip, matchedExe);
        entry.source = "win11-reg";
        entry.win11RegSubkey = sk.name;
        entry.isUiaTray = true;
        if (withIcons && ownerPid != selfPid && !snapBytes.empty()) {
            DecodePngBytesWic(snapBytes, entry.icon);
        }
        out.push_back(std::move(entry));
    }

    RegCloseKey(hRoot);
    return out;
}

std::vector<TrayIconEntry> ReadWin11XamlTrayItems() {
    std::vector<TrayIconEntry> out;
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&uia))) || !uia) {
        return out;
    }

    // Snapshot running process exe paths + stems once for icon & PID correlation.
    struct ProcRec { DWORD pid; std::wstring exePath; std::wstring stemLo; };
    std::vector<ProcRec> procs;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                const std::wstring fp = QueryProcessPath(pe.th32ProcessID);
                if (!fp.empty()) {
                    const std::wstring st = ToLowerW(std::filesystem::path(fp).stem().wstring());
                    if (!st.empty() && st != L"svchost" && st != L"explorer" &&
                        st != L"conhost" && st != L"rundll32") {
                        procs.push_back({pe.th32ProcessID, fp, st});
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    std::unordered_set<std::wstring> seenNames;
    auto scanRoot = [&](HWND rootHwnd, const char* src, bool requireNotifyIconPeer) {
        if (!rootHwnd || !IsWindow(rootHwnd)) return;
        ComPtr<IUIAutomationElement> root;
        if (FAILED(uia->ElementFromHandle(rootHwnd, &root)) || !root) return;
        VARIANT varBtn{};
        varBtn.vt = VT_I4;
        varBtn.lVal = UIA_ButtonControlTypeId;
        ComPtr<IUIAutomationCondition> cond;
        if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, varBtn, &cond)) || !cond) {
            return;
        }
        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), &arr)) || !arr) return;
        int len = 0;
        arr->get_Length(&len);
        for (int i = 0; i < len; ++i) {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(arr->GetElement(i, &el)) || !el) continue;

            BSTR bAutoId = nullptr;
            std::wstring autoIdLo;
            if (SUCCEEDED(el->get_CurrentAutomationId(&bAutoId)) && bAutoId) {
                autoIdLo = ToLowerW(std::wstring(bAutoId, SysStringLen(bAutoId)));
                SysFreeString(bAutoId);
            }
            BSTR bClassName = nullptr;
            std::wstring clsLo;
            if (SUCCEEDED(el->get_CurrentClassName(&bClassName)) && bClassName) {
                clsLo = ToLowerW(std::wstring(bClassName, SysStringLen(bClassName)));
                SysFreeString(bClassName);
            }

            // Strictly reject pinned/running taskbar app buttons & taskbar chrome.
            if (autoIdLo.rfind(L"appid:", 0) == 0 || clsLo.rfind(L"taskbar.", 0) == 0) {
                continue;
            }
            if (requireNotifyIconPeer) {
                if (clsLo.find(L"notifyicon") == std::wstring::npos &&
                    autoIdLo.find(L"notifyitemicon") == std::wstring::npos) {
                    continue;
                }
            }

            BSTR bName = nullptr;
            std::wstring nm;
            if (SUCCEEDED(el->get_CurrentName(&bName)) && bName) {
                nm.assign(bName, SysStringLen(bName));
                SysFreeString(bName);
            }
            if (IsWin11SystemTrayChromeButton(nm)) continue;
            if (!seenNames.insert(ToLowerW(nm)).second) continue;

            TrayIconEntry entry;
            entry.id = std::string("uia:") + std::to_string(std::hash<std::wstring>{}(nm));
            entry.tooltip = nm;
            entry.label = ShortTrayLabel(nm, L"");
            entry.source = src;
            entry.isUiaTray = true;

            // Match running process by stem/substring to attach real PID & exe path for crisp icon extraction.
            const std::wstring nmLo = ToLowerW(nm);
            for (const auto& pr : procs) {
                if (pr.stemLo.size() >= 3 && nmLo.find(pr.stemLo) != std::wstring::npos) {
                    entry.ownerPid = pr.pid;
                    entry.exePath = pr.exePath;
                    break;
                }
            }
            out.push_back(std::move(entry));
        }
    };

    scanRoot(FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr), "win11-uia", /*requireNotifyIconPeer=*/false);
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray) {
        scanRoot(tray, "win11-uia", /*requireNotifyIconPeer=*/true);
        struct BridgeScanCtx {
            std::vector<HWND> bridges;
        } bctx;
        EnumChildWindows(tray, [](HWND child, LPARAM lp) -> BOOL {
            wchar_t cls[128]{};
            if (GetClassNameW(child, cls, static_cast<int>(std::size(cls))) > 0 &&
                wcscmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") == 0) {
                reinterpret_cast<BridgeScanCtx*>(lp)->bridges.push_back(child);
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&bctx));
        for (HWND bridge : bctx.bridges) {
            scanRoot(bridge, "win11-uia", /*requireNotifyIconPeer=*/true);
        }
    }
    return out;
}

} // namespace

std::wstring SystemStatus::ResolveNotifyIconExePath(const std::wstring& rawPath) {
    std::wstring path = TrimTrayQuotesAndSpaces(rawPath);
    if (path.empty()) return {};

    if (path.rfind(L"\\\\?\\", 0) == 0 || path.rfind(L"\\??\\", 0) == 0) {
        path = path.substr(4);
    }

    if (path.size() >= 38 && path[0] == L'{' && path[37] == L'}') {
        const std::wstring guidStr = path.substr(0, 38);
        GUID guid{};
        if (SUCCEEDED(CLSIDFromString(guidStr.c_str(), &guid))) {
            PWSTR kfPath = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(guid, 0, nullptr, &kfPath)) && kfPath) {
                std::wstring rest = path.substr(38);
                std::wstring base(kfPath);
                CoTaskMemFree(kfPath);
                if (!base.empty() && base.back() != L'\\' && !rest.empty() && rest.front() != L'\\' && rest.front() != L'/') {
                    base.push_back(L'\\');
                }
                path = base + rest;
            }
        }
    }

    if (path.find(L'%') != std::wstring::npos) {
        const DWORD needed = ExpandEnvironmentStringsW(path.c_str(), nullptr, 0);
        if (needed > 0) {
            std::wstring expanded(needed, L'\0');
            const DWORD written = ExpandEnvironmentStringsW(path.c_str(), expanded.data(), needed);
            if (written > 0 && written <= needed) {
                expanded.resize(written - 1);
                path = std::move(expanded);
            }
        }
    }

    std::replace(path.begin(), path.end(), L'/', L'\\');
    return TrimTrayQuotesAndSpaces(path);
}

void SystemStatus::SetSelfTrayIcon(HWND ownerHwnd, UINT uID, UINT uCallbackMessage, const std::wstring& tooltip) {
    selfTrayHwnd_ = ownerHwnd;
    selfTrayUid_ = uID;
    selfTrayCallbackMsg_ = uCallbackMessage;
    selfTrayTooltip_ = tooltip;
    trayCacheAt_ = 0;
}

void SystemStatus::ClearSelfTrayIcon() {
    selfTrayHwnd_ = nullptr;
    selfTrayUid_ = 0;
    selfTrayCallbackMsg_ = 0;
    selfTrayTooltip_.clear();
    trayCacheAt_ = 0;
}

std::vector<TrayIconEntry> SystemStatus::ListTrayIcons(bool force, bool withIcons) {
    HWND overflow = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    HWND ovTb = overflow ? FindWindowExW(overflow, nullptr, L"ToolbarWindow32", nullptr) : nullptr;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    HWND notify = tray ? FindWindowExW(tray, nullptr, L"TrayNotifyWnd", nullptr) : nullptr;
    HWND pager = notify ? FindWindowExW(notify, nullptr, L"SysPager", nullptr) : nullptr;
    HWND trTb = pager ? FindWindowExW(pager, nullptr, L"ToolbarWindow32", nullptr) : nullptr;

    const LRESULT ovCount = ovTb ? SendMessageW(ovTb, kTbButtonCount, 0, 0) : 0;
    const LRESULT trCount = trTb ? SendMessageW(trTb, kTbButtonCount, 0, 0) : 0;
    const bool isWin11Tray = (ovCount == 0 && trCount == 0);
    const std::string sig = std::to_string(ovCount) + ":" + std::to_string(trCount);
    const ULONGLONG ttlMs = isWin11Tray ? 5000 : 15000;
    const ULONGLONG now = GetTickCount64();

    if (!force && !trayCache_.empty() && trayCountSig_ == sig && (now - trayCacheAt_ < ttlMs)) {
        if (withIcons) {
            for (auto& it : trayCache_) {
                if (!it.icon.HasVisiblePixels()) {
                    it.icon = ExtractTrayIconPixels(it);
                }
            }
        }
        return trayCache_;
    }

    std::vector<TrayIconEntry> merged;
    std::unordered_set<std::string> seen;

    auto pushFrom = [&](HWND tb, const char* src) {
        for (auto& it : ReadToolbarRaw(tb, src)) {
            if (seen.find(it.id) != seen.end()) continue;
            seen.insert(it.id);
            if (withIcons) {
                it.icon = ExtractTrayIconPixels(it);
            }
            merged.push_back(std::move(it));
        }
    };

    pushFrom(ovTb, "overflow");
    pushFrom(trTb, "tray");

    // Windows 11 22H2+ XAML System Tray fallback (no legacy ToolbarWindow32 buttons).
    if (merged.empty()) {
        std::unordered_set<DWORD> seenPids;
        std::unordered_set<std::wstring> seenPaths;
        std::unordered_set<std::wstring> seenTips;

        for (auto& it : ReadWin11NotifyIconRegistryItems(withIcons)) {
            if (!seen.insert(it.id).second) continue;
            if (it.ownerPid != 0) seenPids.insert(it.ownerPid);
            if (!it.exePath.empty()) seenPaths.insert(ToLowerW(it.exePath));
            if (!it.tooltip.empty()) seenTips.insert(ToLowerW(it.tooltip));
            merged.push_back(std::move(it));
        }

        for (auto& it : ReadWin11XamlTrayItems()) {
            if (it.ownerPid != 0 && seenPids.find(it.ownerPid) != seenPids.end()) continue;
            if (!it.exePath.empty() && seenPaths.find(ToLowerW(it.exePath)) != seenPaths.end()) continue;
            if (!it.tooltip.empty() && seenTips.find(ToLowerW(it.tooltip)) != seenTips.end()) continue;
            if (!seen.insert(it.id).second) continue;
            if (it.ownerPid != 0) seenPids.insert(it.ownerPid);
            if (!it.exePath.empty()) seenPaths.insert(ToLowerW(it.exePath));
            if (!it.tooltip.empty()) seenTips.insert(ToLowerW(it.tooltip));
            merged.push_back(std::move(it));
        }

        // Direct self-tray guarantee on Win11 so DeskGrid always appears with native left/right click menus.
        if (selfTrayHwnd_ && IsWindow(selfTrayHwnd_)) {
            const DWORD selfPid = GetCurrentProcessId();
            bool upgraded = false;
            for (auto& it : merged) {
                if (it.ownerPid == selfPid) {
                    it.ownerHwnd = selfTrayHwnd_;
                    it.uID = selfTrayUid_;
                    it.uCallbackMessage = selfTrayCallbackMsg_;
                    it.isUiaTray = false;
                    it.label = L"DeskGrid";
                    if (!selfTrayTooltip_.empty()) it.tooltip = selfTrayTooltip_;
                    it.source = "self";
                    upgraded = true;
                    break;
                }
            }
            if (!upgraded) {
                TrayIconEntry selfEntry;
                selfEntry.id = "self:" + std::to_string(selfTrayUid_);
                selfEntry.ownerHwnd = selfTrayHwnd_;
                selfEntry.ownerPid = selfPid;
                selfEntry.uID = selfTrayUid_;
                selfEntry.uCallbackMessage = selfTrayCallbackMsg_;
                selfEntry.tooltip = selfTrayTooltip_.empty() ? L"DeskGrid" : selfTrayTooltip_;
                selfEntry.label = L"DeskGrid";
                selfEntry.exePath = QueryProcessPath(selfPid);
                selfEntry.source = "self";
                selfEntry.isUiaTray = false;
                merged.insert(merged.begin(), std::move(selfEntry));
            }
        }

        if (withIcons) {
            for (auto& it : merged) {
                if (!it.icon.HasVisiblePixels()) {
                    it.icon = ExtractTrayIconPixels(it);
                }
            }
        }
    }

    // Preserve already-decoded tray icons across background withIcons=false cache refreshes.
    if (!trayCache_.empty()) {
        std::unordered_map<std::string, IconPixels> prevIcons;
        for (const auto& prev : trayCache_) {
            if (prev.icon.HasVisiblePixels()) {
                prevIcons.emplace(prev.id, prev.icon);
            }
        }
        if (!prevIcons.empty()) {
            for (auto& cur : merged) {
                if (!cur.icon.HasVisiblePixels()) {
                    auto it = prevIcons.find(cur.id);
                    if (it != prevIcons.end()) {
                        cur.icon = it->second;
                    }
                }
            }
        }
    }

    trayCache_ = merged;
    trayCountSig_ = sig;
    trayCacheAt_ = now;
    return trayCache_;
}

bool SystemStatus::ActivateTrayIcon(const TrayIconEntry& entry, bool rightClick, const POINT* anchorScreenPt) {
    if (entry.isUiaTray) {
        if (InvokeWin11UiaTrayAction(entry, rightClick, anchorScreenPt)) {
            return true;
        }
        if (rightClick) {
            // Do not accidentally launch a window when a right-click context menu isn't exposed.
            return false;
        }
        if (entry.ownerPid != 0) {
            struct FindCtx { DWORD pid; HWND found = nullptr; } ctx{entry.ownerPid, nullptr};
            EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<FindCtx*>(lp);
                DWORD wp = 0;
                GetWindowThreadProcessId(hw, &wp);
                if (wp == c->pid && IsWindowVisible(hw)) {
                    const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
                    if (!(ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_NOACTIVATE)) {
                        c->found = hw;
                        return FALSE;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            if (ctx.found) {
                if (IsIconic(ctx.found)) ShowWindowAsync(ctx.found, SW_RESTORE);
                SetForegroundWindow(ctx.found);
                return true;
            }
        }
        if (!entry.exePath.empty()) {
            ShellExecuteW(nullptr, L"open", entry.exePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return true;
        }
        return false;
    }

    if (!entry.ownerHwnd || !IsWindow(entry.ownerHwnd) || entry.uCallbackMessage == 0) {
        return false;
    }

    AllowSetForegroundWindow(entry.ownerPid);
    POINT pt{};
    if (anchorScreenPt) pt = *anchorScreenPt;
    else GetCursorPos(&pt);

    if (entry.uVersion >= 4) {
        const WPARAM wp = MAKEWPARAM(pt.x, pt.y);
        const LPARAM lp = MAKELPARAM(rightClick ? WM_CONTEXTMENU : kNinSelect, entry.uID);
        if (rightClick) {
            PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, wp, MAKELPARAM(WM_RBUTTONUP, entry.uID));
        }
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, wp, lp);
        return true;
    }

    if (rightClick) {
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, entry.uID, WM_RBUTTONDOWN);
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, entry.uID, WM_RBUTTONUP);
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, entry.uID, WM_CONTEXTMENU);
    } else {
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, entry.uID, WM_LBUTTONDOWN);
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, entry.uID, WM_LBUTTONUP);
        PostMessageW(entry.ownerHwnd, entry.uCallbackMessage, entry.uID, kNinSelect);
    }
    return true;
}

const TrayIconEntry* SystemStatus::FindTrayIconForExe(
    const std::vector<TrayIconEntry>& cache,
    const std::wstring& resolvedExePath,
    const std::wstring& exeBaseLower) {
    if (exeBaseLower == L"explorer.exe") return nullptr;
    for (const auto& it : cache) {
        const std::wstring itemBase = AppLauncher::LowerBaseName(it.exePath);
        if (itemBase == L"explorer.exe") continue;
        if (!resolvedExePath.empty() && !it.exePath.empty() &&
            _wcsicmp(it.exePath.c_str(), resolvedExePath.c_str()) == 0) {
            return &it;
        }
        if (!exeBaseLower.empty() &&
            (itemBase == exeBaseLower || (exeBaseLower == L"qq.exe" && itemBase == L"qqex.exe")) &&
            exeBaseLower != L"cmd.exe" && exeBaseLower != L"powershell.exe" && exeBaseLower != L"rundll32.exe") {
            return &it;
        }
    }
    return nullptr;
}

std::vector<TrayIconEntry> SystemStatus::FindAllTrayIconsForExe(
    const std::vector<TrayIconEntry>& cache,
    const std::wstring& resolvedExePath,
    const std::wstring& exeBaseLower) {
    std::vector<TrayIconEntry> out;
    if (exeBaseLower == L"explorer.exe") return out;
    for (const auto& it : cache) {
        const std::wstring itemBase = AppLauncher::LowerBaseName(it.exePath);
        if (itemBase == L"explorer.exe") continue;
        bool matched = false;
        if (!resolvedExePath.empty() && !it.exePath.empty() &&
            _wcsicmp(it.exePath.c_str(), resolvedExePath.c_str()) == 0) {
            matched = true;
        } else if (!exeBaseLower.empty() &&
                   (itemBase == exeBaseLower || (exeBaseLower == L"qq.exe" && itemBase == L"qqex.exe")) &&
                   exeBaseLower != L"cmd.exe" && exeBaseLower != L"powershell.exe" && exeBaseLower != L"rundll32.exe") {
            matched = true;
        }
        if (!matched) continue;
        bool dup = false;
        for (const auto& existing : out) {
            if (existing.ownerHwnd == it.ownerHwnd && existing.uID == it.uID) {
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back(it);
    }
    return out;
}

bool SystemStatus::WakeTrayEntry(HWND ownerHwnd, DWORD ownerPid, UINT uID, UINT uCallbackMsg, UINT uVersion) {
    if (!ownerHwnd || !IsWindow(ownerHwnd) || uCallbackMsg == 0) return false;
    AllowSetForegroundWindow(ownerPid);
    if (uVersion >= 4) {
        POINT pt{};
        GetCursorPos(&pt);
        const WPARAM wp = MAKEWPARAM(pt.x, pt.y);
        PostMessageW(ownerHwnd, uCallbackMsg, wp, MAKELPARAM(kNinSelect, uID));
        PostMessageW(ownerHwnd, uCallbackMsg, wp, MAKELPARAM(WM_LBUTTONDBLCLK, uID));
    } else {
        PostMessageW(ownerHwnd, uCallbackMsg, uID, WM_LBUTTONDOWN);
        PostMessageW(ownerHwnd, uCallbackMsg, uID, WM_LBUTTONUP);
        PostMessageW(ownerHwnd, uCallbackMsg, uID, WM_LBUTTONDBLCLK);
    }
    return true;
}

bool SystemStatus::WakeTrayResidentApp(const std::wstring& resolvedExePath, const std::wstring& appName) {
    (void)appName;
    const auto list = ListTrayIcons(false, false);
    const std::wstring baseLower = AppLauncher::LowerBaseName(resolvedExePath);
    const TrayIconEntry* hit = FindTrayIconForExe(list, resolvedExePath, baseLower);
    if (!hit) return false;
    return WakeTrayEntry(hit->ownerHwnd, hit->ownerPid, hit->uID, hit->uCallbackMessage, hit->uVersion);
}

void SystemStatus::OpenNativeTrayOverflow() {
    HWND overflow = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    if (!overflow) {
        // Windows 11 22H2+ XAML Overflow Island fallback
        HWND win11Ov = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
        if (win11Ov && IsWindowVisible(win11Ov)) {
            ShowWindow(win11Ov, SW_HIDE);
            return;
        }
        InvokeWin11UiaButtonByName(L"", /*matchChevron=*/true);
        return;
    }
    if (IsWindowVisible(overflow)) {
        ShowWindow(overflow, SW_HIDE);
        return;
    }
    POINT pt{};
    GetCursorPos(&pt);
    RECT wr{};
    GetWindowRect(overflow, &wr);
    const int w = (std::max)(120L, wr.right - wr.left);
    const int h = (std::max)(80L, wr.bottom - wr.top);
    SetWindowPos(overflow, HWND_TOPMOST, pt.x - w / 2, pt.y + 12, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(overflow);
}

std::wstring SystemStatus::GetActiveAppName(HWND fgHwnd, DWORD selfPid) {
    if (!fgHwnd || !IsWindow(fgHwnd)) return L"桌面";

    DWORD pid = 0;
    GetWindowThreadProcessId(fgHwnd, &pid);
    if (pid == selfPid) return L"DeskGrid";

    wchar_t cls[128]{};
    if (GetClassNameW(fgHwnd, cls, static_cast<int>(std::size(cls))) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            return L"桌面";
        }
    }

    const std::wstring exePath = QueryProcessPath(pid);
    const std::wstring desc = GetFileDescriptionW(exePath);
    if (!desc.empty()) return desc;

    if (!exePath.empty()) {
        return std::filesystem::path(exePath).stem().wstring();
    }

    wchar_t title[128]{};
    if (GetWindowTextW(fgHwnd, title, static_cast<int>(std::size(title))) > 0) {
        return title;
    }
    return L"桌面";
}

namespace {

struct CollectDesktopCtx {
    DWORD selfPid = 0;
    std::vector<HWND>* list = nullptr;
};

BOOL CALLBACK CollectVisibleExternalWindows(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<CollectDesktopCtx*>(lParam);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ctx->selfPid) return TRUE;

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return TRUE;

    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            return TRUE;
        }
    }

    ctx->list->push_back(hwnd);
    return TRUE;
}

} // namespace

bool SystemStatus::ToggleShowDesktop(DWORD selfPid) {
    if (!desktopShown_ || minimizedForDesktop_.empty()) {
        std::vector<HWND> list;
        CollectDesktopCtx ctx{selfPid, &list};
        EnumWindows(&CollectVisibleExternalWindows, reinterpret_cast<LPARAM>(&ctx));
        if (list.empty()) return false;
        minimizedForDesktop_ = list;
        for (HWND hwnd : list) {
            ShowWindow(hwnd, SW_MINIMIZE);
        }
        desktopShown_ = true;
        return true;
    }

    for (auto it = minimizedForDesktop_.rbegin(); it != minimizedForDesktop_.rend(); ++it) {
        if (IsWindow(*it) && IsIconic(*it)) {
            ShowWindow(*it, SW_RESTORE);
        }
    }
    minimizedForDesktop_.clear();
    desktopShown_ = false;
    return false;
}

void SystemStatus::OpenMsSettings(const wchar_t* uri) {
    if (!uri || uri[0] == L'\0') return;
    ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL);
}

namespace {

bool EnableShutdownPrivilege() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken) || !hToken) {
        return false;
    }
    TOKEN_PRIVILEGES tp{};
    LUID luid{};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &luid)) {
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        SetLastError(ERROR_SUCCESS);
        ok = AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr) != FALSE &&
             GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(hToken);
    return ok;
}

bool IsProtectedShellProcess(DWORD pid) {
    if (pid == 0 || pid == GetCurrentProcessId()) return true;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD sz = static_cast<DWORD>(std::size(pathBuf));
    bool protectedProc = false;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &sz) && sz > 0) {
        std::wstring base = std::filesystem::path(std::wstring(pathBuf, sz)).filename().wstring();
        std::transform(base.begin(), base.end(), base.begin(), [](wchar_t ch) {
            return static_cast<wchar_t>(towlower(ch));
        });
        if (base == L"explorer.exe" ||
            base == L"dwm.exe" ||
            base == L"shellexperiencehost.exe" ||
            base == L"startmenuexperiencehost.exe" ||
            base == L"searchhost.exe" ||
            base == L"textinputhost.exe") {
            protectedProc = true;
        }
    }
    CloseHandle(hProc);
    return protectedProc;
}

BOOL CALLBACK CloseUserWindowProc(HWND hwnd, LPARAM lParam) {
    (void)lParam;
    if (!hwnd || !IsWindow(hwnd)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (IsProtectedShellProcess(pid)) return TRUE;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0) {
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            return TRUE;
        }
    }
    if (IsWindowVisible(hwnd)) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

void CloseUserApplicationsBeforePowerAction() {
    EnumWindows(&CloseUserWindowProc, 0);
    Sleep(250);
}

} // namespace

bool SystemStatus::ExecutePowerAction(SystemPowerAction action) {
    switch (action) {
        case SystemPowerAction::Sleep:
            return SetSuspendState(FALSE, FALSE, FALSE) != FALSE;
        case SystemPowerAction::LogOff:
            CloseUserApplicationsBeforePowerAction();
            return ExitWindowsEx(EWX_LOGOFF | EWX_FORCE, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_FLAG_PLANNED) != FALSE;
        case SystemPowerAction::Restart:
            CloseUserApplicationsBeforePowerAction();
            EnableShutdownPrivilege();
            return ExitWindowsEx(EWX_REBOOT | EWX_FORCE, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_FLAG_PLANNED) != FALSE;
        case SystemPowerAction::ShutDown:
            CloseUserApplicationsBeforePowerAction();
            EnableShutdownPrivilege();
            return ExitWindowsEx(EWX_POWEROFF | EWX_FORCE, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_FLAG_PLANNED) != FALSE;
    }
    return false;
}

} // namespace dg
