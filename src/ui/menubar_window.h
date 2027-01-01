#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/calendar_weather.h"
#include "sys/notification_center.h"
#include "sys/system_status.h"
#include <unordered_map>

namespace dg {

enum class MenuBarPopup {
    None,
    Tray,
    Network,
    Battery,
    Volume,
    ControlCenter,
    Notifications,
    Clock,
    Weather,
    Power,
};

struct MenuBarOptions {
    bool showWeather = true;
    bool showNetwork = true;
    bool showVolume = true;
    bool showBattery = true;
    bool showIme = true;
    bool showSeconds = false;
    bool hideOnFullscreen = true;
};

struct MenuBarCallbacks {
    std::function<void(bool isDark)> onThemeChanged;
    std::function<void(bool hideTaskbar)> onHideTaskbarChanged;
    std::function<void(bool dnd)> onDndChanged;
    std::function<void()> onReloadConfig;
    std::function<void()> onOpenSettings;
    std::function<void()> onWeatherUpdated;
    std::function<void(POINT anchorPt)> onSelfTrayContextMenu;
    std::function<void(SystemPowerAction action)> onSystemPowerAction;
    std::function<void()> onQuit;
    std::function<double()> getDisplayHz;
    std::function<double()> getTargetHz;
    std::function<int()> getDivisor;
    std::function<bool()> getTaskbarHidden;
};

class MenuBarWindow {
public:
    explicit MenuBarWindow(D2DContext& ctx);
    ~MenuBarWindow();

    MenuBarWindow(const MenuBarWindow&) = delete;
    MenuBarWindow& operator=(const MenuBarWindow&) = delete;

    bool Initialize(
        HINSTANCE hInstance,
        bool isDark,
        bool registerAppBar = true,
        bool showWindow = true,
        MenuBarCallbacks callbacks = {});

    void Destroy();
    void RevealPrepared();

    void SetDarkTheme(bool isDark, bool redraw = true);
    void SetOptions(const MenuBarOptions& opts, bool redraw = true);
    void SetCallbacks(MenuBarCallbacks callbacks) { callbacks_ = std::move(callbacks); }
    void SetVisibleForFullscreen(bool hiddenByFs);
    void RefreshStateAndDraw(bool force = false);
    void OnDisplayOrDpiChanged(bool reRegisterAppBar = true);
    void OpenWeatherLocationPicker();

    bool RenderPreview(MenuBarPopup popup, bool forceDark, const std::wstring& pngPath);
    bool RenderWifiDialogPreview(const std::wstring& ssid, bool forceDark, const std::wstring& pngPath, const std::wstring& errorText = L"");

    static void CleanupOrphanedAppBar();
    static std::wstring AppBarBackupFilePath();

    HWND Handle() const { return surface_.Handle(); }
    int BarHeightPx() const;
    bool IsPopupOpen() const { return popup_ != MenuBarPopup::None; }
    MenuBarPopup ActivePopup() const { return popup_; }
    size_t LastTrayCount() const { return trayItems_.size(); }

private:
    struct BarHitItem {
        std::string id;
        D2D1_RECT_F rect{};
    };

    struct PopupHitItem {
        std::string id;
        D2D1_RECT_F rect{};
        int trayIndex = -1;
        int wifiIndex = -1;
        uint64_t notifId = 0;
    };

    struct TrayVisual {
        TrayIconEntry entry;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void RegisterTopAppBar();
    void UnregisterTopAppBar();
    void UpdateWindowBounds();
    void EnsureResources();
    void ReleaseResources();
    void UploadTrayBitmaps();

    void SampleExternalForeground();
    void RefreshSystemSnapshot(bool forceTray = false);
    void StepCalendarMonth(int delta);
    void BuildBarHitLayout(float winW);
    D2D1_RECT_F ComputePopupRect(float winW) const;

    void OpenPopup(MenuBarPopup popup);
    void ClosePopup();
    void StartOutsideClickWatch();
    void StopOutsideClickWatch();
    void OnOutsideClickTick();
    void OnPollTick();

    void OnMouseMove(int px, int py);
    void OnMouseLeave();
    void OnLeftButtonDown(int px, int py);
    void OnLeftButtonUp(int px, int py);
    void OnRightButtonUp(int px, int py);
    void HandlePopupClick(const PopupHitItem& hit, bool rightClick);
    void UpdateVolumeFromSliderX(float dipX);

    bool RenderFrame(bool updateWindow = true);
    void DrawGlassPanel(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, float radius);
    void DrawBentoCard(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, float radius, bool active = false);
    void DrawCircleBadge(ID2D1DCRenderTarget* rt, float cx, float cy, float r, D2D1_COLOR_F color);
    void DrawWifiGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color, bool connected, int bars = 3);
    void DrawLockGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color);
    void DrawToggleSwitch(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect, bool on);
    void DrawDeskGridLogoGlyph(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rect);
    void DrawEyeGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color, bool slashed);
    bool PromptWifiPassword(const WifiNetworkEntry& net);
    bool PromptWeatherLocation();
    void DrawEthernetGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawBatteryGlyph(ID2D1DCRenderTarget* rt, float x, float y, float w, float h, int pct, bool charging, D2D1_COLOR_F fg);
    void DrawVolumeGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, int vol, bool muted, D2D1_COLOR_F color);
    void DrawControlCenterGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color);
    void DrawBellGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawDesktopGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color, bool restored);
    void DrawMoonGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float r, D2D1_COLOR_F color);
    void DrawPowerGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawRestartGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawLogOffGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, D2D1_COLOR_F color);
    void DrawSunGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float r, D2D1_COLOR_F color);
    void DrawWeatherGlyph(ID2D1DCRenderTarget* rt, float cx, float cy, float size, int wmoCode, bool isDay);
    void DrawTrayChevron(ID2D1DCRenderTarget* rt, float cx, float cy, D2D1_COLOR_F color);
    void DrawCapsuleSlider(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& trackRect, int percent, bool muted);
    void DrawPopup(ID2D1DCRenderTarget* rt, float winW);

    D2DContext& ctx_;
    LayeredSurface surface_;
    HINSTANCE hInstance_ = nullptr;
    MenuBarOptions options_;
    MenuBarCallbacks callbacks_;

    bool isDark_ = false;
    bool registerAppBar_ = true;
    int calViewYear_ = 0;
    int calViewMonth_ = 0;
    bool appBarRegistered_ = false;
    bool hiddenByFullscreen_ = false;
    bool trackingLeave_ = false;
    bool draggingVolume_ = false;
    bool wasOutsideDown_ = false;
    bool modalOpen_ = false;
    bool wifiOpBusy_ = false;
    ULONGLONG popupOpenedAt_ = 0;
    RECT pendingTrayScreenRect_{};
    int pendingMenuMinY_ = 0;
    int pendingMenuTries_ = 0;
    int pendingMenuSettleTicks_ = 0;
    std::unordered_set<HWND> pendingPreExistingHwnds_;

    MenuBarPopup popup_ = MenuBarPopup::None;
    std::string hoveredBarId_;
    std::string hoveredPopupId_;

    HWND lastExternalFgHwnd_ = nullptr;
    std::wstring activeAppName_ = L"桌面";
    std::wstring clockText_;
    VolumeState volume_{};
    BatteryState battery_{};
    NetworkState network_{};
    ImeState ime_{};
    std::vector<TrayVisual> trayItems_;
    std::vector<WifiNetworkEntry> wifiNetworks_;
    std::wstring wifiStatusText_;
    WeatherSnapshot weather_{};
    int notifUnreadCount_ = 0;
    bool notifDnd_ = false;
    float notifScrollY_ = 0.0f;
    float notifMaxScrollY_ = 0.0f;
    std::vector<AppNotification> recentNotifs_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1Bitmap>> notifIconCache_;
    ID2D1RenderTarget* notifIconCacheRt_ = nullptr;
    std::string lastSig_;

    std::vector<BarHitItem> barHits_;
    std::vector<PopupHitItem> popupHits_;
    D2D1_RECT_F lastPopupRect_{};
    D2D1_RECT_F lastSliderRect_{};

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBar_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBarBold_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBody_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBigPct_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontClockHero_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalMonth_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalDateSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalWeekday_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalDayNum_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalTag_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontWeatherCity_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontWeatherTemp_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontWeatherCond_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontWeatherMetricVal_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSmallCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontMicroCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontIme_;

    static constexpr float kBarHeightDip = 30.0f;
    static constexpr float kExpandedHeightDip = 468.0f;
    static constexpr UINT_PTR kTimerPoll = 10;
    static constexpr UINT_PTR kTimerOutside = 11;
    static constexpr UINT_PTR kTimerWifiScan = 12;
    static constexpr UINT_PTR kTimerClockSec = 13;
    static constexpr UINT_PTR kTimerFgWatch = 14;
    static constexpr UINT_PTR kTimerMenuPos = 15;
    UINT wmTaskbarCreated_ = 0;
};

} // namespace dg
