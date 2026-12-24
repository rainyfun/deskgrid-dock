#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "sys/system_status.h"

#include <ShlObj.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <endpointvolume.h>
#include <imm.h>
#include <mmdeviceapi.h>
#include <powrprof.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <functional>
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

NetworkState SystemStatus::GetNetworkState(bool force) {
    const ULONGLONG now = GetTickCount64();
    if (!force && netCacheAt_ != 0 && (now - netCacheAt_ < 4000)) {
        return netCache_;
    }

    NetworkState out{};
    ULONG bufLen = 16384;
    std::vector<BYTE> buf(bufLen);
    DWORD ret = GetAdaptersAddresses(
        AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr,
        reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
        &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        ret = GetAdaptersAddresses(
            AF_INET,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
            &bufLen);
    }

    if (ret == NO_ERROR) {
        auto* addr = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        while (addr) {
            if (addr->OperStatus == IfOperStatusUp &&
                addr->IfType != IF_TYPE_SOFTWARE_LOOPBACK &&
                addr->IfType != IF_TYPE_TUNNEL) {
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
                    const bool isWifi = (addr->IfType == IF_TYPE_IEEE80211);
                    if (!out.connected || (out.type != "ethernet" && !isWifi)) {
                        out.connected = true;
                        out.type = isWifi ? "wifi" : "ethernet";
                        out.adapterName = addr->FriendlyName ? addr->FriendlyName : L"网络";
                        out.ipv4 = ipv4;
                        if (out.type == "ethernet") break;
                    }
                }
            }
            addr = addr->Next;
        }
    }

    netCache_ = out;
    netCacheAt_ = now;
    return out;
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

        uint64_t dwData = 0;
        uint64_t iString = 0;
        std::memcpy(&dwData, tbBuf + 16, sizeof(dwData));
        std::memcpy(&iString, tbBuf + 24, sizeof(iString));

        std::wstring tooltip;
        if (iString > 0xFFFF) {
            std::memset(strBuf, 0, sizeof(strBuf));
            if (ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(iString), strBuf, 512, &readBytes)) {
                strBuf[259] = L'\0';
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
        entry.label = ShortTrayLabel(tooltip, exePath);
        out.push_back(std::move(entry));
    }

    VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return out;
}

IconPixels SystemStatus::ExtractTrayIconPixels(const TrayIconEntry& entry) {
    IconPixels px;
    if (entry.hIcon) {
        if (RenderHIconDualBuffer(entry.hIcon, 32, px) && px.HasVisiblePixels()) {
            return px;
        }
    }
    if (!entry.exePath.empty()) {
        px = IconLoader::LoadFromPath(entry.exePath, 48);
    }
    return px;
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
    const std::string sig = std::to_string(ovCount) + ":" + std::to_string(trCount);
    const ULONGLONG now = GetTickCount64();

    if (!force && !trayCache_.empty() && trayCountSig_ == sig && (now - trayCacheAt_ < 15000)) {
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

    trayCache_ = merged;
    trayCountSig_ = sig;
    trayCacheAt_ = now;
    return trayCache_;
}

bool SystemStatus::ActivateTrayIcon(const TrayIconEntry& entry, bool rightClick) {
    if (!entry.ownerHwnd || !IsWindow(entry.ownerHwnd) || entry.uCallbackMessage == 0) {
        return false;
    }

    AllowSetForegroundWindow(entry.ownerPid);
    POINT pt{};
    GetCursorPos(&pt);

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
        if (!exeBaseLower.empty() && itemBase == exeBaseLower &&
            exeBaseLower != L"cmd.exe" && exeBaseLower != L"powershell.exe" && exeBaseLower != L"rundll32.exe") {
            return &it;
        }
    }
    return nullptr;
}

bool SystemStatus::WakeTrayResidentApp(const std::wstring& resolvedExePath, const std::wstring& appName) {
    (void)appName;
    const auto list = ListTrayIcons(false, false);
    const std::wstring baseLower = AppLauncher::LowerBaseName(resolvedExePath);
    const TrayIconEntry* hit = FindTrayIconForExe(list, resolvedExePath, baseLower);
    if (!hit) return false;

    AllowSetForegroundWindow(hit->ownerPid);
    if (hit->uVersion >= 4) {
        POINT pt{};
        GetCursorPos(&pt);
        const WPARAM wp = MAKEWPARAM(pt.x, pt.y);
        PostMessageW(hit->ownerHwnd, hit->uCallbackMessage, wp, MAKELPARAM(kNinSelect, hit->uID));
        PostMessageW(hit->ownerHwnd, hit->uCallbackMessage, wp, MAKELPARAM(WM_LBUTTONDBLCLK, hit->uID));
    } else {
        PostMessageW(hit->ownerHwnd, hit->uCallbackMessage, hit->uID, WM_LBUTTONDOWN);
        PostMessageW(hit->ownerHwnd, hit->uCallbackMessage, hit->uID, WM_LBUTTONUP);
        PostMessageW(hit->ownerHwnd, hit->uCallbackMessage, hit->uID, WM_LBUTTONDBLCLK);
    }
    return true;
}

void SystemStatus::OpenNativeTrayOverflow() {
    HWND overflow = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    if (!overflow) return;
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

} // namespace dg
