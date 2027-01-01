#include "sys/update_checker.h"

#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cwctype>
#include <nlohmann/json.hpp>
#include <thread>

#include "app/logger.h"
#include "sys/app_launcher.h"

using nlohmann::json;

namespace dg {

namespace {

constexpr const wchar_t* kRainyFunHost = L"www.rainyfun.com";
constexpr const wchar_t* kRainyFunLatestPath = L"/api/apps/deskgrid/latest";
constexpr const wchar_t* kGitHubApiHost = L"api.github.com";
constexpr const wchar_t* kGitHubLatestPath = L"/repos/rainyfun/deskgrid-dock/releases/latest";

std::array<int, 3> ParseSemverTriplet(const std::string& raw) {
    std::array<int, 3> parts{0, 0, 0};
    size_t i = 0;
    while (i < raw.size() && std::isspace(static_cast<unsigned char>(raw[i]))) ++i;
    if (i < raw.size() && (raw[i] == 'v' || raw[i] == 'V')) ++i;

    for (int seg = 0; seg < 3 && i < raw.size(); ++seg) {
        int val = 0;
        bool anyDigit = false;
        while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
            val = val * 10 + (raw[i] - '0');
            if (val > 999999) val = 999999;
            anyDigit = true;
            ++i;
        }
        if (!anyDigit) break;
        parts[static_cast<size_t>(seg)] = val;
        if (i < raw.size() && raw[i] == '.') {
            ++i;
        } else {
            break; // Ignore -prerelease or +build suffix.
        }
    }
    return parts;
}

std::string NormalizeVersionString(const std::string& raw) {
    size_t start = 0;
    while (start < raw.size() && std::isspace(static_cast<unsigned char>(raw[start]))) ++start;
    if (start < raw.size() && (raw[start] == 'v' || raw[start] == 'V')) ++start;
    size_t end = raw.size();
    while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1]))) --end;
    return raw.substr(start, end - start);
}

std::wstring CleanChangelogSummary(const std::string& rawUtf8) {
    std::wstring s = AppLauncher::Utf8ToWide(rawUtf8);
    std::wstring out;
    out.reserve((std::min)(s.size(), static_cast<size_t>(140)));

    bool lastWasSpace = true;
    for (size_t i = 0; i < s.size() && out.size() < 120; ++i) {
        wchar_t ch = s[i];
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            if (!lastWasSpace) {
                out.push_back(L' ');
                lastWasSpace = true;
            }
            continue;
        }
        if (ch == L'#' || ch == L'*' || ch == L'`') continue;
        if ((ch == L'-' || ch == L'•') && lastWasSpace) continue;
        if (std::iswspace(ch)) {
            if (!lastWasSpace) {
                out.push_back(L' ');
                lastWasSpace = true;
            }
        } else {
            out.push_back(ch);
            lastWasSpace = false;
        }
    }
    while (!out.empty() && std::iswspace(out.back())) out.pop_back();
    if (s.size() > 120 && out.size() >= 116) {
        out.push_back(L'…');
    }
    return out;
}

std::string HttpGetJsonHttps(const wchar_t* host, const wchar_t* path, DWORD timeoutMs = 4500) {
    std::string body;
    HINTERNET hSession = WinHttpOpen(
        L"DeskGrid/1.0.1",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!hSession) return body;

    WinHttpSetTimeouts(hSession, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (hConnect) {
        HINTERNET hReq = WinHttpOpenRequest(
            hConnect,
            L"GET",
            path,
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE);
        if (hReq) {
            constexpr const wchar_t* kHeaders = L"Accept: application/json\r\n";
            if (WinHttpSendRequest(
                    hReq, kHeaders, static_cast<DWORD>(-1L),
                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr)) {
                DWORD status = 0;
                DWORD stLen = sizeof(status);
                WinHttpQueryHeaders(
                    hReq,
                    WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    &status, &stLen, WINHTTP_NO_HEADER_INDEX);
                if (status >= 200 && status < 300) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                        if (body.size() + avail > 256 * 1024) break;
                        const size_t cur = body.size();
                        body.resize(cur + avail);
                        DWORD read = 0;
                        if (!WinHttpReadData(hReq, body.data() + cur, avail, &read)) {
                            body.resize(cur);
                            break;
                        }
                        body.resize(cur + read);
                    }
                }
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return body;
}

bool EndsWithNoCase(const std::wstring& s, const wchar_t* suffix) {
    const size_t slen = wcslen(suffix);
    if (s.size() < slen) return false;
    for (size_t i = 0; i < slen; ++i) {
        if (std::towlower(s[s.size() - slen + i]) != std::towlower(suffix[i])) return false;
    }
    return true;
}

} // namespace

UpdateChecker& UpdateChecker::Instance() {
    static UpdateChecker inst;
    return inst;
}

int UpdateChecker::CompareSemver(const std::string& a, const std::string& b) {
    const auto pa = ParseSemverTriplet(a);
    const auto pb = ParseSemverTriplet(b);
    for (size_t i = 0; i < 3; ++i) {
        if (pa[i] < pb[i]) return -1;
        if (pa[i] > pb[i]) return 1;
    }
    return 0;
}

bool UpdateChecker::IsSafeHttpsUrl(const std::wstring& url) {
    if (url.size() <= 10) return false;
    constexpr const wchar_t* kPrefix = L"https://";
    for (size_t i = 0; i < 8; ++i) {
        if (std::towlower(url[i]) != kPrefix[i]) return false;
    }
    for (wchar_t ch : url) {
        if (ch <= 0x20 || ch == 0x7F || std::iswspace(ch)) return false;
    }
    return true;
}

bool UpdateChecker::ParseRainyFunJson(
    const std::string& jsonText,
    const std::string& currentVersion,
    UpdateCheckResult& out) {
    if (jsonText.empty()) return false;
    try {
        const json root = json::parse(jsonText);
        if (!root.is_object()) return false;
        const std::string rawVer = root.value("version", "");
        const std::string cleanVer = NormalizeVersionString(rawVer);
        if (cleanVer.empty()) return false;

        UpdateCheckResult res;
        res.currentVersion = NormalizeVersionString(currentVersion);
        res.latestVersion = cleanVer;
        res.changelog = CleanChangelogSummary(root.value("changelog", ""));
        res.fileSize = root.value("fileSize", static_cast<uint64_t>(0));
        res.source = L"rainyfun.com";

        const std::wstring dl = AppLauncher::Utf8ToWide(root.value("downloadUrl", ""));
        if (IsSafeHttpsUrl(dl)) res.downloadUrl = dl;
        const std::wstring page = AppLauncher::Utf8ToWide(root.value("pageUrl", ""));
        if (IsSafeHttpsUrl(page)) res.pageUrl = page;

        res.state = (CompareSemver(res.currentVersion, res.latestVersion) < 0)
            ? UpdateState::UpdateAvailable
            : UpdateState::UpToDate;
        out = std::move(res);
        return true;
    } catch (...) {
        return false;
    }
}

bool UpdateChecker::ParseGitHubReleaseJson(
    const std::string& jsonText,
    const std::string& currentVersion,
    UpdateCheckResult& out) {
    if (jsonText.empty()) return false;
    try {
        const json root = json::parse(jsonText);
        if (!root.is_object()) return false;
        const std::string tag = root.value("tag_name", "");
        const std::string cleanVer = NormalizeVersionString(tag);
        if (cleanVer.empty()) return false;

        UpdateCheckResult res;
        res.currentVersion = NormalizeVersionString(currentVersion);
        res.latestVersion = cleanVer;
        res.changelog = CleanChangelogSummary(root.value("body", ""));
        res.source = L"GitHub";

        const std::wstring htmlUrl = AppLauncher::Utf8ToWide(root.value("html_url", ""));
        if (IsSafeHttpsUrl(htmlUrl)) res.pageUrl = htmlUrl;

        std::wstring bestExe;
        uint64_t bestExeSize = 0;
        std::wstring bestZip;
        uint64_t bestZipSize = 0;
        if (root.contains("assets") && root["assets"].is_array()) {
            for (const auto& a : root["assets"]) {
                if (!a.is_object()) continue;
                const std::wstring url = AppLauncher::Utf8ToWide(a.value("browser_download_url", ""));
                if (!IsSafeHttpsUrl(url)) continue;
                const uint64_t sz = a.value("size", static_cast<uint64_t>(0));
                if (bestExe.empty() && EndsWithNoCase(url, L".exe")) {
                    bestExe = url;
                    bestExeSize = sz;
                } else if (bestZip.empty() && EndsWithNoCase(url, L".zip")) {
                    bestZip = url;
                    bestZipSize = sz;
                }
            }
        }
        if (!bestExe.empty()) {
            res.downloadUrl = bestExe;
            res.fileSize = bestExeSize;
        } else if (!bestZip.empty()) {
            res.downloadUrl = bestZip;
            res.fileSize = bestZipSize;
        }

        res.state = (CompareSemver(res.currentVersion, res.latestVersion) < 0)
            ? UpdateState::UpdateAvailable
            : UpdateState::UpToDate;
        out = std::move(res);
        return true;
    } catch (...) {
        return false;
    }
}

void UpdateChecker::CheckAsync(HWND notifyHwnd, UINT notifyMsg, bool userInitiated) {
    if (checking_.exchange(true)) return;
    stopRequested_.store(false);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        latestResult_.state = UpdateState::Checking;
        latestResult_.currentVersion = kCurrentVersion;
        latestResult_.errorMessage.clear();
    }

    std::thread([this, notifyHwnd, notifyMsg, userInitiated]() {
        UpdateCheckResult res;
        res.currentVersion = kCurrentVersion;
        res.state = UpdateState::Error;
        res.errorMessage = L"暂时无法连接更新服务器";

        bool parsed = false;
        const std::string primary = HttpGetJsonHttps(kRainyFunHost, kRainyFunLatestPath);
        if (!primary.empty()) {
            parsed = ParseRainyFunJson(primary, kCurrentVersion, res);
        }
        if (!parsed && !stopRequested_.load()) {
            const std::string fallback = HttpGetJsonHttps(kGitHubApiHost, kGitHubLatestPath);
            if (!fallback.empty()) {
                parsed = ParseGitHubReleaseJson(fallback, kCurrentVersion, res);
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            latestResult_ = res;
        }
        checking_.store(false);

        if (parsed && res.state == UpdateState::UpdateAvailable) {
            Logger::Instance().Info(
                "Update available: " + res.latestVersion + " via " + AppLauncher::WideToUtf8(res.source));
        }

        if (!stopRequested_.load() && notifyHwnd && IsWindow(notifyHwnd)) {
            PostMessageW(notifyHwnd, notifyMsg, userInitiated ? 1 : 0, 0);
        }
    }).detach();
}

UpdateCheckResult UpdateChecker::LatestResult() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latestResult_;
}

bool UpdateChecker::OpenDownloadPage() const {
    const UpdateCheckResult res = LatestResult();
    std::wstring target = kOfficialWebsiteUrl;
    if (IsSafeHttpsUrl(res.pageUrl)) {
        target = res.pageUrl;
    } else if (IsSafeHttpsUrl(res.downloadUrl)) {
        target = res.downloadUrl;
    }
    const HINSTANCE h = ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(h) > 32;
}

} // namespace dg
