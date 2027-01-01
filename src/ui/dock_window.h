#pragma once

#include <Windows.h>
#include <oleidl.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/config_store.h"
#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/app_launcher.h"
#include "sys/desktop_organizer.h"
#include "sys/icon_loader.h"
#include "sys/system_status.h"
#include "ui/dock_magnify.h"
#include "ui/drag_ghost.h"
#include "ui/folder_stack_popup.h"
#include "ui/group_drawer_popup.h"
#include "ui/organizer_popup.h"

namespace dg {

enum class DockDropZone {
    None,
    AppZone,
    Organizer,
    FolderHub,
    Trash,
};

struct WindowSwitcherPopup;

class DockWindow {
public:
    explicit DockWindow(D2DContext& ctx);
    ~DockWindow();

    DockWindow(const DockWindow&) = delete;
    DockWindow& operator=(const DockWindow&) = delete;

    bool Initialize(
        HINSTANCE hInstance,
        const AppConfig& config,
        bool showWindow = true,
        bool addTrayIcon = true);

    void Destroy();
    void RevealPrepared();

    void ReloadConfig(const AppConfig& config);
    void ShowAndRaise();
    void ToggleRevealByHotkey();
    void ShowTrayContextMenu(const POINT* anchorPt = nullptr);
    void SetDarkTheme(bool isDark);
    void SetThemeChangedCallback(std::function<void(bool isDark)> cb) { onThemeChanged_ = std::move(cb); }
    void SetReloadCallback(std::function<void()> cb) { onReloadCallback_ = std::move(cb); }
    void SetOpenSettingsCallback(std::function<void()> cb) { onOpenSettings_ = std::move(cb); }
    void SetRestoreTaskbarCallback(std::function<void()> cb) { onRestoreTaskbar_ = std::move(cb); }
    void SetCleanUninstallCallback(std::function<void()> cb) { onCleanUninstall_ = std::move(cb); }
    void SetAdjustingSettingsCallback(std::function<bool()> cb) { isAdjustingSettings_ = std::move(cb); }
    void SetOpenSpotlightCallback(std::function<void()> cb) { onOpenSpotlight_ = std::move(cb); }
    void SetFullscreenChangedCallback(std::function<void(bool hideMenuBar)> cb) { onFullscreenChanged_ = std::move(cb); }
    void SetDisplayEnvironmentChangedCallback(std::function<void()> cb) { onDisplayEnvironmentChanged_ = std::move(cb); }
    void SetPreviewRunningStatesForRender(int activeIndex, int minimizedIndex);

    bool RenderFrame(bool updateWindow = true);
    bool RenderWithHoverIndex(int hoverSlotIndex, bool updateWindow = false);
    bool SavePreviewPng(const std::wstring& path) const;

    bool IsAnimating() const { return animRunning_; }
    void StepFrame(double dtSeconds);

    static constexpr double kMaxTargetHz = 200.0;
    static int ComputeBaseRefreshDivisor(double displayHz, double maxCapHz = kMaxTargetHz);
    static double ComputeEffectiveHz(double displayHz, int divisor);

    void UpdateDisplayRefreshRate();
    void ReportRenderDurationMs(double renderMs);
    double DisplayRefreshHz() const { return displayHz_; }
    double TargetRefreshHz() const { return ComputeEffectiveHz(displayHz_, dynamicDivisor_); }
    int EffectiveDivisor() const { return dynamicDivisor_; }
    bool ShouldUseDwmFlush() const { return useDwmFlush_; }

    HWND Handle() const { return surface_.Handle(); }
    size_t LoadedIconCount() const { return loadedIconCount_; }
    size_t TotalAppCount() const { return items_.size(); }
    bool IsDarkTheme() const { return isDark_; }
    bool IsScreenPointOnTrash(POINT screenPt) const;
    bool IsInSelfOleDrag() const;
    DockDropZone ClassifyDropZone(POINT screenPt, int* outInsertIdx = nullptr) const;
    void SetTrashDragHover(bool hovering);
    void SetDropZoneHover(DockDropZone zone, int insertIdx = -1);
    void HandleDroppedFilesOnTrash(const std::vector<std::wstring>& paths);
    void HandleDroppedFilesOnOrganizer(const std::vector<std::wstring>& paths);
    void HandleDroppedFilesOnFolderHub(const std::vector<std::wstring>& paths);
    void HandleDroppedFilesOnDock(const std::vector<std::wstring>& paths, int insertIdx = -1);
    void ToggleOrganizerPopup(const std::string& initialGroup = "");
    void OpenGroupDrawerPopup(int slotIdx);
    void OpenFolderHubPopup(bool toggleIfVisible);
    double LastBaseSize() const { return fittedBaseSize_; }
    double LastMaxScale() const { return fittedMaxScale_; }
    const std::vector<std::string>& LeftToolOrder() const { return config_.settings.leftToolOrder; }
    const std::vector<std::string>& RightStackOrder() const { return config_.settings.rightStackOrder; }
    const std::vector<DockItem>& CurrentItems() const { return config_.items; }
    // Remove Dock items that point at organized entries (by id or path) or at vanished "org_" files.
    bool PurgeOrganizedItems(const std::vector<OrganizedEntry>& entries);
    // Re-add Dock items for entries re-pinned from the remembered last-session snapshot.
    void PinSnapshotEntries();
    void RefreshNotificationBadges();
    void TriggerBadgeBounceForApp(const std::wstring& exeOrName);
    const LayeredSurface& Surface() const { return surface_; }

private:
    struct SlotState {
        std::string id;
        std::wstring displayName;
        DockItemTarget target;
        bool isSpotlight = false;
        bool isOrganizer = false;
        bool isSettings = false;
        bool isGroupStack = false;
        bool isFolderHub = false;
        bool isTrash = false;
        std::string groupName;
        std::vector<Microsoft::WRL::ComPtr<ID2D1Bitmap>> groupThumbs;
        int configItemIdx = -1;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        bool hasBitmap = false;
        double currentSize = magnify::BASE_SIZE;
        double targetSize = magnify::BASE_SIZE;
        double bounceOffset = 0.0;
        double bounceVel = 0.0;
        double visualOffsetX = 0.0;
        double liftOffset = 0.0;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void ApplyConfig(const AppConfig& config);
    void DetectTheme();
    void RecomputeWindowBounds();
    void UploadIcons();
    void UploadBitmapForSlot(SlotState& slot, const IconPixels& pixels);
    void EnsureResources();
    void ReleaseResources();

    void UpdateTargetsAndStartAnim();
    void OnPollTick();
    void OnForegroundCheckTick();
    RECT ComputeDockShelfScreenRect() const;
    void SaveNativeConfig();
    bool IsCursorInActiveDockRect(double& outDipX, double& outDipY) const;
    void EnsureShelfGradients();

    void OnMouseMove(int px, int py);
    void OnMouseLeave();
    void OnLeftButtonDown(int px, int py);
    void OnLeftButtonUp(int px, int py);
    void OnMiddleButtonUp(int px, int py);
    void OnRightButtonUp(int px, int py);
    void OnDropFiles(HDROP hDrop);
    int HitTestSlot(double dipX, double dipY) const;
    void ShowSlotContextMenu(int slotIndex, POINT screenPt);
    void UpdateWindowSwitcherForHover();
    void HideWindowSwitcher();
    void SetAccountAlias(const std::string& slotId, DWORD pid, int orderIdx, const std::wstring& alias);

    void AddSystemTrayIcon();
    void RemoveSystemTrayIcon();

    void DrawDockShelf(ID2D1DCRenderTarget* rt, float shelfLeft, float shelfTop, float shelfW, float shelfH);
    void DrawFolderStackVector(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, const std::wstring& name, bool isOpen);
    void DrawRecycleBinVector(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, bool isEmpty);
    void DrawFallbackIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, const std::wstring& label);
    void DrawTooltip(ID2D1DCRenderTarget* rt, const std::wstring& text, float centerX, float anchorTopY, float winW);

    D2DContext& ctx_;
    LayeredSurface surface_;
    HINSTANCE hInstance_ = nullptr;

    AppConfig config_;
    std::vector<SlotState> slots_;
    std::vector<DockItemTarget> items_;
    std::unordered_map<std::string, RunningEntry> runningMap_;

    int appStartIndex_ = 3;    // first user app slot (after left tools)
    int appEndIndex_ = 3;      // one past last user app slot (equals groupStackStartIndex_)
    int groupStackStartIndex_ = 3; // first pinned Multi-Stack group icon / Folder Hub slot
    int folderHubIndex_ = 3;   // index of the single classic-blue Folder Hub icon
    int rightStackEndIndex_ = 4; // one past last right stack slot (equals trash slot)
    std::vector<int> DividerIndices() const;
    bool IsLeftToolSlot(int slotIdx) const { return slotIdx >= 0 && slotIdx < appStartIndex_; }
    bool IsUserAppSlot(int slotIdx) const { return slotIdx >= appStartIndex_ && slotIdx < appEndIndex_; }
    bool IsRightStackSlot(int slotIdx) const { return slotIdx >= groupStackStartIndex_ && slotIdx < rightStackEndIndex_; }
    int UserAppIndex(int slotIdx) const { return slotIdx - appStartIndex_; }
    static bool IsSystemSlot(const SlotState& s) {
        return s.isSpotlight || s.isOrganizer || s.isSettings || s.isGroupStack || s.isFolderHub || s.isTrash;
    }
    double preferredIconSize_ = magnify::BASE_SIZE;
    double preferredMaxScale_ = magnify::MAX_SCALE;
    double maxSpanRatio_ = magnify::DOCK_MAX_SPAN_RATIO;
    float shelfGlassOpacity_ = 0.86f;
    double maxOuterSpan_ = 1400.0;
    double hoverOuterSpan_ = 1400.0;
    double fittedBaseSize_ = magnify::BASE_SIZE;
    double fittedMaxScale_ = magnify::MAX_SCALE;
    double dockBottomOffset_ = 32.0;

    bool isDark_ = false;
    bool themeOverrideSet_ = false;
    bool themeOverrideDark_ = false;
    bool trashEmpty_ = true;
    bool hiddenByFullscreen_ = false;
    bool autoHideRevealed_ = false;
    ULONGLONG autoHideHoldUntil_ = 0;
    ULONGLONG autoHideEdgeSince_ = 0;
    bool manualRevealActive_ = false;
    ULONGLONG manualRevealUntil_ = 0;
    bool menuBarHiddenByFs_ = false;
    bool surfaceShown_ = false;
    bool trackingLeave_ = false;
    bool animRunning_ = false;
    bool trayAdded_ = false;
    bool trayMenuOpen_ = false;
    HICON trayIcon_ = nullptr;
    IDropTarget* dropTarget_ = nullptr;

    // Modeless Liquid Glass multi-window hover switcher card (Scheme B + 1+2)
    std::unique_ptr<WindowSwitcherPopup> windowSwitcher_;
    int switcherSlotIndex_ = -1;
    ULONGLONG switcherHideDeadline_ = 0;
    std::unordered_map<std::string, std::unordered_map<DWORD, std::wstring>> sessionPidAliases_;

    // Pop-up / slide-down visibility animation (0.0 = hidden below screen, 1.0 = resting)
    double showProgress_ = 1.0;
    double showVel_ = 0.0;

    // Recycle Bin drag-hover glow & drop-in confirmation animation
    bool trashDragHover_ = false;
    bool organizerDragHover_ = false;
    bool folderHubDragHover_ = false;
    bool dockZoneDragHover_ = false;
    int externalDragInsertIdx_ = -1;
    double trashHoverPhase_ = 0.0;
    double trashDropAnim_ = 0.0;

    // Organizer popup panel, Multi-Stack group drawer, Folder Stack popover & screen-wide drag ghost
    std::unique_ptr<OrganizerPopup> organizerPopup_;
    std::unique_ptr<GroupDrawerPopup> groupDrawerPopup_;
    std::unique_ptr<FolderStackPopup> folderStackPopup_;
    std::unique_ptr<DragGhostWindow> dragGhost_;

    // Magnetic-glide drag-to-reorder & drag-out-to-desktop state
    int pressSlotIndex_ = -1;
    double pressDipX_ = 0.0;
    double grabOffsetDipX_ = 0.0;
    bool draggingSlot_ = false;
    bool dragOutToDesktop_ = false;
    bool inSelfOleDrag_ = false;
    int dragSlotIndex_ = -1;
    double dragCursorDipX_ = 0.0;
    bool dragOrderChanged_ = false;
    bool hoverSuppressedUntilMove_ = false;
    POINT hoverSuppressCursorPt_{};

    std::optional<double> mouseDipX_;
    int hoveredIndex_ = -1;
    size_t loadedIconCount_ = 0;
    std::function<void(bool isDark)> onThemeChanged_;
    std::function<void()> onReloadCallback_;
    std::function<void()> onOpenSettings_;
    std::function<void()> onRestoreTaskbar_;
    std::function<void()> onCleanUninstall_;
    std::function<bool()> isAdjustingSettings_;
    std::function<void()> onOpenSpotlight_;
    std::function<void(bool hideMenuBar)> onFullscreenChanged_;
    std::function<void()> onDisplayEnvironmentChanged_;
    UINT wmTaskbarCreated_ = 0;

    // Cached DirectWrite format & brushes for zero-allocation steady-state drawing.
    Microsoft::WRL::ComPtr<IDWriteTextFormat> tooltipFont_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fallbackFont_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solidBrush_;
    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> shelfStopsLight_;
    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> shelfStopsDark_;
    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> trashStops_;

    bool forceRedraw_ = false;
    int lastRenderedHover_ = -1;

    double displayHz_ = 60.0;
    double dwmComposeHz_ = 60.0;
    int baseDivisor_ = 1;
    int dynamicDivisor_ = 1;
    bool useDwmFlush_ = true;
    double emaRenderMs_ = 0.0;
    int overloadStreak_ = 0;
    int recoverStreak_ = 0;

    static constexpr UINT_PTR kTimerPoll = 2;
    static constexpr UINT_PTR kTimerFgCheck = 3;
    static constexpr UINT_PTR kTimerSwitcher = 4;
    static constexpr UINT_PTR kTimerSpringFolder = 204;
    static constexpr UINT kTrayCallbackMsg = WM_APP + 42;
    static constexpr UINT kTrayIconId = 1001;

    static constexpr UINT kCmdOpen = 2001;
    static constexpr UINT kCmdOpenLocation = 2002;
    static constexpr UINT kCmdEmptyTrash = 2003;
    static constexpr UINT kCmdShowRaise = 2010;
    static constexpr UINT kCmdToggleTheme = 2011;
    static constexpr UINT kCmdReloadConfig = 2012;
    static constexpr UINT kCmdOpenSettings = 2013;
    static constexpr UINT kCmdRestoreTaskbar = 2014;
    static constexpr UINT kCmdCleanUninstall = 2015;
    static constexpr UINT kCmdQuit = 2099;
};

} // namespace dg
