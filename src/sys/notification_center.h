#pragma once

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dg {

struct AppNotification {
    uint64_t id = 0;
    std::wstring appId;
    std::wstring rawAumid;    // Original Windows PrimaryId / AUMID for universal catalog lookup & launch
    std::wstring appName;
    std::wstring title;
    std::wstring body;
    std::wstring exeStem;
    std::wstring avatarPath;  // Real sender avatar file path (e.g., NTQQ local JPEG cache)
    std::wstring appExePath;  // Resolved real app .exe / .lnk path for real app icon fallback
    std::wstring launchUri;   // Protocol URI (e.g., ntqq-notification://...) for safe deep jump
    std::wstring accountId;   // Multi-account ID (e.g., NTQQ UIN from fuin= or avatar path)
    HWND sourceHwnd = nullptr;
    DWORD sourcePid = 0;
    std::vector<uint8_t> iconPbgra; // Pre-decoded PBGRA pixels (photo avatars pre-rounded on background thread)
    int iconW = 0;
    int iconH = 0;
    bool iconIsPhoto = false;
    std::chrono::system_clock::time_point timestamp = std::chrono::system_clock::now();
    int count = 1;
    bool unread = true;
    bool isFlashOnly = false;
};

struct AppBadgeInfo {
    int count = 0;
    bool dotOnly = false;
    bool HasBadge() const { return count > 0 || dotOnly; }
};

struct AccountBadgeInfo {
    int count = 0;
    bool dotOnly = false;
    DWORD pid = 0;
    std::wstring accountId;
    std::wstring lastSender;
    std::wstring lastBody;
    bool HasBadge() const { return count > 0 || dotOnly; }
};

class NotificationCenter {
public:
    using NewNotificationCallback = std::function<void(const AppNotification&)>;
    using BadgesChangedCallback = std::function<void()>;
    using ResolveAppPathCallback = std::function<std::wstring(const std::wstring& exeStem)>;

    static constexpr UINT kMsgNotifArrived = WM_APP + 141;
    static constexpr UINT kMsgForegroundChanged = WM_APP + 142;
    static constexpr UINT_PTR kTimerSuppressGuard = 5042;
    static constexpr UINT_PTR kTimerFlashDebounce = 5043;

    static NotificationCenter& Instance();

    void Start(HWND hostHwnd);
    void Stop();

    void SetCustomNotificationsEnabled(bool enabled);
    bool IsCustomNotificationsEnabled() const { return customEnabled_.load(std::memory_order_relaxed); }

    void SetBadgeEnabled(bool enabled);
    bool IsBadgeEnabled() const { return badgeEnabled_.load(std::memory_order_relaxed); }

    void SetDoNotDisturb(bool enabled);
    bool IsDoNotDisturb() const { return dndEnabled_.load(std::memory_order_relaxed); }

    void SetCallbacks(NewNotificationCallback onNew, BadgesChangedCallback onBadgesChanged);
    void SetAppPathResolver(ResolveAppPathCallback resolver);
    std::wstring ResolveAppExePath(const std::wstring& exeStem) const;

    // Call from hostHwnd's WndProc; returns true if handled.
    bool HandleHostMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    std::vector<AppNotification> RecentNotifications(size_t maxCount = 30) const;
    std::unordered_map<std::wstring, AppBadgeInfo> BadgeSnapshot() const;
    int TotalUnreadCount() const;
    AppBadgeInfo BadgeForApp(const std::wstring& exeOrPathOrName) const;
    AppBadgeInfo BadgeForAppCandidates(
        const std::wstring& exeBaseNameLower,
        const std::wstring& resolvedExePath,
        const std::wstring& launchPath,
        const std::wstring& displayName) const;
    AccountBadgeInfo BadgeForAccount(
        const std::wstring& exeBaseNameLower,
        const std::wstring& resolvedExePath,
        const std::wstring& launchPath,
        const std::wstring& displayName,
        DWORD pid,
        const std::wstring& titleOrAlias) const;

    void ClearBadgeForApp(const std::wstring& key);
    void ClearBadgeForAppCandidates(
        const std::wstring& exeBaseNameLower,
        const std::wstring& resolvedExePath,
        const std::wstring& launchPath,
        const std::wstring& displayName);
    void ClearBadgeForAccount(
        const std::wstring& exeBaseNameLower,
        const std::wstring& resolvedExePath,
        const std::wstring& launchPath,
        const std::wstring& displayName,
        DWORD pid);
    void ClearBadgeForHwnd(HWND hwnd);
    void DismissNotification(uint64_t id);
    void ClearAll();
    void ActivateNotification(const AppNotification& notif);

    bool IsToastCapableStem(const std::wstring& exeStem) const;
    void MarkToastCapableStem(const std::wstring& exeStem);

    void PushSyntheticNotification(
        const std::wstring& appId,
        const std::wstring& appName,
        const std::wstring& title,
        const std::wstring& body,
        const std::wstring& exeStem = L"",
        bool isFlashOnly = false,
        int count = 1,
        const std::wstring& avatarPath = L"",
        const std::wstring& launchUri = L"",
        DWORD sourcePid = 0,
        const std::wstring& accountId = L"");

    // Static testable helpers
    static bool ParseToastXml(const std::wstring& xml, std::wstring& outTitle, std::wstring& outBody);
    static bool ParseToastDetails(
        const std::wstring& xml,
        std::wstring& outTitle,
        std::wstring& outBody,
        std::wstring& outAvatarPath,
        std::wstring& outLaunchUri);
    static bool ExtractAccountIdFromToast(
        const std::wstring& launchUri,
        const std::wstring& avatarPath,
        std::wstring& outAccountId,
        std::wstring& outTencentFilesRoot);
    static bool PreloadIconPixels(AppNotification& notif);
    static int ParseUnreadFromWindowTitle(const std::wstring& title);
    static std::wstring MapAumidToExeStem(const std::wstring& aumid);
    static std::wstring MapAumidToDisplayName(const std::wstring& aumid);
    static std::wstring NormalizeKey(const std::wstring& raw);
    static HWND FindNativeToastWindow();
    static bool IsNativeToastWindow(HWND hwnd);
    static std::wstring FindRunningExePathByStem(const std::wstring& exeStem);

private:
    NotificationCenter() = default;
    ~NotificationCenter();
    NotificationCenter(const NotificationCenter&) = delete;
    NotificationCenter& operator=(const NotificationCenter&) = delete;

    void InstallHooksLocked();
    void RemoveHooksLocked();
    void UpdateSuppressHook();
    void SuppressToastWindow(HWND hwnd);
    void RestoreToastWindow();
    void StartDbWatcher();
    void StopDbWatcher();
    void DbWatcherThreadProc();
    bool CheckDbSignatureChanged();
    void PollDatabaseOnce(bool baselineOnly);
    void EnqueueIncoming(AppNotification notif);
    void HandleShellFlash(HWND hwnd);
    void FlushPendingFlashes();
    void DrainPendingQueue();
    void RecomputeAppBadgeLocked(const std::wstring& stem);
    void SeedToastCapableStemsLocked();
    DWORD ResolveAccountPid(const std::wstring& exeStem, const std::wstring& accountId, const std::wstring& avatarPath);

    static void CALLBACK SuppressWinEventProc(
        HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject, LONG idChild,
        DWORD dwEventThread, DWORD dwmsEventTime);
    static void CALLBACK ForegroundWinEventProc(
        HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject, LONG idChild,
        DWORD dwEventThread, DWORD dwmsEventTime);

    static std::wstring ExeStemFromHwnd(HWND hwnd);

    mutable std::mutex mutex_;
    HWND hostHwnd_ = nullptr;
    UINT shellHookMsg_ = 0;
    bool started_ = false;
    std::atomic<bool> customEnabled_{true};
    std::atomic<bool> badgeEnabled_{true};
    std::atomic<bool> dndEnabled_{false};
    std::atomic<HWND> knownToastHwnd_{nullptr};

    HWINEVENTHOOK suppressHook_ = nullptr;
    HWINEVENTHOOK foregroundHook_ = nullptr;

    NewNotificationCallback onNew_;
    BadgesChangedCallback onBadgesChanged_;
    ResolveAppPathCallback appPathResolver_;

    uint64_t nextId_ = 1;
    std::vector<AppNotification> history_;
    std::vector<AppNotification> pendingQueue_;
    std::unordered_map<std::wstring, AppBadgeInfo> badges_;
    std::unordered_map<std::wstring, std::vector<AccountBadgeInfo>> accountBadges_;
    std::unordered_set<std::wstring> toastCapableStems_;
    struct RecentFingerprint {
        std::wstring key;
        ULONGLONG tick = 0;
    };
    std::vector<RecentFingerprint> recentFingerprints_;
    struct PendingFlash {
        AppNotification notif;
        ULONGLONG dueTick = 0;
    };
    std::unordered_map<std::wstring, PendingFlash> pendingFlashes_;
    std::unordered_map<std::wstring, ULONGLONG> lastFlashTick_;
    std::unordered_map<std::wstring, DWORD> accountPidCache_;
    std::wstring tencentFilesRoot_;
    std::wstring wechatFilesRoot_;

    // WPN database watcher state
    std::atomic<bool> stopWatcher_{false};
    HANDLE stopEvent_ = nullptr;
    HANDLE pollNowEvent_ = nullptr;
    HANDLE regNotifyEvent_ = nullptr;
    std::thread watcherThread_;
    int64_t lastSeenOrder_ = 0;
    int64_t lastSeenRowId_ = 0;
    std::vector<int64_t> seenRowOrder_;
    std::unordered_set<int64_t> seenRowIds_;
    uint64_t lastDbSize_ = 0;
    uint64_t lastDbMtime_ = 0;
    uint64_t lastWalSize_ = 0;
    uint64_t lastWalMtime_ = 0;
    uint64_t lastWalHdrHash_ = 0;
    std::wstring dbDir_;
    std::wstring dbPath_;
    std::wstring snapPath_;
};

} // namespace dg
