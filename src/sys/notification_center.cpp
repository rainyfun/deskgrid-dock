#include "sys/notification_center.h"

#include "app/logger.h"
#include "sys/icon_loader.h"
#include "sys/notification_app_catalog.h"
#include "sys/system_status.h"

#include <ShlObj.h>
#include <TlHelp32.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <vector>

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

// Dynamic Restart Manager API (System32\rstrtmgr.dll) for deterministic PID-to-UIN mapping
struct RmUniqueProcessLocal {
    DWORD dwProcessId;
    FILETIME ProcessStartTime;
};
struct RmProcessInfoLocal {
    RmUniqueProcessLocal Process;
    WCHAR strAppName[256];
    WCHAR strServiceShortName[64];
    UINT ApplicationType;
    ULONG AppStatus;
    DWORD TSSessionId;
    BOOL bRestartable;
};
struct RestartMgrApi {
    HMODULE mod = nullptr;
    DWORD(WINAPI* startSession)(DWORD*, DWORD, WCHAR*) = nullptr;
    DWORD(WINAPI* endSession)(DWORD) = nullptr;
    DWORD(WINAPI* registerResources)(DWORD, UINT, LPCWSTR*, UINT, RmUniqueProcessLocal*, UINT, LPCWSTR*) = nullptr;
    DWORD(WINAPI* getList)(DWORD, UINT*, UINT*, RmProcessInfoLocal*, LPDWORD) = nullptr;

    bool EnsureLoaded() {
        if (mod) return startSession != nullptr;
        mod = LoadLibraryExW(L"rstrtmgr.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return false;
        startSession = reinterpret_cast<decltype(startSession)>(GetProcAddress(mod, "RmStartSession"));
        endSession = reinterpret_cast<decltype(endSession)>(GetProcAddress(mod, "RmEndSession"));
        registerResources = reinterpret_cast<decltype(registerResources)>(GetProcAddress(mod, "RmRegisterResources"));
        getList = reinterpret_cast<decltype(getList)>(GetProcAddress(mod, "RmGetList"));
        return startSession && endSession && registerResources && getList;
    }
};

void ApplyRoundedRectAlphaMask(std::vector<uint8_t>& pbgra, int w, int h, float radius) {
    if (w <= 0 || h <= 0 || pbgra.size() < static_cast<size_t>(w) * h * 4) return;
    const float halfW = static_cast<float>(w) * 0.5f;
    const float halfH = static_cast<float>(h) * 0.5f;
    const float r = std::clamp(radius, 0.0f, (std::min)(halfW, halfH));
    const float innerW = halfW - r;
    const float innerH = halfH - r;

    for (int y = 0; y < h; ++y) {
        const float dy = std::fabs((static_cast<float>(y) + 0.5f) - halfH) - innerH;
        const float cy = (std::max)(dy, 0.0f);
        uint8_t* row = pbgra.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            const float dx = std::fabs((static_cast<float>(x) + 0.5f) - halfW) - innerW;
            const float cx = (std::max)(dx, 0.0f);
            const float outside = std::sqrt(cx * cx + cy * cy);
            const float inside = (std::min)((std::max)(dx, dy), 0.0f);
            const float sdf = outside + inside - r;
            if (sdf <= -0.75f) continue;
            float cov = 0.0f;
            if (sdf < 0.75f) {
                cov = std::clamp(0.5f - sdf / 1.5f, 0.0f, 1.0f);
            }
            uint8_t* px = row + static_cast<size_t>(x) * 4;
            px[0] = static_cast<uint8_t>(std::lround(px[0] * cov));
            px[1] = static_cast<uint8_t>(std::lround(px[1] * cov));
            px[2] = static_cast<uint8_t>(std::lround(px[2] * cov));
            px[3] = static_cast<uint8_t>(std::lround(px[3] * cov));
        }
    }
}

// Dynamic WinSQLite3 function pointers (loaded from System32\winsqlite3.dll)
using sqlite3 = void;
using sqlite3_stmt = void;
constexpr int kSqliteOk = 0;
constexpr int kSqliteRow = 100;
constexpr int kSqliteOpenReadWrite = 0x00000002;
constexpr DWORD kEventObjectUncloaked = 0x8018;

struct SqliteApi {
    HMODULE mod = nullptr;
    int (*open_v2)(const char*, sqlite3**, int, const char*) = nullptr;
    int (*close)(sqlite3*) = nullptr;
    int (*prepare_v2)(sqlite3*, const char*, int, sqlite3_stmt**, const char**) = nullptr;
    int (*bind_int64)(sqlite3_stmt*, int, int64_t) = nullptr;
    int (*step)(sqlite3_stmt*) = nullptr;
    int (*finalize)(sqlite3_stmt*) = nullptr;
    const unsigned char* (*column_text)(sqlite3_stmt*, int) = nullptr;
    int (*column_bytes)(sqlite3_stmt*, int) = nullptr;
    int64_t (*column_int64)(sqlite3_stmt*, int) = nullptr;

    bool EnsureLoaded() {
        if (mod) return open_v2 != nullptr;
        mod = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return false;
        open_v2 = reinterpret_cast<decltype(open_v2)>(GetProcAddress(mod, "sqlite3_open_v2"));
        close = reinterpret_cast<decltype(close)>(GetProcAddress(mod, "sqlite3_close"));
        prepare_v2 = reinterpret_cast<decltype(prepare_v2)>(GetProcAddress(mod, "sqlite3_prepare_v2"));
        bind_int64 = reinterpret_cast<decltype(bind_int64)>(GetProcAddress(mod, "sqlite3_bind_int64"));
        step = reinterpret_cast<decltype(step)>(GetProcAddress(mod, "sqlite3_step"));
        finalize = reinterpret_cast<decltype(finalize)>(GetProcAddress(mod, "sqlite3_finalize"));
        column_text = reinterpret_cast<decltype(column_text)>(GetProcAddress(mod, "sqlite3_column_text"));
        column_bytes = reinterpret_cast<decltype(column_bytes)>(GetProcAddress(mod, "sqlite3_column_bytes"));
        column_int64 = reinterpret_cast<decltype(column_int64)>(GetProcAddress(mod, "sqlite3_column_int64"));
        return open_v2 && close && prepare_v2 && step && finalize && column_text && column_bytes && column_int64;
    }
};

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::wstring Utf8ToWide(const char* data, int len) {
    if (!data || len <= 0) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, data, len, nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, data, len, out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring DecodeXmlEntities(std::wstring s) {
    auto replaceAll = [&](const std::wstring& from, const std::wstring& to) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::wstring::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replaceAll(L"&lt;", L"<");
    replaceAll(L"&gt;", L">");
    replaceAll(L"&quot;", L"\"");
    replaceAll(L"&apos;", L"'");
    replaceAll(L"&#39;", L"'");
    replaceAll(L"&amp;", L"&");
    return s;
}

std::wstring TrimW(std::wstring s) {
    while (!s.empty() && std::iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    return s;
}

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::wstring UrlDecodeUtf8(const std::wstring& input) {
    const std::string u8 = WideToUtf8(input);
    std::string out;
    out.reserve(u8.size());
    for (size_t i = 0; i < u8.size(); ++i) {
        if (u8[i] == '%' && i + 2 < u8.size()) {
            const int hi = HexVal(u8[i + 1]);
            const int lo = HexVal(u8[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(u8[i]);
    }
    return Utf8ToWide(out.data(), static_cast<int>(out.size()));
}

std::wstring NormalizeLocalImagePath(const std::wstring& rawSrc) {
    std::wstring p = TrimW(DecodeXmlEntities(rawSrc));
    if (p.empty()) return {};
    const std::wstring pLo = ToLowerW(p);
    if (pLo.rfind(L"file:///", 0) == 0) {
        p = UrlDecodeUtf8(p.substr(8));
        std::replace(p.begin(), p.end(), L'/', L'\\');
    } else if (pLo.rfind(L"http://", 0) == 0 || pLo.rfind(L"https://", 0) == 0 ||
               pLo.rfind(L"ms-appx://", 0) == 0 || pLo.rfind(L"ms-appdata://", 0) == 0) {
        return {};
    } else if (p.find(L'%') != std::wstring::npos) {
        p = UrlDecodeUtf8(p);
    }
    std::replace(p.begin(), p.end(), L'/', L'\\');
    return p;
}

std::wstring ExtractXmlAttr(const std::wstring& tag, const wchar_t* attrName) {
    const std::wstring key = std::wstring(attrName) + L"=";
    const std::wstring tagLo = ToLowerW(tag);
    const std::wstring keyLo = ToLowerW(key);
    size_t pos = 0;
    while ((pos = tagLo.find(keyLo, pos)) != std::wstring::npos) {
        if (pos > 0 && !std::iswspace(tagLo[pos - 1])) {
            pos += keyLo.size();
            continue;
        }
        size_t qPos = pos + keyLo.size();
        if (qPos >= tag.size()) break;
        const wchar_t quote = tag[qPos];
        if (quote != L'"' && quote != L'\'') {
            pos = qPos;
            continue;
        }
        size_t endQ = tag.find(quote, qPos + 1);
        if (endQ == std::wstring::npos) break;
        return tag.substr(qPos + 1, endQ - qPos - 1);
    }
    return {};
}

bool CopySharedFile(const std::wstring& src, const std::wstring& dst) {
    HANDLE hSrc = CreateFileW(
        src.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hSrc == INVALID_HANDLE_VALUE) return false;

    HANDLE hDst = CreateFileW(
        dst.c_str(), GENERIC_WRITE, 0,
        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hDst == INVALID_HANDLE_VALUE) {
        CloseHandle(hSrc);
        return false;
    }

    BYTE buf[64 * 1024];
    DWORD read = 0;
    bool ok = true;
    while (ReadFile(hSrc, buf, sizeof(buf), &read, nullptr) && read > 0) {
        DWORD written = 0;
        if (!WriteFile(hDst, buf, read, &written, nullptr) || written != read) {
            ok = false;
            break;
        }
    }
    CloseHandle(hDst);
    CloseHandle(hSrc);
    return ok;
}

void QueryFileMeta(const std::wstring& path, uint64_t& outSize, uint64_t& outMtime) {
    outSize = 0;
    outMtime = 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return;
    outSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    outMtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
}

uint64_t HashFilePrefix(const std::wstring& path, size_t maxBytes) {
    HANDLE h = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BYTE buf[64]{};
    const DWORD toRead = static_cast<DWORD>((std::min)(maxBytes, sizeof(buf)));
    DWORD got = 0;
    uint64_t hash = 14695981039346656037ULL;
    if (ReadFile(h, buf, toRead, &got, nullptr) && got > 0) {
        for (DWORD i = 0; i < got; ++i) {
            hash ^= buf[i];
            hash *= 1099511628211ULL;
        }
    }
    CloseHandle(h);
    return hash;
}

std::wstring QueryExePathFromPid(DWORD pid) {
    if (pid == 0) return {};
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

std::wstring ExtractStemFromPath(const std::wstring& path) {
    if (path.empty()) return {};
    std::filesystem::path p(path);
    std::wstring stem = ToLowerW(p.stem().wstring());
    if (stem.empty()) stem = ToLowerW(p.filename().wstring());
    return stem;
}

std::atomic<HWND> g_notifyHostHwnd{nullptr};
std::atomic<HANDLE> g_pollNowEvent{nullptr};

} // namespace

NotificationCenter& NotificationCenter::Instance() {
    static NotificationCenter inst;
    return inst;
}

NotificationCenter::~NotificationCenter() {
    Stop();
}

std::wstring NotificationCenter::NormalizeKey(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring s = TrimW(ToLowerW(raw));
    if (s.find(L'\\') != std::wstring::npos || s.find(L'/') != std::wstring::npos) {
        s = ExtractStemFromPath(s);
    }
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".exe") == 0) {
        s.resize(s.size() - 4);
    }
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".lnk") == 0) {
        s.resize(s.size() - 4);
    }
    s = TrimW(s);

    // IMPORTANT: Keep qqex and qqkit distinct from qq so we NEVER touch QQKit's hidden fullscreen overlay!
    if (s == L"qqmusic" || s == L"qq音乐" || s == L"qq 音乐") return L"qqmusic";
    if (s == L"qq" || s == L"腾讯qq" || s == L"tim") return L"qq";
    if (s == L"wxwork" || s == L"企业微信") return L"wxwork";
    if (s == L"wechat" || s == L"weixin" || s == L"微信") return L"wechat";
    if (s == L"feishu" || s == L"lark" || s == L"飞书") return L"feishu";
    if (s == L"dingtalk" || s == L"钉钉") return L"dingtalk";
    if (s == L"msedge" || s == L"microsoft edge" || s == L"edge") return L"msedge";
    if (s == L"chrome" || s == L"google chrome") return L"chrome";
    if (s == L"telegram" || s == L"telegram desktop") return L"telegram";
    if (s == L"discord") return L"discord";
    if (s == L"slack") return L"slack";
    if (s == L"wemeetapp" || s == L"wemeet" || s == L"腾讯会议") return L"wemeetapp";
    return s;
}

std::wstring NotificationCenter::ExeStemFromHwnd(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    return ExtractStemFromPath(QueryExePathFromPid(pid));
}

std::wstring NotificationCenter::FindRunningExePathByStem(const std::wstring& exeStem) {
    const std::wstring target = NormalizeKey(exeStem);
    if (target.empty()) return {};
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    std::wstring found;
    if (Process32FirstW(snap, &pe)) {
        do {
            const std::wstring procStem = NormalizeKey(pe.szExeFile);
            if (procStem == target) {
                const std::wstring full = QueryExePathFromPid(pe.th32ProcessID);
                if (!full.empty()) {
                    found = full;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

std::wstring NotificationCenter::ResolveAppExePath(const std::wstring& exeStem) const {
    if (exeStem.empty()) return {};
    ResolveAppPathCallback resolver;
    {
        std::lock_guard lock(mutex_);
        resolver = appPathResolver_;
    }
    if (resolver) {
        std::wstring resolved = resolver(exeStem);
        if (!resolved.empty()) return resolved;
    }
    return FindRunningExePathByStem(exeStem);
}

bool NotificationCenter::IsNativeToastWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    const bool isToastClass =
        (wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0) ||
        (wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0);
    if (!isToastClass) return false;

    wchar_t title[128]{};
    GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
    const std::wstring tLo = ToLowerW(title);
    // Explicitly exclude Action Center / Notification Center & Quick Settings so we never hide user panels!
    if (tLo.find(L"通知中心") != std::wstring::npos ||
        tLo.find(L"notification center") != std::wstring::npos ||
        tLo.find(L"快速设置") != std::wstring::npos ||
        tLo.find(L"quick settings") != std::wstring::npos) {
        return false;
    }
    const bool looksLikeToast =
        tLo.find(L"新通知") != std::wstring::npos ||
        tLo.find(L"new notification") != std::wstring::npos ||
        tLo == L"通知" ||
        tLo == L"notification";
    if (!looksLikeToast) return false;

    const std::wstring stem = ExeStemFromHwnd(hwnd);
    return (stem == L"shellexperiencehost" ||
            stem == L"startmenuexperiencehost" ||
            stem == L"shellhost" ||
            stem == L"explorer");
}

HWND NotificationCenter::FindNativeToastWindow() {
    const wchar_t* const kClasses[2] = {
        L"Windows.UI.Core.CoreWindow",
        L"XamlExplorerHostIslandWindow",
    };
    for (const wchar_t* cls : kClasses) {
        HWND cur = nullptr;
        while ((cur = FindWindowExW(nullptr, cur, cls, nullptr)) != nullptr) {
            if (IsNativeToastWindow(cur)) {
                return cur;
            }
        }
    }
    return nullptr;
}

void NotificationCenter::SuppressToastWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    knownToastHwnd_.store(hwnd, std::memory_order_relaxed);
    const BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW);
    ShowWindowAsync(hwnd, SW_HIDE);
}

void NotificationCenter::RestoreToastWindow() {
    HWND hwnd = knownToastHwnd_.load(std::memory_order_relaxed);
    if (!hwnd || !IsWindow(hwnd)) {
        hwnd = FindNativeToastWindow();
    }
    if (hwnd && IsWindow(hwnd)) {
        const BOOL cloak = FALSE;
        DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
        ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
    }
}

bool NotificationCenter::ParseToastDetails(
    const std::wstring& xml,
    std::wstring& outTitle,
    std::wstring& outBody,
    std::wstring& outAvatarPath,
    std::wstring& outLaunchUri) {
    outTitle.clear();
    outBody.clear();
    outAvatarPath.clear();
    outLaunchUri.clear();
    if (xml.empty()) return false;

    // 1. Extract <toast ... launch="..." activationType="...">
    const size_t toastOpen = xml.find(L"<toast");
    if (toastOpen != std::wstring::npos) {
        const size_t toastEnd = xml.find(L'>', toastOpen);
        if (toastEnd != std::wstring::npos) {
            const std::wstring toastTag = xml.substr(toastOpen, toastEnd - toastOpen + 1);
            const std::wstring launchRaw = DecodeXmlEntities(ExtractXmlAttr(toastTag, L"launch"));
            const std::wstring actType = ToLowerW(ExtractXmlAttr(toastTag, L"activationType"));
            if (!launchRaw.empty()) {
                const std::wstring launchLo = ToLowerW(launchRaw);
                if (actType == L"protocol" ||
                    launchLo.rfind(L"ntqq-notification://", 0) == 0 ||
                    launchLo.rfind(L"http://", 0) == 0 ||
                    launchLo.rfind(L"https://", 0) == 0) {
                    outLaunchUri = launchRaw;
                }
            }
        }
    }

    // 2. Extract <image ... src="..."> (prioritize placement="appLogoOverride")
    std::wstring fallbackImg;
    size_t imgPos = 0;
    while ((imgPos = xml.find(L"<image", imgPos)) != std::wstring::npos) {
        const size_t tagEnd = xml.find(L'>', imgPos);
        if (tagEnd == std::wstring::npos) break;
        const std::wstring imgTag = xml.substr(imgPos, tagEnd - imgPos + 1);
        const std::wstring rawSrc = ExtractXmlAttr(imgTag, L"src");
        if (!rawSrc.empty()) {
            const std::wstring normalized = NormalizeLocalImagePath(rawSrc);
            if (!normalized.empty()) {
                const std::wstring imgTagLo = ToLowerW(imgTag);
                if (imgTagLo.find(L"applogooverride") != std::wstring::npos) {
                    outAvatarPath = normalized;
                    break;
                }
                if (fallbackImg.empty()) {
                    fallbackImg = normalized;
                }
            }
        }
        imgPos = tagEnd + 1;
    }
    if (outAvatarPath.empty()) {
        outAvatarPath = std::move(fallbackImg);
    }

    // 3. Fallback: extract avatarPath=... from launch URI (e.g., NTQQ protocol payload)
    if (outAvatarPath.empty() && !outLaunchUri.empty()) {
        const std::wstring lo = ToLowerW(outLaunchUri);
        const size_t apPos = lo.find(L"avatarpath=");
        if (apPos != std::wstring::npos) {
            const size_t valStart = apPos + 11;
            size_t valEnd = outLaunchUri.find_first_of(L";&\"", valStart);
            if (valEnd == std::wstring::npos) valEnd = outLaunchUri.size();
            const std::wstring rawAp = outLaunchUri.substr(valStart, valEnd - valStart);
            outAvatarPath = NormalizeLocalImagePath(rawAp);
        }
    }

    // 4. Extract <text> elements
    std::vector<std::wstring> texts;
    size_t pos = 0;
    while (pos < xml.size()) {
        size_t open = xml.find(L"<text", pos);
        if (open == std::wstring::npos) break;
        size_t tagEnd = xml.find(L'>', open);
        if (tagEnd == std::wstring::npos) break;
        if (tagEnd > open && xml[tagEnd - 1] == L'/') {
            pos = tagEnd + 1;
            continue;
        }
        size_t close = xml.find(L"</text>", tagEnd + 1);
        if (close == std::wstring::npos) break;
        std::wstring val = TrimW(DecodeXmlEntities(xml.substr(tagEnd + 1, close - tagEnd - 1)));
        if (!val.empty()) {
            texts.push_back(std::move(val));
        }
        pos = close + 7;
        if (texts.size() >= 3) break;
    }

    if (texts.empty()) return false;
    outTitle = texts[0];
    if (texts.size() == 2) {
        outBody = texts[1];
    } else if (texts.size() >= 3) {
        outBody = texts[1] + L"\n" + texts[2];
    }
    return true;
}

bool NotificationCenter::ParseToastXml(const std::wstring& xml, std::wstring& outTitle, std::wstring& outBody) {
    std::wstring dummyAvatar, dummyLaunch;
    return ParseToastDetails(xml, outTitle, outBody, dummyAvatar, dummyLaunch);
}

bool NotificationCenter::ExtractAccountIdFromToast(
    const std::wstring& launchUri,
    const std::wstring& avatarPath,
    std::wstring& outAccountId,
    std::wstring& outTencentFilesRoot) {
    outAccountId.clear();
    outTencentFilesRoot.clear();

    // Priority 1: NTQQ launch URI parameter fuin=<digits>
    if (!launchUri.empty()) {
        const std::wstring lo = ToLowerW(launchUri);
        const size_t pos = lo.find(L"fuin=");
        if (pos != std::wstring::npos) {
            size_t s = pos + 5;
            size_t e = s;
            while (e < launchUri.size() && launchUri[e] >= L'0' && launchUri[e] <= L'9') {
                ++e;
            }
            const size_t len = e - s;
            if (len >= 5 && len <= 15) {
                outAccountId = launchUri.substr(s, len);
            }
        }
    }

    // Priority 2: Extract account folder & data root from avatarPath / launchUri
    // Supports NTQQ ("Tencent Files\<uin>\"), WeChat 3.x ("WeChat Files\<wxid>\"), WeChat 4.x ("xwechat_files\<wxid>\").
    auto tryExtractRoot = [&](const std::wstring& src) {
        if (src.empty()) return;
        std::wstring norm = src;
        std::replace(norm.begin(), norm.end(), L'/', L'\\');
        const std::wstring lo = ToLowerW(norm);

        // 2a. NTQQ: "Tencent Files\<5-15 digits>\..."
        {
            const std::wstring marker = L"tencent files\\";
            const size_t mPos = lo.find(marker);
            if (mPos != std::wstring::npos) {
                if (outTencentFilesRoot.empty()) {
                    outTencentFilesRoot = norm.substr(0, mPos + marker.size() - 1);
                }
                if (outAccountId.empty()) {
                    size_t s = mPos + marker.size();
                    size_t e = s;
                    while (e < norm.size() && norm[e] >= L'0' && norm[e] <= L'9') {
                        ++e;
                    }
                    const size_t len = e - s;
                    if (len >= 5 && len <= 15 && e < norm.size() && norm[e] == L'\\') {
                        outAccountId = norm.substr(s, len);
                    }
                }
                return;
            }
        }

        // 2b. WeChat 3.x & 4.x: "WeChat Files\<wxid>\..." or "xwechat_files\<wxid>\..."
        const std::wstring wxMarkers[2] = {L"wechat files\\", L"xwechat_files\\"};
        for (const auto& marker : wxMarkers) {
            const size_t mPos = lo.find(marker);
            if (mPos == std::wstring::npos) continue;
            if (outTencentFilesRoot.empty()) {
                outTencentFilesRoot = norm.substr(0, mPos + marker.size() - 1);
            }
            if (outAccountId.empty()) {
                const size_t s = mPos + marker.size();
                const size_t e = norm.find(L'\\', s);
                if (e != std::wstring::npos && e > s) {
                    const std::wstring seg = norm.substr(s, e - s);
                    const std::wstring segLo = ToLowerW(seg);
                    if (segLo != L"all users" && segLo != L"all_users" &&
                        segLo != L"applet" && segLo != L"wmpf" && segLo != L"backup") {
                        outAccountId = seg;
                    }
                }
            }
            return;
        }
    };
    tryExtractRoot(avatarPath);
    if (outAccountId.empty() || outTencentFilesRoot.empty()) {
        tryExtractRoot(launchUri);
    }

    return !outAccountId.empty();
}

bool NotificationCenter::PreloadIconPixels(AppNotification& notif) {
    notif.iconPbgra.clear();
    notif.iconW = 0;
    notif.iconH = 0;
    notif.iconIsPhoto = false;

    // Priority 1: Real sender avatar image from Toast XML (pre-decoded & pre-rounded via WIC).
    if (!notif.avatarPath.empty()) {
        const DWORD attrs = GetFileAttributesW(notif.avatarPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ComPtr<IWICImagingFactory> wic;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&wic))) && wic) {
                ComPtr<IWICBitmapDecoder> decoder;
                if (SUCCEEDED(wic->CreateDecoderFromFilename(
                        notif.avatarPath.c_str(), nullptr, GENERIC_READ,
                        WICDecodeMetadataCacheOnLoad, &decoder)) && decoder) {
                    ComPtr<IWICBitmapFrameDecode> frame;
                    if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
                        UINT srcW = 0, srcH = 0;
                        if (SUCCEEDED(frame->GetSize(&srcW, &srcH)) && srcW > 0 && srcH > 0) {
                            constexpr UINT kSize = 96;
                            ComPtr<IWICBitmapScaler> scaler;
                            ComPtr<IWICFormatConverter> converter;
                            if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
                                SUCCEEDED(scaler->Initialize(frame.Get(), kSize, kSize,
                                                             WICBitmapInterpolationModeHighQualityCubic)) &&
                                SUCCEEDED(wic->CreateFormatConverter(&converter)) && converter &&
                                SUCCEEDED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                                                WICBitmapPaletteTypeCustom))) {
                                const UINT stride = kSize * 4;
                                std::vector<uint8_t> pixels(static_cast<size_t>(stride) * kSize);
                                if (SUCCEEDED(converter->CopyPixels(nullptr, stride,
                                                                    static_cast<UINT>(pixels.size()),
                                                                    pixels.data()))) {
                                    // Bake anti-aliased rounded squircle alpha mask (matches 12dip on 42dip).
                                    ApplyRoundedRectAlphaMask(pixels, static_cast<int>(kSize),
                                                              static_cast<int>(kSize), 27.4f);
                                    notif.iconPbgra = std::move(pixels);
                                    notif.iconW = static_cast<int>(kSize);
                                    notif.iconH = static_cast<int>(kSize);
                                    notif.iconIsPhoto = true;
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Priority 2: Universal cross-machine NotificationAppCatalog (cache -> AppsFolder -> Registry/WPN -> Running/Tray)
    {
        std::wstring resolvedName;
        if (NotificationAppCatalog::Instance().ResolveAndCacheIconPixels(
                notif.rawAumid, notif.exeStem, notif.appExePath,
                notif.iconPbgra, notif.iconW, notif.iconH, resolvedName)) {
            if (!resolvedName.empty() &&
                (notif.appName.empty() || notif.appName == L"系统通知" ||
                 ToLowerW(notif.appName) == ToLowerW(notif.rawAumid) ||
                 ToLowerW(notif.appName) == ToLowerW(notif.exeStem))) {
                notif.appName = resolvedName;
            }
            notif.iconIsPhoto = false;
            return true;
        }
    }

    // Priority 3: Real application icon (e.g., QQ.exe / WeChat.exe / Feishu.exe).
    std::wstring path = notif.appExePath;
    if (path.empty() && !notif.exeStem.empty()) {
        path = NotificationCenter::Instance().ResolveAppExePath(notif.exeStem);
        notif.appExePath = path;
    }
    if (!path.empty()) {
        const IconPixels px = IconLoader::LoadForDockItem(
            WideToUtf8(!notif.exeStem.empty() ? notif.exeStem : notif.appId), path, 96);
        if (px.HasVisiblePixels()) {
            notif.iconPbgra = px.bgra;
            notif.iconW = px.width;
            notif.iconH = px.height;
            notif.iconIsPhoto = false;
            return true;
        }
    }
    return false;
}

DWORD NotificationCenter::ResolveAccountPid(
    const std::wstring& exeStem,
    const std::wstring& accountId,
    const std::wstring& avatarPath) {
    if (accountId.empty() || exeStem.empty()) return 0;
    const std::wstring normStem = NormalizeKey(exeStem);

    std::wstring extractedId, extractedRoot;
    ExtractAccountIdFromToast(L"", avatarPath, extractedId, extractedRoot);

    std::wstring rememberedRoot;
    {
        std::lock_guard lock(mutex_);
        if (!extractedRoot.empty()) {
            if (normStem == L"qq") tencentFilesRoot_ = extractedRoot;
            else if (normStem == L"wechat") wechatFilesRoot_ = extractedRoot;
        }
        rememberedRoot = (normStem == L"wechat") ? wechatFilesRoot_ : tencentFilesRoot_;
        auto it = accountPidCache_.find(accountId);
        if (it != accountPidCache_.end() && it->second != 0) {
            const DWORD cachedPid = it->second;
            if (NormalizeKey(QueryExePathFromPid(cachedPid)) == normStem) {
                return cachedPid;
            }
            accountPidCache_.erase(it);
        }
    }

    if (normStem != L"qq" && normStem != L"wechat") return 0;

    std::vector<std::wstring> candidateRoots;
    if (!extractedRoot.empty()) candidateRoots.push_back(extractedRoot);
    if (!rememberedRoot.empty() && rememberedRoot != extractedRoot) candidateRoots.push_back(rememberedRoot);
    const std::wstring exePath = ResolveAppExePath(normStem);
    PWSTR docsPath = nullptr;
    std::wstring docsDir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docsPath)) && docsPath) {
        docsDir = docsPath;
        CoTaskMemFree(docsPath);
    }

    std::vector<std::filesystem::path> candidateDbDirs;
    if (normStem == L"qq") {
        if (!exePath.empty()) {
            std::filesystem::path ep(exePath);
            if (ep.has_parent_path() && ep.parent_path().has_parent_path()) {
                candidateRoots.push_back((ep.parent_path().parent_path() / L"Tencent Files").wstring());
            }
        }
        if (!docsDir.empty()) candidateRoots.push_back(docsDir + L"\\Tencent Files");
        candidateRoots.push_back(L"D:\\Tencent\\Tencent Files");
        for (const auto& root : candidateRoots) {
            candidateDbDirs.push_back(std::filesystem::path(root) / accountId / L"nt_qq" / L"nt_db");
        }
    } else {
        // WeChat 3.x (WeChat Files\<wxid>\Msg) & WeChat 4.x (xwechat_files\<wxid>\db_storage)
        if (!exePath.empty()) {
            std::filesystem::path ep(exePath);
            if (ep.has_parent_path() && ep.parent_path().has_parent_path()) {
                candidateRoots.push_back((ep.parent_path().parent_path() / L"WeChat Files").wstring());
                candidateRoots.push_back((ep.parent_path().parent_path() / L"xwechat_files").wstring());
            }
        }
        if (!docsDir.empty()) {
            candidateRoots.push_back(docsDir + L"\\WeChat Files");
            candidateRoots.push_back(docsDir + L"\\xwechat_files");
        }
        for (const auto& root : candidateRoots) {
            candidateDbDirs.push_back(std::filesystem::path(root) / accountId / L"Msg");
            candidateDbDirs.push_back(std::filesystem::path(root) / accountId / L"db_storage");
            candidateDbDirs.push_back(std::filesystem::path(root) / accountId / L"msg");
        }
    }

    std::vector<std::wstring> dbFiles;
    std::error_code ec;
    for (const auto& dbDir : candidateDbDirs) {
        if (!std::filesystem::exists(dbDir, ec) || !std::filesystem::is_directory(dbDir, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(dbDir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const std::wstring ext = ToLowerW(entry.path().extension().wstring());
            if (ext == L".db" || ext == L".db-wal" || ext == L".db-shm") {
                dbFiles.push_back(entry.path().wstring());
                if (dbFiles.size() >= 6) break;
            }
        }
        if (!dbFiles.empty()) {
            std::lock_guard lock(mutex_);
            const std::wstring parentRoot = dbDir.parent_path().parent_path().wstring();
            if (normStem == L"qq" && tencentFilesRoot_.empty()) tencentFilesRoot_ = parentRoot;
            if (normStem == L"wechat" && wechatFilesRoot_.empty()) wechatFilesRoot_ = parentRoot;
            break;
        }
    }
    if (dbFiles.empty()) return 0;

    static RestartMgrApi rm;
    if (!rm.EnsureLoaded()) return 0;

    DWORD sess = 0;
    WCHAR key[64]{};
    if (rm.startSession(&sess, 0, key) != ERROR_SUCCESS) return 0;

    DWORD foundPid = 0;
    std::vector<LPCWSTR> ptrs;
    ptrs.reserve(dbFiles.size());
    for (const auto& f : dbFiles) ptrs.push_back(f.c_str());

    if (rm.registerResources(sess, static_cast<UINT>(ptrs.size()), ptrs.data(), 0, nullptr, 0, nullptr) == ERROR_SUCCESS) {
        UINT needed = 0;
        UINT cnt = 16;
        DWORD reason = 0;
        RmProcessInfoLocal info[16]{};
        const DWORD res = rm.getList(sess, &needed, &cnt, info, &reason);
        if (res == ERROR_SUCCESS) {
            for (UINT i = 0; i < cnt; ++i) {
                const DWORD pid = info[i].Process.dwProcessId;
                if (pid != 0 && NormalizeKey(QueryExePathFromPid(pid)) == normStem) {
                    foundPid = pid;
                    break;
                }
            }
        }
    }
    rm.endSession(sess);

    if (foundPid != 0) {
        std::lock_guard lock(mutex_);
        accountPidCache_[accountId] = foundPid;
    }
    return foundPid;
}

void NotificationCenter::SeedToastCapableStemsLocked() {
    static const wchar_t* const kKnownToastApps[] = {
        L"qq", L"wxwork", L"feishu", L"dingtalk", L"msedge", L"chrome",
        L"discord", L"telegram", L"slack", L"teams", L"code",
        L"hxoutlook", L"antigravity"
    };
    for (const wchar_t* s : kKnownToastApps) {
        toastCapableStems_.insert(s);
    }
}

bool NotificationCenter::IsToastCapableStem(const std::wstring& exeStem) const {
    const std::wstring k = NormalizeKey(exeStem);
    if (k.empty()) return false;
    std::lock_guard lock(mutex_);
    return toastCapableStems_.count(k) > 0;
}

void NotificationCenter::MarkToastCapableStem(const std::wstring& exeStem) {
    const std::wstring k = NormalizeKey(exeStem);
    if (k.empty()) return;
    std::lock_guard lock(mutex_);
    toastCapableStems_.insert(k);
}

void NotificationCenter::RecomputeAppBadgeLocked(const std::wstring& stem) {
    auto it = accountBadges_.find(stem);
    if (it == accountBadges_.end() || it->second.empty()) {
        badges_.erase(stem);
        return;
    }
    int total = 0;
    bool anyDot = false;
    for (const auto& ab : it->second) {
        if (ab.count > 0) total += ab.count;
        else if (ab.dotOnly) anyDot = true;
    }
    if (total > 0) {
        badges_[stem] = AppBadgeInfo{(std::min)(999, total), false};
    } else if (anyDot) {
        badges_[stem] = AppBadgeInfo{0, true};
    } else {
        badges_.erase(stem);
    }
}

int NotificationCenter::ParseUnreadFromWindowTitle(const std::wstring& title) {
    if (title.empty()) return 0;
    auto scanPair = [&](wchar_t openCh, wchar_t closeCh) -> int {
        size_t start = 0;
        while ((start = title.find(openCh, start)) != std::wstring::npos) {
            size_t end = title.find(closeCh, start + 1);
            if (end == std::wstring::npos) break;
            if (end > start + 1 && end - start <= 5) {
                bool allDigits = true;
                int val = 0;
                for (size_t i = start + 1; i < end; ++i) {
                    if (title[i] < L'0' || title[i] > L'9') {
                        allDigits = false;
                        break;
                    }
                    val = val * 10 + (title[i] - L'0');
                }
                if (allDigits && val > 0) return (std::min)(val, 999);
            }
            start = end + 1;
        }
        return 0;
    };

    if (int v = scanPair(L'(', L')'); v > 0) return v;
    if (int v = scanPair(L'（', L'）'); v > 0) return v;
    if (int v = scanPair(L'[', L']'); v > 0) return v;
    if (int v = scanPair(L'【', L'】'); v > 0) return v;
    return 0;
}

std::wstring NotificationCenter::MapAumidToExeStem(const std::wstring& aumid) {
    const std::wstring lo = ToLowerW(aumid);
    if (lo.find(L"qqmusic") != std::wstring::npos) return L"qqmusic";
    if (lo.find(L"ntqq") != std::wstring::npos ||
        (lo.find(L"qq") != std::wstring::npos && lo.find(L"music") == std::wstring::npos)) return L"qq";
    if (lo.find(L"wxwork") != std::wstring::npos) return L"wxwork";
    if (lo.find(L"wechat") != std::wstring::npos || lo.find(L"weixin") != std::wstring::npos) return L"wechat";
    if (lo.find(L"feishu") != std::wstring::npos || lo.find(L"lark") != std::wstring::npos) return L"feishu";
    if (lo.find(L"dingtalk") != std::wstring::npos) return L"dingtalk";
    if (lo.find(L"telegram") != std::wstring::npos) return L"telegram";
    if (lo.find(L"discord") != std::wstring::npos) return L"discord";
    if (lo.find(L"slack") != std::wstring::npos) return L"slack";
    if (lo.find(L"wemeet") != std::wstring::npos || lo.find(L"tencentmeeting") != std::wstring::npos) return L"wemeetapp";
    if (lo.find(L"msedge") != std::wstring::npos || lo.find(L"microsoft.edge") != std::wstring::npos ||
        lo.find(L"microsoftedge") != std::wstring::npos) return L"msedge";
    if (lo.find(L"chrome") != std::wstring::npos) return L"chrome";
    if (lo.find(L"outlook") != std::wstring::npos || lo.find(L"communicationsapps") != std::wstring::npos) return L"hxoutlook";
    if (lo.find(L"code") != std::wstring::npos && lo.find(L"visual") != std::wstring::npos) return L"code";
    if (lo.find(L"teams") != std::wstring::npos) return L"teams";
    if (lo.find(L"firefox") != std::wstring::npos) return L"firefox";
    if (lo.find(L"termius") != std::wstring::npos) return L"termius";

    std::wstring clean = lo;
    const size_t bang = clean.find(L'!');
    if (bang != std::wstring::npos) clean = clean.substr(0, bang);
    const size_t slash = clean.find_last_of(L"\\/");
    if (slash != std::wstring::npos) clean = clean.substr(slash + 1);
    const size_t dot = clean.rfind(L".exe");
    if (dot != std::wstring::npos) clean = clean.substr(0, dot);
    return NormalizeKey(clean);
}

std::wstring NotificationCenter::MapAumidToDisplayName(const std::wstring& aumid) {
    const std::wstring stem = MapAumidToExeStem(aumid);
    if (stem == L"wxwork") return L"企业微信";
    if (stem == L"wechat") return L"微信";
    if (stem == L"qq") return L"QQ";
    if (stem == L"qqmusic") return L"QQ 音乐";
    if (stem == L"feishu") return L"飞书";
    if (stem == L"dingtalk") return L"钉钉";
    if (stem == L"telegram") return L"Telegram";
    if (stem == L"discord") return L"Discord";
    if (stem == L"slack") return L"Slack";
    if (stem == L"wemeetapp") return L"腾讯会议";
    if (stem == L"msedge") return L"Microsoft Edge";
    if (stem == L"chrome") return L"Google Chrome";
    if (stem == L"hxoutlook") return L"邮件";
    if (stem == L"teams") return L"Microsoft Teams";
    if (stem == L"code") return L"VS Code";
    if (stem == L"firefox") return L"Firefox";

    const std::wstring lo = ToLowerW(aumid);
    if (lo.find(L"antigravity") != std::wstring::npos) return L"Antigravity";
    if (lo.find(L"windows.systemtoast.security") != std::wstring::npos) return L"Windows 安全中心";
    if (lo.find(L"windows.systemtoast") != std::wstring::npos) return L"Windows 系统";
    if (lo.find(L"windowspowershell") != std::wstring::npos) return L"PowerShell";

    if (!stem.empty()) {
        std::wstring res = stem;
        res[0] = static_cast<wchar_t>(std::towupper(res[0]));
        return res;
    }
    return L"系统通知";
}

void CALLBACK NotificationCenter::SuppressWinEventProc(
    HWINEVENTHOOK /*hook*/, DWORD event, HWND hwnd, LONG idObject, LONG /*idChild*/,
    DWORD /*dwEventThread*/, DWORD /*dwmsEventTime*/) {
    if (idObject != OBJID_WINDOW || !hwnd) return;
    auto& self = NotificationCenter::Instance();
    if (!self.IsCustomNotificationsEnabled()) return;

    const HWND known = self.knownToastHwnd_.load(std::memory_order_relaxed);
    const bool isTarget = (hwnd == known) || IsNativeToastWindow(hwnd);
    if (!isTarget) return;

    if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_LOCATIONCHANGE ||
        event == kEventObjectUncloaked || event == EVENT_OBJECT_CREATE ||
        event == EVENT_OBJECT_REORDER) {
        self.SuppressToastWindow(hwnd);
        HANDLE ev = g_pollNowEvent.load(std::memory_order_relaxed);
        if (ev) SetEvent(ev);
    }
}

void CALLBACK NotificationCenter::ForegroundWinEventProc(
    HWINEVENTHOOK /*hook*/, DWORD event, HWND hwnd, LONG idObject, LONG /*idChild*/,
    DWORD /*dwEventThread*/, DWORD /*dwmsEventTime*/) {
    if (event != EVENT_SYSTEM_FOREGROUND || idObject != OBJID_WINDOW || !hwnd) return;
    HWND host = g_notifyHostHwnd.load(std::memory_order_relaxed);
    if (host) {
        PostMessageW(host, kMsgForegroundChanged, 0, reinterpret_cast<LPARAM>(hwnd));
    }
}

void NotificationCenter::InstallHooksLocked() {
    if (!foregroundHook_) {
        foregroundHook_ = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
            nullptr, ForegroundWinEventProc, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    if (customEnabled_.load(std::memory_order_relaxed) && !suppressHook_) {
        suppressHook_ = SetWinEventHook(
            EVENT_OBJECT_CREATE, kEventObjectUncloaked,
            nullptr, SuppressWinEventProc, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
}

void NotificationCenter::RemoveHooksLocked() {
    if (suppressHook_) {
        UnhookWinEvent(suppressHook_);
        suppressHook_ = nullptr;
    }
    if (foregroundHook_) {
        UnhookWinEvent(foregroundHook_);
        foregroundHook_ = nullptr;
    }
}

void NotificationCenter::UpdateSuppressHook() {
    HWND host = nullptr;
    const bool enabled = customEnabled_.load(std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        if (!started_) return;
        host = hostHwnd_;
        if (enabled) {
            if (!suppressHook_) {
                suppressHook_ = SetWinEventHook(
                    EVENT_OBJECT_CREATE, kEventObjectUncloaked,
                    nullptr, SuppressWinEventProc, 0, 0,
                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            }
        } else if (suppressHook_) {
            UnhookWinEvent(suppressHook_);
            suppressHook_ = nullptr;
        }
    }
    if (enabled) {
        if (HWND tw = FindNativeToastWindow()) {
            SuppressToastWindow(tw);
        }
        if (host) SetTimer(host, kTimerSuppressGuard, 200, nullptr);
    } else {
        if (host) KillTimer(host, kTimerSuppressGuard);
        RestoreToastWindow();
    }
}

void NotificationCenter::Start(HWND hostHwnd) {
    if (!hostHwnd) return;
    const bool enabled = customEnabled_.load(std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex_);
        if (started_) return;
        hostHwnd_ = hostHwnd;
        g_notifyHostHwnd.store(hostHwnd, std::memory_order_relaxed);
        shellHookMsg_ = RegisterWindowMessageW(L"SHELLHOOK");
        RegisterShellHookWindow(hostHwnd_);
        SeedToastCapableStemsLocked();
        started_ = true;
        InstallHooksLocked();
    }
    if (enabled) {
        if (HWND tw = FindNativeToastWindow()) {
            SuppressToastWindow(tw);
        }
        SetTimer(hostHwnd, kTimerSuppressGuard, 200, nullptr);
    }
    StartDbWatcher();
    NotificationAppCatalog::Instance().Start();
    Logger::Instance().Info("NotificationCenter started (customEnabled=" + std::string(enabled ? "true" : "false") + ")");
}

void NotificationCenter::Stop() {
    NotificationAppCatalog::Instance().Stop();
    StopDbWatcher();
    HWND hostToDereg = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (!started_) return;
        started_ = false;
        RemoveHooksLocked();
        hostToDereg = hostHwnd_;
        hostHwnd_ = nullptr;
        g_notifyHostHwnd.store(nullptr, std::memory_order_relaxed);
    }
    if (hostToDereg) {
        KillTimer(hostToDereg, kTimerSuppressGuard);
        KillTimer(hostToDereg, kTimerFlashDebounce);
        DeregisterShellHookWindow(hostToDereg);
    }
    RestoreToastWindow();
    knownToastHwnd_.store(nullptr, std::memory_order_relaxed);
    if (!snapPath_.empty()) {
        DeleteFileW(snapPath_.c_str());
        DeleteFileW((snapPath_ + L"-wal").c_str());
        DeleteFileW((snapPath_ + L"-shm").c_str());
    }
    Logger::Instance().Info("NotificationCenter stopped and native Toast window restored");
}

void NotificationCenter::SetCustomNotificationsEnabled(bool enabled) {
    customEnabled_.store(enabled, std::memory_order_relaxed);
    UpdateSuppressHook();
}

void NotificationCenter::SetBadgeEnabled(bool enabled) {
    badgeEnabled_.store(enabled, std::memory_order_relaxed);
    BadgesChangedCallback cb;
    {
        std::lock_guard lock(mutex_);
        cb = onBadgesChanged_;
    }
    if (cb) cb();
}

void NotificationCenter::SetDoNotDisturb(bool enabled) {
    dndEnabled_.store(enabled, std::memory_order_relaxed);
    BadgesChangedCallback cb;
    {
        std::lock_guard lock(mutex_);
        cb = onBadgesChanged_;
    }
    if (cb) cb();
}

void NotificationCenter::SetCallbacks(NewNotificationCallback onNew, BadgesChangedCallback onBadgesChanged) {
    std::lock_guard lock(mutex_);
    onNew_ = std::move(onNew);
    onBadgesChanged_ = std::move(onBadgesChanged);
}

void NotificationCenter::SetAppPathResolver(ResolveAppPathCallback resolver) {
    std::lock_guard lock(mutex_);
    appPathResolver_ = std::move(resolver);
}

void NotificationCenter::StartDbWatcher() {
    PWSTR localApp = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) || !localApp) {
        return;
    }
    dbDir_ = std::wstring(localApp) + L"\\Microsoft\\Windows\\Notifications";
    CoTaskMemFree(localApp);
    dbPath_ = dbDir_ + L"\\wpndatabase.db";

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);
    snapPath_ = std::wstring(tempDir) + L"dg_wpn_snap_" + std::to_wstring(GetCurrentProcessId()) + L".db";

    if (GetFileAttributesW(dbPath_.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }

    stopWatcher_.store(false, std::memory_order_relaxed);
    if (!stopEvent_) stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    else ResetEvent(stopEvent_);
    if (!pollNowEvent_) pollNowEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    else ResetEvent(pollNowEvent_);
    if (!regNotifyEvent_) regNotifyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    else ResetEvent(regNotifyEvent_);
    g_pollNowEvent.store(pollNowEvent_, std::memory_order_relaxed);

    watcherThread_ = std::thread([this]() { DbWatcherThreadProc(); });
}

void NotificationCenter::StopDbWatcher() {
    stopWatcher_.store(true, std::memory_order_relaxed);
    g_pollNowEvent.store(nullptr, std::memory_order_relaxed);
    if (stopEvent_) SetEvent(stopEvent_);
    if (watcherThread_.joinable()) watcherThread_.join();
    if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
    if (pollNowEvent_) { CloseHandle(pollNowEvent_); pollNowEvent_ = nullptr; }
    if (regNotifyEvent_) { CloseHandle(regNotifyEvent_); regNotifyEvent_ = nullptr; }
}

bool NotificationCenter::CheckDbSignatureChanged() {
    uint64_t dbSize = 0, dbMtime = 0, walSize = 0, walMtime = 0;
    QueryFileMeta(dbPath_, dbSize, dbMtime);
    const std::wstring walPath = dbPath_ + L"-wal";
    QueryFileMeta(walPath, walSize, walMtime);
    const uint64_t walHash = (walSize > 0) ? HashFilePrefix(walPath, 32) : 0;

    const bool changed = (dbSize != lastDbSize_ || dbMtime != lastDbMtime_ ||
                          walSize != lastWalSize_ || walMtime != lastWalMtime_ ||
                          walHash != lastWalHdrHash_);
    if (changed) {
        lastDbSize_ = dbSize;
        lastDbMtime_ = dbMtime;
        lastWalSize_ = walSize;
        lastWalMtime_ = walMtime;
        lastWalHdrHash_ = walHash;
    }
    return changed;
}

void NotificationCenter::PollDatabaseOnce(bool baselineOnly) {
    static SqliteApi sql;
    if (!sql.EnsureLoaded()) return;

    if (!CopySharedFile(dbPath_, snapPath_)) return;
    if (!CopySharedFile(dbPath_ + L"-wal", snapPath_ + L"-wal")) {
        DeleteFileW((snapPath_ + L"-wal").c_str());
    }
    if (!CopySharedFile(dbPath_ + L"-shm", snapPath_ + L"-shm")) {
        DeleteFileW((snapPath_ + L"-shm").c_str());
    }

    sqlite3* db = nullptr;
    const std::string snapUtf8 = WideToUtf8(snapPath_);
    if (sql.open_v2(snapUtf8.c_str(), &db, kSqliteOpenReadWrite, nullptr) != kSqliteOk || !db) {
        if (db) sql.close(db);
        return;
    }

    if (baselineOnly) {
        sqlite3_stmt* stmt = nullptr;
        const char* q = "SELECT IFNULL(MAX([Order]), 0), IFNULL(MAX(Id), 0) FROM Notification WHERE Type = 'toast';";
        if (sql.prepare_v2(db, q, -1, &stmt, nullptr) == kSqliteOk && stmt) {
            if (sql.step(stmt) == kSqliteRow) {
                lastSeenOrder_ = sql.column_int64(stmt, 0);
                lastSeenRowId_ = sql.column_int64(stmt, 1);
            }
            sql.finalize(stmt);
        }
        sqlite3_stmt* seenStmt = nullptr;
        if (sql.prepare_v2(db, "SELECT Id FROM Notification WHERE Type = 'toast' ORDER BY Id DESC LIMIT 200;", -1, &seenStmt, nullptr) == kSqliteOk && seenStmt) {
            while (sql.step(seenStmt) == kSqliteRow) {
                const int64_t id = sql.column_int64(seenStmt, 0);
                if (seenRowIds_.insert(id).second) seenRowOrder_.push_back(id);
            }
            sql.finalize(seenStmt);
        }
        sqlite3_stmt* hStmt = nullptr;
        if (sql.prepare_v2(db,
                           "SELECT h.PrimaryId, IFNULL(h.HandlerType,''), IFNULL(a.AssetKey,''), IFNULL(a.AssetValue,'') "
                           "FROM NotificationHandler h LEFT JOIN HandlerAssets a ON h.RecordId = a.HandlerId;",
                           -1, &hStmt, nullptr) == kSqliteOk && hStmt) {
            std::vector<std::wstring> stems;
            std::unordered_map<std::wstring, WpnHandlerAsset> handlerMap;
            while (sql.step(hStmt) == kSqliteRow) {
                const std::wstring aumid = Utf8ToWide(
                    reinterpret_cast<const char*>(sql.column_text(hStmt, 0)), sql.column_bytes(hStmt, 0));
                const std::wstring hType = Utf8ToWide(
                    reinterpret_cast<const char*>(sql.column_text(hStmt, 1)), sql.column_bytes(hStmt, 1));
                const std::wstring aKey = Utf8ToWide(
                    reinterpret_cast<const char*>(sql.column_text(hStmt, 2)), sql.column_bytes(hStmt, 2));
                const std::wstring aVal = Utf8ToWide(
                    reinterpret_cast<const char*>(sql.column_text(hStmt, 3)), sql.column_bytes(hStmt, 3));
                const std::wstring st = MapAumidToExeStem(aumid);
                if (!st.empty()) stems.push_back(st);
                if (!aumid.empty() && hType != L"app:system") {
                    const std::wstring loId = ToLowerW(aumid);
                    auto& ha = handlerMap[loId];
                    ha.primaryId = aumid;
                    ha.handlerType = hType;
                    if (_wcsicmp(aKey.c_str(), L"DisplayName") == 0 && !aVal.empty()) {
                        ha.displayName = aVal;
                    } else if (_wcsicmp(aKey.c_str(), L"IconUri") == 0 && !aVal.empty()) {
                        ha.iconUri = aVal;
                    }
                }
            }
            sql.finalize(hStmt);
            {
                std::lock_guard lock(mutex_);
                SeedToastCapableStemsLocked();
                for (const auto& s : stems) toastCapableStems_.insert(s);
            }
            std::vector<WpnHandlerAsset> wpnList;
            wpnList.reserve(handlerMap.size());
            for (auto& [k, v] : handlerMap) {
                (void)k;
                wpnList.push_back(std::move(v));
            }
            NotificationAppCatalog::Instance().SyncFromWpnHandlers(wpnList);
        }
        sql.close(db);
        Logger::Instance().Info("WPN baseline ready: maxOrder=" + std::to_string(lastSeenOrder_) +
                                " maxId=" + std::to_string(lastSeenRowId_));
        return;
    }

    const char* q =
        "SELECT n.[Order], n.Id, IFNULL(h.PrimaryId,''), IFNULL(CAST(n.Payload AS TEXT),'') "
        "FROM Notification n LEFT JOIN NotificationHandler h ON n.HandlerId = h.RecordId "
        "WHERE (n.[Order] > ?1 OR n.Id > ?2) AND n.Type = 'toast' "
        "ORDER BY n.[Order] ASC LIMIT 20;";
    sqlite3_stmt* stmt = nullptr;
    if (sql.prepare_v2(db, q, -1, &stmt, nullptr) == kSqliteOk && stmt) {
        if (sql.bind_int64) {
            sql.bind_int64(stmt, 1, lastSeenOrder_);
            sql.bind_int64(stmt, 2, lastSeenRowId_);
        }
        while (sql.step(stmt) == kSqliteRow) {
            const int64_t orderVal = sql.column_int64(stmt, 0);
            const int64_t rowId = sql.column_int64(stmt, 1);
            if (orderVal > lastSeenOrder_) lastSeenOrder_ = orderVal;
            if (rowId > lastSeenRowId_) lastSeenRowId_ = rowId;

            if (!seenRowIds_.insert(rowId).second) {
                continue;
            }
            seenRowOrder_.push_back(rowId);
            if (seenRowOrder_.size() > 256) {
                seenRowIds_.erase(seenRowOrder_.front());
                seenRowOrder_.erase(seenRowOrder_.begin());
            }

            const unsigned char* aumidPtr = sql.column_text(stmt, 2);
            const int aumidLen = sql.column_bytes(stmt, 2);
            const unsigned char* payPtr = sql.column_text(stmt, 3);
            const int payLen = sql.column_bytes(stmt, 3);

            const std::wstring aumid = Utf8ToWide(reinterpret_cast<const char*>(aumidPtr), aumidLen);
            const std::wstring payload = Utf8ToWide(reinterpret_cast<const char*>(payPtr), payLen);

            std::wstring title, body, avatarPath, launchUri;
            if (!ParseToastDetails(payload, title, body, avatarPath, launchUri)) {
                continue;
            }

            std::wstring stem = MapAumidToExeStem(aumid);
            std::wstring appName = MapAumidToDisplayName(aumid);
            const std::wstring payLo = ToLowerW(payload);
            if (payLo.find(L"ntqq-notification://") != std::wstring::npos) {
                stem = L"qq";
                appName = L"QQ";
            }

            {
                std::lock_guard lock(mutex_);
                if (!stem.empty()) {
                    toastCapableStems_.insert(stem);
                    const std::wstring prefix = stem + L"#";
                    for (auto it = pendingFlashes_.begin(); it != pendingFlashes_.end();) {
                        if (it->first == stem || it->first.rfind(prefix, 0) == 0) {
                            it = pendingFlashes_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
            }

            AppNotification n;
            n.exeStem = stem;
            n.rawAumid = aumid;
            n.appId = stem.empty() ? NormalizeKey(aumid) : stem;
            n.appName = appName;
            // Upgrade generic/raw AUMID labels with real localized display names from universal catalog
            NotifAppEntry catEntry;
            if (NotificationAppCatalog::Instance().Lookup(aumid, stem, catEntry) &&
                !catEntry.displayName.empty()) {
                const bool knownLocalized =
                    (appName == L"QQ" || appName == L"微信" || appName == L"企业微信" ||
                     appName == L"QQ 音乐" || appName == L"飞书" || appName == L"钉钉" ||
                     appName == L"腾讯会议" || appName == L"邮件" || appName == L"Windows 安全中心" ||
                     appName == L"Windows 系统");
                if (!knownLocalized) {
                    n.appName = catEntry.displayName;
                }
            }
            n.title = std::move(title);
            n.body = std::move(body);
            n.avatarPath = std::move(avatarPath);
            n.launchUri = std::move(launchUri);
            n.appExePath = ResolveAppExePath(stem);

            std::wstring tcRoot;
            ExtractAccountIdFromToast(n.launchUri, n.avatarPath, n.accountId, tcRoot);
            if (!n.accountId.empty()) {
                n.sourcePid = ResolveAccountPid(stem, n.accountId, n.avatarPath);
            }

            // Pre-decode sender avatar or resolve real app icon from universal catalog off UI thread!
            PreloadIconPixels(n);

            // If first-time miss (e.g., unknown portable app), trigger async self-healing learner
            // so its icon is cached permanently for the 2nd notification AND hot-patched in history!
            if (n.iconPbgra.empty() && !n.rawAumid.empty()) {
                NotificationAppCatalog::Instance().LearnMissingAppAsync(
                    n.rawAumid, n.exeStem, n.appName,
                    [this](const std::wstring& learnedAumid, const NotifAppEntry& entry,
                           const std::vector<uint8_t>& pbgra, int w, int h) {
                        if (pbgra.empty() || w <= 0 || h <= 0) return;
                        BadgesChangedCallback cb;
                        bool patched = false;
                        {
                            std::lock_guard lock(mutex_);
                            const std::wstring want = ToLowerW(learnedAumid);
                            for (auto& hist : history_) {
                                if (!hist.rawAumid.empty() && ToLowerW(hist.rawAumid) == want &&
                                    hist.iconPbgra.empty()) {
                                    hist.iconPbgra = pbgra;
                                    hist.iconW = w;
                                    hist.iconH = h;
                                    hist.iconIsPhoto = false;
                                    if (!entry.displayName.empty()) {
                                        hist.appName = entry.displayName;
                                    }
                                    patched = true;
                                }
                            }
                            cb = onBadgesChanged_;
                        }
                        if (patched && cb) cb();
                    });
            }

            n.timestamp = std::chrono::system_clock::now();
            n.count = 1;
            n.unread = true;
            n.isFlashOnly = false;
            Logger::Instance().Info("Captured toast: id=" + std::to_string(rowId) +
                                    " app=" + WideToUtf8(n.appName) +
                                    " aumid=" + WideToUtf8(n.rawAumid) +
                                    " stem=" + WideToUtf8(n.exeStem) +
                                    " acct=" + WideToUtf8(n.accountId) +
                                    " pid=" + std::to_string(n.sourcePid) +
                                    " hasAvatar=" + std::string(n.avatarPath.empty() ? "0" : "1") +
                                    " preDecoded=" + std::string(n.iconPbgra.empty() ? "0" : "1") +
                                    " hasUri=" + std::string(n.launchUri.empty() ? "0" : "1"));
            EnqueueIncoming(std::move(n));
        }
        sql.finalize(stmt);
    }
    sql.close(db);
}

void NotificationCenter::DbWatcherThreadProc() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CheckDbSignatureChanged();
    PollDatabaseOnce(true);

    HKEY hRegKey = nullptr;
    auto armRegNotify = [&]() {
        if (!regNotifyEvent_) return;
        if (!hRegKey) {
            RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings",
                          0, KEY_NOTIFY, &hRegKey);
        }
        if (hRegKey) {
            RegNotifyChangeKeyValue(hRegKey, TRUE, REG_NOTIFY_CHANGE_LAST_SET, regNotifyEvent_, TRUE);
        }
    };
    armRegNotify();

    HANDLE waitHandles[3] = {stopEvent_, pollNowEvent_, regNotifyEvent_};
    while (!stopWatcher_.load(std::memory_order_relaxed)) {
        const DWORD res = WaitForMultipleObjects(3, waitHandles, FALSE, 250);
        if (res == WAIT_OBJECT_0) {
            break;
        }
        if (res == WAIT_OBJECT_0 + 2) {
            armRegNotify();
        }
        const bool sigChanged = CheckDbSignatureChanged();
        if (sigChanged || res == WAIT_OBJECT_0 + 1 || res == WAIT_OBJECT_0 + 2) {
            if (WaitForSingleObject(stopEvent_, 60) == WAIT_OBJECT_0) break;
            PollDatabaseOnce(false);
        }
    }

    if (hRegKey) {
        RegCloseKey(hRegKey);
    }
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
}

void NotificationCenter::EnqueueIncoming(AppNotification notif) {
    HWND host = nullptr;
    {
        std::lock_guard lock(mutex_);
        const ULONGLONG now = GetTickCount64();
        // Prune expired deduplication fingerprints (> 2000ms).
        recentFingerprints_.erase(
            std::remove_if(recentFingerprints_.begin(), recentFingerprints_.end(),
                           [now](const RecentFingerprint& fp) { return (now - fp.tick) > 2000ULL; }),
            recentFingerprints_.end());

        // Deduplicate identical real notifications arriving within 2 seconds.
        const std::wstring stem = !notif.exeStem.empty() ? NormalizeKey(notif.exeStem) : NormalizeKey(notif.appId);
        if (!notif.isFlashOnly && !stem.empty()) {
            const std::wstring fpKey = stem + L"|" + notif.accountId + L"|" + notif.title + L"|" + notif.body;
            for (const auto& fp : recentFingerprints_) {
                if (fp.key == fpKey) {
                    return;
                }
            }
            recentFingerprints_.push_back({fpKey, now});
        }

        notif.id = nextId_++;
        host = hostHwnd_;
        pendingQueue_.push_back(std::move(notif));
    }
    if (host) {
        PostMessageW(host, kMsgNotifArrived, 0, 0);
    }
}

void NotificationCenter::HandleShellFlash(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (hwnd == GetForegroundWindow()) return;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    const std::wstring rawPath = QueryExePathFromPid(pid);
    const std::wstring stem = NormalizeKey(rawPath);
    if (stem.empty() || stem == L"explorer" || stem == L"deskgrid_native" ||
        stem == L"qqkit" || stem == L"qqex" ||
        stem.find(L"deskgrid") != std::wstring::npos) {
        return;
    }

    wchar_t titleBuf[256]{};
    GetWindowTextW(hwnd, titleBuf, static_cast<int>(std::size(titleBuf)));
    const std::wstring winTitle(titleBuf);
    const int parsedCount = ParseUnreadFromWindowTitle(winTitle);

    // For Toast-capable apps (e.g. QQ, Feishu, Chrome, Edge, Discord, Telegram),
    // NEVER pop a generic HSHELL_FLASH banner — wait for the real Toast with sender & avatar!
    if (IsToastCapableStem(stem)) {
        if (parsedCount > 0) {
            BadgesChangedCallback cb;
            {
                std::lock_guard lock(mutex_);
                auto& vec = accountBadges_[stem];
                AccountBadgeInfo* match = nullptr;
                for (auto& ab : vec) {
                    if (pid != 0 && ab.pid == pid) {
                        match = &ab;
                        break;
                    }
                }
                if (!match) {
                    vec.push_back(AccountBadgeInfo{parsedCount, false, pid, L"", L"", L""});
                } else {
                    match->count = (std::max)(match->count, parsedCount);
                    match->dotOnly = false;
                }
                RecomputeAppBadgeLocked(stem);
                cb = onBadgesChanged_;
            }
            if (cb) cb();
        }
        return;
    }

    const ULONGLONG now = GetTickCount64();
    const std::wstring flashKey = stem + L"#" + std::to_wstring(pid);
    HWND host = nullptr;
    {
        std::lock_guard lock(mutex_);
        auto it = lastFlashTick_.find(flashKey);
        if (it != lastFlashTick_.end() && (now - it->second) < 8000ULL) {
            if (parsedCount > 0) {
                auto& vec = accountBadges_[stem];
                AccountBadgeInfo* match = nullptr;
                for (auto& ab : vec) {
                    if (pid != 0 && ab.pid == pid) {
                        match = &ab;
                        break;
                    }
                }
                if (!match) vec.push_back(AccountBadgeInfo{parsedCount, false, pid, L"", L"", L""});
                else {
                    match->count = (std::max)(match->count, parsedCount);
                    match->dotOnly = false;
                }
                RecomputeAppBadgeLocked(stem);
            }
            return;
        }
        lastFlashTick_[flashKey] = now;

        AppNotification n;
        n.exeStem = stem;
        n.appId = stem;
        n.appExePath = rawPath;
        n.appName = MapAumidToDisplayName(stem);
        if (n.appName.empty() && !winTitle.empty()) n.appName = winTitle;
        n.title = n.appName;
        if (parsedCount > 0) {
            n.body = L"有 " + std::to_wstring(parsedCount) + L" 条未读消息，点击查看";
            n.count = parsedCount;
        } else {
            const bool usefulTitle = !winTitle.empty() &&
                                     _wcsicmp(winTitle.c_str(), n.appName.c_str()) != 0;
            n.body = usefulTitle ? winTitle : L"收到新消息，点击切回对应账号";
            n.count = 1;
        }
        n.isFlashOnly = true;
        n.sourceHwnd = hwnd;
        n.sourcePid = pid;
        n.timestamp = std::chrono::system_clock::now();
        n.unread = true;

        // Debounce per (stem#pid) by 450ms so multi-open WeChat accounts never overwrite each other
        // and a trailing real Toast can still cancel the generic flash card.
        pendingFlashes_[flashKey] = PendingFlash{std::move(n), now + 450ULL};
        host = hostHwnd_;
    }
    if (host) {
        SetTimer(host, kTimerFlashDebounce, 120, nullptr);
    }
}

void NotificationCenter::FlushPendingFlashes() {
    const ULONGLONG now = GetTickCount64();
    std::vector<AppNotification> ready;
    bool anyLeft = false;
    HWND host = nullptr;
    {
        std::lock_guard lock(mutex_);
        host = hostHwnd_;
        for (auto it = pendingFlashes_.begin(); it != pendingFlashes_.end();) {
            if (it->second.dueTick <= now) {
                ready.push_back(std::move(it->second.notif));
                it = pendingFlashes_.erase(it);
            } else {
                anyLeft = true;
                ++it;
            }
        }
    }
    if (!anyLeft && host) {
        KillTimer(host, kTimerFlashDebounce);
    }
    for (auto& n : ready) {
        PreloadIconPixels(n);
        EnqueueIncoming(std::move(n));
    }
}

void NotificationCenter::DrainPendingQueue() {
    std::vector<AppNotification> items;
    NewNotificationCallback onNew;
    BadgesChangedCallback onBadges;
    {
        std::lock_guard lock(mutex_);
        if (pendingQueue_.empty()) return;
        items.swap(pendingQueue_);
        onNew = onNew_;
        onBadges = onBadgesChanged_;
        for (auto& n : items) {
            const std::wstring key = !n.exeStem.empty() ? NormalizeKey(n.exeStem) : NormalizeKey(n.appId);
            if (!key.empty()) {
                auto& vec = accountBadges_[key];
                AccountBadgeInfo* match = nullptr;
                for (auto& ab : vec) {
                    if (!n.accountId.empty() && !ab.accountId.empty() && ab.accountId == n.accountId) {
                        match = &ab;
                        break;
                    }
                    if (n.sourcePid != 0 && ab.pid != 0 && ab.pid == n.sourcePid) {
                        match = &ab;
                        break;
                    }
                    if (n.accountId.empty() && n.sourcePid == 0 && ab.accountId.empty() && ab.pid == 0) {
                        match = &ab;
                        break;
                    }
                }
                if (!match) {
                    AccountBadgeInfo ab;
                    ab.pid = n.sourcePid;
                    ab.accountId = n.accountId;
                    vec.push_back(std::move(ab));
                    match = &vec.back();
                } else {
                    if (match->pid == 0 && n.sourcePid != 0) match->pid = n.sourcePid;
                    if (match->accountId.empty() && !n.accountId.empty()) match->accountId = n.accountId;
                }
                if (n.isFlashOnly && n.count <= 0) {
                    if (match->count == 0) match->dotOnly = true;
                } else if (n.count > 0) {
                    if (n.sourceHwnd && n.isFlashOnly && n.count > 1) {
                        match->count = (std::max)(match->count, n.count);
                    } else {
                        match->count = (std::min)(999, match->count + n.count);
                    }
                    match->dotOnly = false;
                }
                if (!n.title.empty()) match->lastSender = n.title;
                if (!n.body.empty()) match->lastBody = n.body;
                RecomputeAppBadgeLocked(key);
            }
            // If a real Toast arrived, drop any prior generic flash entry for the same stem in history.
            if (!n.isFlashOnly && !key.empty()) {
                history_.erase(
                    std::remove_if(history_.begin(), history_.end(),
                                   [&key](const AppNotification& h) {
                                       const std::wstring hk = !h.exeStem.empty() ? NormalizeKey(h.exeStem) : NormalizeKey(h.appId);
                                       return h.isFlashOnly && hk == key;
                                   }),
                    history_.end());
            }
            history_.insert(history_.begin(), n);
            if (history_.size() > 60) {
                history_.resize(60);
            }
        }
    }
    if (onBadges) onBadges();
    if (onNew) {
        for (const auto& n : items) {
            onNew(n);
        }
    }
}

bool NotificationCenter::HandleHostMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgNotifArrived) {
        DrainPendingQueue();
        return true;
    }
    if (msg == kMsgForegroundChanged) {
        ClearBadgeForHwnd(reinterpret_cast<HWND>(lParam));
        return true;
    }
    if (msg == WM_TIMER && wParam == kTimerSuppressGuard) {
        if (customEnabled_.load(std::memory_order_relaxed)) {
            HWND tw = knownToastHwnd_.load(std::memory_order_relaxed);
            if (!tw || !IsWindow(tw)) {
                tw = FindNativeToastWindow();
            }
            if (tw && IsWindowVisible(tw)) {
                SuppressToastWindow(tw);
            }
        }
        return true;
    }
    if (msg == WM_TIMER && wParam == kTimerFlashDebounce) {
        FlushPendingFlashes();
        return true;
    }
    if (shellHookMsg_ != 0 && msg == shellHookMsg_) {
        if (wParam == HSHELL_FLASH || wParam == (HSHELL_FLASH | 0x8000)) {
            HandleShellFlash(reinterpret_cast<HWND>(lParam));
            return true;
        }
    }
    return false;
}

std::vector<AppNotification> NotificationCenter::RecentNotifications(size_t maxCount) const {
    std::lock_guard lock(mutex_);
    const size_t n = (std::min)(maxCount, history_.size());
    return std::vector<AppNotification>(history_.begin(), history_.begin() + static_cast<ptrdiff_t>(n));
}

std::unordered_map<std::wstring, AppBadgeInfo> NotificationCenter::BadgeSnapshot() const {
    std::lock_guard lock(mutex_);
    return badges_;
}

int NotificationCenter::TotalUnreadCount() const {
    std::lock_guard lock(mutex_);
    int total = 0;
    for (const auto& [k, b] : badges_) {
        if (b.count > 0) total += b.count;
        else if (b.dotOnly) total += 1;
    }
    return total;
}

AppBadgeInfo NotificationCenter::BadgeForApp(const std::wstring& exeOrPathOrName) const {
    if (!badgeEnabled_.load(std::memory_order_relaxed)) return {};
    const std::wstring key = NormalizeKey(exeOrPathOrName);
    if (key.empty()) return {};
    std::lock_guard lock(mutex_);
    auto it = badges_.find(key);
    if (it != badges_.end()) return it->second;
    return {};
}

AppBadgeInfo NotificationCenter::BadgeForAppCandidates(
    const std::wstring& exeBaseNameLower,
    const std::wstring& resolvedExePath,
    const std::wstring& launchPath,
    const std::wstring& displayName) const {
    if (!badgeEnabled_.load(std::memory_order_relaxed)) return {};
    const std::wstring cands[4] = {
        NormalizeKey(exeBaseNameLower),
        NormalizeKey(resolvedExePath),
        NormalizeKey(launchPath),
        NormalizeKey(displayName),
    };
    std::lock_guard lock(mutex_);
    for (const auto& k : cands) {
        if (k.empty()) continue;
        auto it = badges_.find(k);
        if (it != badges_.end() && it->second.HasBadge()) {
            return it->second;
        }
    }
    return {};
}

AccountBadgeInfo NotificationCenter::BadgeForAccount(
    const std::wstring& exeBaseNameLower,
    const std::wstring& resolvedExePath,
    const std::wstring& launchPath,
    const std::wstring& displayName,
    DWORD pid,
    const std::wstring& titleOrAlias) const {
    if (!badgeEnabled_.load(std::memory_order_relaxed)) return {};
    const std::wstring cands[4] = {
        NormalizeKey(exeBaseNameLower),
        NormalizeKey(resolvedExePath),
        NormalizeKey(launchPath),
        NormalizeKey(displayName),
    };
    std::lock_guard lock(mutex_);
    for (const auto& k : cands) {
        if (k.empty()) continue;
        auto it = accountBadges_.find(k);
        if (it == accountBadges_.end() || it->second.empty()) continue;
        // 1. Exact PID match
        if (pid != 0) {
            for (const auto& ab : it->second) {
                if (ab.pid == pid && ab.HasBadge()) {
                    return ab;
                }
            }
        }
        // 2. Match accountId appearing inside window title / custom alias
        if (!titleOrAlias.empty()) {
            for (const auto& ab : it->second) {
                if (!ab.accountId.empty() && titleOrAlias.find(ab.accountId) != std::wstring::npos && ab.HasBadge()) {
                    return ab;
                }
            }
        }
    }
    return {};
}

void NotificationCenter::ClearBadgeForApp(const std::wstring& keyRaw) {
    const std::wstring key = NormalizeKey(keyRaw);
    if (key.empty()) return;
    BadgesChangedCallback cb;
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        auto it = badges_.find(key);
        if (it != badges_.end()) {
            badges_.erase(it);
            changed = true;
        }
        if (accountBadges_.erase(key) > 0) changed = true;
        for (auto& n : history_) {
            if (NormalizeKey(n.exeStem) == key || NormalizeKey(n.appId) == key) {
                n.unread = false;
            }
        }
        cb = onBadgesChanged_;
    }
    if (changed && cb) cb();
}

void NotificationCenter::ClearBadgeForAppCandidates(
    const std::wstring& exeBaseNameLower,
    const std::wstring& resolvedExePath,
    const std::wstring& launchPath,
    const std::wstring& displayName) {
    const std::wstring cands[4] = {
        NormalizeKey(exeBaseNameLower),
        NormalizeKey(resolvedExePath),
        NormalizeKey(launchPath),
        NormalizeKey(displayName),
    };
    BadgesChangedCallback cb;
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        for (const auto& k : cands) {
            if (k.empty()) continue;
            auto it = badges_.find(k);
            if (it != badges_.end()) {
                badges_.erase(it);
                changed = true;
            }
            if (accountBadges_.erase(k) > 0) changed = true;
            for (auto& n : history_) {
                if (NormalizeKey(n.exeStem) == k || NormalizeKey(n.appId) == k) {
                    n.unread = false;
                }
            }
        }
        cb = onBadgesChanged_;
    }
    if (changed && cb) cb();
}

void NotificationCenter::ClearBadgeForAccount(
    const std::wstring& exeBaseNameLower,
    const std::wstring& resolvedExePath,
    const std::wstring& launchPath,
    const std::wstring& displayName,
    DWORD pid) {
    if (pid == 0) {
        ClearBadgeForAppCandidates(exeBaseNameLower, resolvedExePath, launchPath, displayName);
        return;
    }
    const std::wstring cands[4] = {
        NormalizeKey(exeBaseNameLower),
        NormalizeKey(resolvedExePath),
        NormalizeKey(launchPath),
        NormalizeKey(displayName),
    };
    BadgesChangedCallback cb;
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        for (const auto& k : cands) {
            if (k.empty()) continue;
            auto it = accountBadges_.find(k);
            if (it == accountBadges_.end()) continue;
            const size_t before = it->second.size();
            it->second.erase(
                std::remove_if(it->second.begin(), it->second.end(),
                               [pid](const AccountBadgeInfo& ab) { return ab.pid == pid; }),
                it->second.end());
            if (it->second.size() != before) {
                changed = true;
                RecomputeAppBadgeLocked(k);
                for (auto& n : history_) {
                    const std::wstring nk = !n.exeStem.empty() ? NormalizeKey(n.exeStem) : NormalizeKey(n.appId);
                    if (nk == k && n.sourcePid == pid) {
                        n.unread = false;
                    }
                }
            }
        }
        cb = onBadgesChanged_;
    }
    if (changed && cb) cb();
}

void NotificationCenter::ClearBadgeForHwnd(HWND hwnd) {
    if (!hwnd) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    const std::wstring stem = NormalizeKey(ExeStemFromHwnd(hwnd));
    if (stem.empty() || stem == L"qqkit" || stem == L"qqex") return;

    bool hasPidSpecific = false;
    {
        std::lock_guard lock(mutex_);
        auto it = accountBadges_.find(stem);
        if (it != accountBadges_.end()) {
            for (const auto& ab : it->second) {
                if (ab.pid != 0) {
                    hasPidSpecific = true;
                    break;
                }
            }
        }
    }
    if (hasPidSpecific && pid != 0) {
        ClearBadgeForAccount(stem, L"", L"", L"", pid);
    } else {
        ClearBadgeForApp(stem);
    }
}

void NotificationCenter::DismissNotification(uint64_t id) {
    BadgesChangedCallback cb;
    {
        std::lock_guard lock(mutex_);
        auto it = std::find_if(history_.begin(), history_.end(),
                               [id](const AppNotification& n) { return n.id == id; });
        if (it == history_.end()) return;
        const std::wstring removedKey = !it->exeStem.empty() ? NormalizeKey(it->exeStem) : NormalizeKey(it->appId);
        const DWORD removedPid = it->sourcePid;
        const std::wstring removedAcct = it->accountId;
        history_.erase(it);
        if (!removedKey.empty()) {
            bool anyUnreadForAcct = false;
            for (const auto& n : history_) {
                const std::wstring k = !n.exeStem.empty() ? NormalizeKey(n.exeStem) : NormalizeKey(n.appId);
                if (k == removedKey && n.unread) {
                    if ((removedPid != 0 && n.sourcePid == removedPid) ||
                        (!removedAcct.empty() && n.accountId == removedAcct) ||
                        (removedPid == 0 && removedAcct.empty())) {
                        anyUnreadForAcct = true;
                        break;
                    }
                }
            }
            if (!anyUnreadForAcct) {
                auto ait = accountBadges_.find(removedKey);
                if (ait != accountBadges_.end()) {
                    ait->second.erase(
                        std::remove_if(ait->second.begin(), ait->second.end(),
                                       [&](const AccountBadgeInfo& ab) {
                                           if (!removedAcct.empty() && ab.accountId == removedAcct) return true;
                                           if (removedPid != 0 && ab.pid == removedPid) return true;
                                           if (removedPid == 0 && removedAcct.empty() && ab.pid == 0 && ab.accountId.empty()) return true;
                                           return false;
                                       }),
                        ait->second.end());
                    RecomputeAppBadgeLocked(removedKey);
                } else {
                    badges_.erase(removedKey);
                }
            }
        }
        cb = onBadgesChanged_;
    }
    if (cb) cb();
}

void NotificationCenter::ClearAll() {
    BadgesChangedCallback cb;
    {
        std::lock_guard lock(mutex_);
        history_.clear();
        badges_.clear();
        accountBadges_.clear();
        cb = onBadgesChanged_;
    }
    if (cb) cb();
}

void NotificationCenter::ActivateNotification(const AppNotification& notif) {
    // 1. Immediately clear badge on UI thread (per-account when sourcePid is known).
    const std::wstring clearKey = !notif.exeStem.empty() ? notif.exeStem : notif.appId;
    if (notif.sourcePid != 0) {
        ClearBadgeForAccount(clearKey, L"", L"", L"", notif.sourcePid);
    } else {
        ClearBadgeForApp(clearKey);
    }

    // 2. Perform all cross-process activation asynchronously so the UI thread NEVER freezes!
    AppNotification copy = notif;
    copy.iconPbgra.clear(); // No need to copy pixel buffer onto detached thread.
    if (copy.appExePath.empty() && !copy.exeStem.empty()) {
        copy.appExePath = ResolveAppExePath(copy.exeStem);
    }

    std::thread([copy = std::move(copy)]() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool comOwned = SUCCEEDED(hr);

        auto done = [&]() {
            if (comOwned) CoUninitialize();
        };

        // Priority 1: Native protocol URI (e.g., ntqq-notification://... handled by timwp.exe!)
        if (!copy.launchUri.empty()) {
            Logger::Instance().Info("Activating notification via protocol URI for " + WideToUtf8(copy.exeStem));
            ShellExecuteW(nullptr, L"open", copy.launchUri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            done();
            return;
        }

        // Priority 2: Already-VISIBLE sourceHwnd (NEVER SW_SHOW a hidden window!).
        if (copy.sourceHwnd && IsWindow(copy.sourceHwnd) && IsWindowVisible(copy.sourceHwnd)) {
            if (IsIconic(copy.sourceHwnd)) ShowWindowAsync(copy.sourceHwnd, SW_RESTORE);
            SetForegroundWindow(copy.sourceHwnd);
            done();
            return;
        }

        // Priority 3: Already-VISIBLE normal top-level window matching exact exe stem (prefer exact sourcePid!).
        if (!copy.exeStem.empty()) {
            const std::wstring targetStem = NormalizeKey(copy.exeStem);
            struct EnumCtx {
                std::wstring stem;
                DWORD preferPid;
                HWND foundPreferred = nullptr;
                HWND foundAny = nullptr;
            } ctx{targetStem, copy.sourcePid, nullptr, nullptr};
            EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
                if (!IsWindowVisible(hwnd)) return TRUE;
                const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                if ((ex & WS_EX_TOOLWINDOW) || (ex & WS_EX_NOACTIVATE)) return TRUE;
                RECT rc{};
                if (!GetWindowRect(hwnd, &rc)) return TRUE;
                if ((rc.right - rc.left) < 200 || (rc.bottom - rc.top) < 150) return TRUE;
                auto* c = reinterpret_cast<EnumCtx*>(lp);
                if (NormalizeKey(ExeStemFromHwnd(hwnd)) == c->stem) {
                    wchar_t cls[64]{};
                    GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
                    if (wcscmp(cls, L"MSCTFIME UI") != 0 && wcscmp(cls, L"IME") != 0) {
                        DWORD wpid = 0;
                        GetWindowThreadProcessId(hwnd, &wpid);
                        if (c->preferPid != 0 && wpid == c->preferPid) {
                            c->foundPreferred = hwnd;
                            return FALSE;
                        }
                        if (!c->foundAny) c->foundAny = hwnd;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            HWND targetHwnd = ctx.foundPreferred ? ctx.foundPreferred : ctx.foundAny;
            if (targetHwnd) {
                if (IsIconic(targetHwnd)) ShowWindowAsync(targetHwnd, SW_RESTORE);
                SetForegroundWindow(targetHwnd);
                done();
                return;
            }

            // Priority 4: App is in the system tray -> safely click its real tray icon (prefer exact sourcePid!).
            const auto trays = SystemStatus::Instance().ListTrayIcons(false, false);
            const TrayIconEntry* fallbackTray = nullptr;
            for (const auto& t : trays) {
                DWORD pid = 0;
                if (t.ownerHwnd) GetWindowThreadProcessId(t.ownerHwnd, &pid);
                if (pid == 0) pid = t.ownerPid;
                if (pid != 0 && NormalizeKey(QueryExePathFromPid(pid)) == targetStem) {
                    if (copy.sourcePid != 0 && pid == copy.sourcePid) {
                        SystemStatus::Instance().ActivateTrayIcon(t, false);
                        done();
                        return;
                    }
                    if (!fallbackTray) fallbackTray = &t;
                }
            }
            if (fallbackTray) {
                SystemStatus::Instance().ActivateTrayIcon(*fallbackTray, false);
                done();
                return;
            }
        }

        // Priority 5: Safe single-instance launch fallback (never touches hidden overlay windows).
        if (!copy.appExePath.empty()) {
            ShellExecuteW(nullptr, L"open", copy.appExePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            done();
            return;
        }
        // Priority 6: Universal shell:AppsFolder\<AUMID> launch fallback (works for UWP/MSIX & unpinned apps!).
        if (!copy.rawAumid.empty()) {
            const std::wstring arg = L"shell:AppsFolder\\" + copy.rawAumid;
            ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        }
        done();
    }).detach();
}

void NotificationCenter::PushSyntheticNotification(
    const std::wstring& appId,
    const std::wstring& appName,
    const std::wstring& title,
    const std::wstring& body,
    const std::wstring& exeStem,
    bool isFlashOnly,
    int count,
    const std::wstring& avatarPath,
    const std::wstring& launchUri,
    DWORD sourcePid,
    const std::wstring& accountId) {
    AppNotification n;
    n.appId = appId;
    n.appName = appName;
    n.title = title;
    n.body = body;
    n.exeStem = exeStem.empty() ? NormalizeKey(appId) : NormalizeKey(exeStem);
    n.avatarPath = avatarPath;
    n.launchUri = launchUri;
    n.accountId = accountId;
    n.sourcePid = sourcePid;
    n.appExePath = ResolveAppExePath(n.exeStem);
    n.isFlashOnly = isFlashOnly;
    n.count = count;
    n.unread = true;
    n.timestamp = std::chrono::system_clock::now();

    if (hostHwnd_) {
        EnqueueIncoming(std::move(n));
    } else {
        std::lock_guard lock(mutex_);
        const ULONGLONG now = GetTickCount64();
        recentFingerprints_.erase(
            std::remove_if(recentFingerprints_.begin(), recentFingerprints_.end(),
                           [now](const RecentFingerprint& fp) { return (now - fp.tick) > 2000ULL; }),
            recentFingerprints_.end());
        const std::wstring key = !n.exeStem.empty() ? n.exeStem : NormalizeKey(n.appId);
        if (!n.isFlashOnly && !key.empty()) {
            const std::wstring fpKey = key + L"|" + n.accountId + L"|" + n.title + L"|" + n.body;
            for (const auto& fp : recentFingerprints_) {
                if (fp.key == fpKey) return;
            }
            recentFingerprints_.push_back({fpKey, now});
        }
        n.id = nextId_++;
        if (!key.empty()) {
            auto& vec = accountBadges_[key];
            AccountBadgeInfo* match = nullptr;
            for (auto& ab : vec) {
                if (!n.accountId.empty() && !ab.accountId.empty() && ab.accountId == n.accountId) {
                    match = &ab;
                    break;
                }
                if (n.sourcePid != 0 && ab.pid != 0 && ab.pid == n.sourcePid) {
                    match = &ab;
                    break;
                }
                if (n.accountId.empty() && n.sourcePid == 0 && ab.accountId.empty() && ab.pid == 0) {
                    match = &ab;
                    break;
                }
            }
            if (!match) {
                vec.push_back(AccountBadgeInfo{0, false, n.sourcePid, n.accountId, L"", L""});
                match = &vec.back();
            }
            if (n.isFlashOnly && n.count <= 0) {
                if (match->count == 0) match->dotOnly = true;
            } else if (n.count > 0) {
                match->count = (std::min)(999, match->count + n.count);
                match->dotOnly = false;
            }
            if (!n.title.empty()) match->lastSender = n.title;
            if (!n.body.empty()) match->lastBody = n.body;
            RecomputeAppBadgeLocked(key);
        }
        history_.insert(history_.begin(), std::move(n));
        if (history_.size() > 60) history_.resize(60);
    }
}

} // namespace dg
