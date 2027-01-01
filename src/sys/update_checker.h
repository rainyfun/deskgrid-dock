#pragma once

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace dg {

enum class UpdateState {
    Idle,
    Checking,
    UpToDate,
    UpdateAvailable,
    Error,
};

struct UpdateCheckResult {
    UpdateState state = UpdateState::Idle;
    std::string currentVersion;
    std::string latestVersion;
    std::wstring changelog;
    std::wstring downloadUrl;
    std::wstring pageUrl;
    std::wstring source;
    std::wstring errorMessage;
    uint64_t fileSize = 0;
};

class UpdateChecker {
public:
    static constexpr const char* kCurrentVersion = "1.0.1";
    static constexpr const wchar_t* kCurrentVersionW = L"1.0.1";
    static constexpr const wchar_t* kOfficialWebsiteUrl = L"https://www.rainyfun.com";

    static UpdateChecker& Instance();

    static int CompareSemver(const std::string& a, const std::string& b);
    static bool IsSafeHttpsUrl(const std::wstring& url);
    static bool ParseRainyFunJson(
        const std::string& jsonText,
        const std::string& currentVersion,
        UpdateCheckResult& out);
    static bool ParseGitHubReleaseJson(
        const std::string& jsonText,
        const std::string& currentVersion,
        UpdateCheckResult& out);

    void CheckAsync(HWND notifyHwnd, UINT notifyMsg, bool userInitiated);
    UpdateCheckResult LatestResult() const;
    bool IsChecking() const { return checking_.load(); }
    bool OpenDownloadPage() const;
    void Stop() { stopRequested_.store(true); }

private:
    UpdateChecker() = default;

    mutable std::mutex mutex_;
    UpdateCheckResult latestResult_{UpdateState::Idle, kCurrentVersion};
    std::atomic<bool> checking_{false};
    std::atomic<bool> stopRequested_{false};
};

} // namespace dg
