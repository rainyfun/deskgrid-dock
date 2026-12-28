#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/calendar_weather.h"
#include "sys/media_controller.h"

namespace dg {

enum class WidgetKind {
    Clock = 0,
    Weather = 1,
    Monitor = 2,
    Todo = 3,
    Note = 4,
    Media = 5,
};

enum class WidgetSize {
    S = 0, // 168 x 168 DIP
    M = 1, // 350 x 168 DIP
    L = 2, // 350 x 350 DIP
};

struct WidgetTodoItem {
    std::wstring text;
    bool done = false;
};

struct DesktopWidgetsCallbacks {
    std::function<void()> onOpenWeatherLocation;
    std::function<void(bool enabled)> onEnabledChanged;
    std::function<void()> onCardVisibilityChanged;
};

class DesktopWidgetsManager {
public:
    explicit DesktopWidgetsManager(D2DContext& ctx);
    ~DesktopWidgetsManager();

    DesktopWidgetsManager(const DesktopWidgetsManager&) = delete;
    DesktopWidgetsManager& operator=(const DesktopWidgetsManager&) = delete;

    bool Initialize(
        HINSTANCE hInstance,
        bool isDark,
        bool enabled,
        DesktopWidgetsCallbacks callbacks = {});

    void Destroy();
    void SetEnabled(bool enabled);
    bool IsEnabled() const { return enabled_; }
    void SetDarkTheme(bool isDark, bool redraw = true);
    void RefreshWeather();
    void ResetDefaultPositions();
    void OnDisplayOrDpiChanged();
    bool IsCardEnabled(WidgetKind kind) const;
    void SetCardEnabled(WidgetKind kind, bool enabled);

    struct RestoreRelocateCardInput {
        bool enabled = true;
        WidgetSize size = WidgetSize::S;
        int x = 0;
        int y = 0;
    };
    struct RestoreRelocateResult {
        std::vector<POINT> newPositions;
        std::vector<bool> moved;
        bool needMoveObstructingIcons = false;
    };

    void BeginOrganizerRestore();
    void EndOrganizerRestore(bool restoredAny);
    static RestoreRelocateResult PlanRelocationAfterRestore(
        const std::vector<RestoreRelocateCardInput>& cards,
        const std::vector<RECT>& desktopIconRects,
        const RECT& workArea,
        float scale);

    static std::wstring StateFilePath();
    static D2D1_SIZE_F SizeDipFor(WidgetSize sz);

    bool RenderPreviewShowcase(HINSTANCE hInstance, bool isDark, const std::wstring& pngPath);

private:
    struct HitRect {
        std::string id;
        D2D1_RECT_F rect{};
        int index = 0;
        bool truncated = false;
    };

    struct WidgetCard {
        WidgetKind kind = WidgetKind::Clock;
        const char* key = "";
        bool enabled = true;
        WidgetSize size = WidgetSize::S;
        int x = 0; // screen px
        int y = 0; // screen px

        DesktopWidgetsManager* owner = nullptr;
        LayeredSurface surface;
        bool created = false;
        bool hovering = false;
        bool dragging = false;
        int scrubMode = 0; // 0=none, 1=media-seek, 2=media-vol
        D2D1_RECT_F scrubRect{};
        POINT dragStartCursor{};
        POINT dragStartWin{};
        std::vector<HitRect> hits;

        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    };

    struct MonitorSnapshot {
        int cpuPct = 0;
        int memPct = 0;
        double memFreeGb = 0.0;
        int batPct = 100;
        bool batCharging = false;
        bool hasBattery = false;
        int diskPct = 0;
        double downKbps = 0.0;
        double upKbps = 0.0;
    };

    static LRESULT CALLBACK CardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleCardMessage(WidgetCard& card, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void LoadState();
    void SaveState() const;
    void ApplyDefaultLayout();
    void CreateOrUpdateCardWindow(WidgetCard& card, bool showImmediately = true);
    void DestroyCardWindow(WidgetCard& card);
    void ClampCardToWorkArea(WidgetCard& card);
    void ResolveOverlap(WidgetCard& moved);
    void EnforceDesktopIconExclusion(bool forceAll = false);
    void RelocateCardsAfterDesktopRestore();
    void SampleMonitorMetrics();
    void RefreshWeatherState(bool triggerFetch);
    void ShowCardContextMenu(WidgetCard& card, POINT screenPt);
    void ShowTodoTooltip(const WidgetCard& card, const std::wstring& fullText, const D2D1_RECT_F& rowRectDip);
    void HideTodoTooltip();
    void EnsureTickTimer();
    void StartDesktopWatcher();
    void StopDesktopWatcher();
    void DesktopWatchLoop();
    void EnsureFonts();
    void ReleaseFonts();

    void RenderCard(WidgetCard& card, bool updateWindow = true);
    void DrawCardChrome(
        ID2D1DCRenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        const D2D1_RECT_F& cardRc,
        bool isDark);
    void DrawSizePill(
        ID2D1DCRenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        WidgetCard& card,
        float w);
    void DrawAnalogDial(
        ID2D1DCRenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        D2D1_POINT_2F center,
        float radius,
        int hour, int minute, int second,
        bool isDark);
    void DrawWeatherIcon(
        ID2D1DCRenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        const D2D1_RECT_F& rc,
        int wmoCode,
        bool isDark);
    void DrawRing(
        ID2D1DCRenderTarget* rt,
        ID2D1SolidColorBrush* brush,
        D2D1_POINT_2F center,
        float radius,
        int pct,
        D2D1_COLOR_F color,
        const wchar_t* label,
        bool isDark);

    void DrawClockContent(ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, bool previewClock);
    void DrawWeatherContent(ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, const WeatherSnapshot& wx);
    void DrawMonitorContent(ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, const MonitorSnapshot& mon);
    void DrawTodoContent(ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h);
    void DrawNoteContent(ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h);
    void DrawMediaContent(ID2D1DCRenderTarget* rt, ID2D1SolidColorBrush* br, WidgetCard& card, float w, float h, const MediaSnapshot& media);
    void EnsureMediaArtworkBitmap(WidgetCard& card, const MediaSnapshot& media);

    D2DContext& ctx_;
    HINSTANCE hInstance_ = nullptr;
    DesktopWidgetsCallbacks callbacks_;
    bool initialized_ = false;
    bool enabled_ = true;
    bool isDark_ = false;
    bool hasSavedPositions_ = false;
    bool handlingDisplayChange_ = false;
    int calYearOffset_ = 0;
    int calMonthOffset_ = 0;

    WidgetCard cards_[6];
    std::vector<WidgetTodoItem> todos_;

    // Sticky Note state (persisted in widgets-state.json, default locked tokens: amber + header-tint)
    std::wstring noteText_;
    std::string noteTheme_ = "amber";
    std::wstring noteUpdatedStr_ = L"刚刚更新";

    // SMTC Media artwork cache & live audio rhythm state
    MediaSnapshot mediaSnap_{};
    ULONGLONG seekHoldUntil_ = 0;
    ULONGLONG playHoldUntil_ = 0;
    bool heldIsPlaying_ = false;
    std::string mediaHoverId_;
    std::string mediaPressId_;
    ULONGLONG mediaFlashUntil_ = 0;
    ULONGLONG volHudUntil_ = 0;
    ULONGLONG volHoldUntil_ = 0;
    float mediaVisPhase_ = 0.0f;
    float mediaVisEnergy_ = 0.0f;
    float mediaVisBars_[20]{};
    uint64_t cachedArtworkHash_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> cachedArtworkBmp_;
    ID2D1DCRenderTarget* cachedArtworkRt_ = nullptr;

    // 0.8s dwell full-text preview tooltip for truncated Todo items
    LayeredSurface todoTipSurface_;
    bool todoTipVisible_ = false;
    int hoverTodoIdx_ = -1;
    bool hoverTodoTruncated_ = false;
    D2D1_RECT_F hoverTodoRect_{};

    HWND tickHostHwnd_ = nullptr;
    HANDLE desktopWatchStop_ = nullptr;
    std::thread desktopWatchThread_;
    std::atomic<bool> desktopWatchRunning_{false};
    std::atomic<bool> desktopWatchPosted_{false};
    std::atomic<int> restoreSuppressDepth_{0};
    std::atomic<ULONGLONG> suppressWatcherUntil_{0};

    WeatherSnapshot weather_{};
    MonitorSnapshot mon_{};
    std::vector<int> cpuHistory_;
    uint64_t prevIdle_ = 0, prevKernel_ = 0, prevUser_ = 0;
    uint64_t prevRxBytes_ = 0, prevTxBytes_ = 0;
    ULONGLONG prevNetAt_ = 0;
    int tickCounter_ = 0;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontKicker_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTimeBig_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTimeMed_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTempBig_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBody_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBodyL_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSmall_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTiny_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTinyCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontDayNum_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontDayTag_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontValCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontValRight_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontPill_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontNoteBody_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontNoteBodyS_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontNoteBodyL_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontMediaTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontMediaTitleL_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontMediaTitleCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontMediaArtistCenter_;

    static constexpr float kUnitDip = 168.0f;
    static constexpr float kGapDip = 14.0f;
    static constexpr float kRadiusDip = 20.0f;
    static constexpr UINT_PTR kTimerTick = 1;
    static constexpr UINT_PTR kTimerTodoTip = 2;
    static constexpr UINT_PTR kTimerMediaAnim = 3;
    static constexpr UINT_PTR kTimerMediaFeedback = 4;
    static constexpr UINT kWmWeatherDone = WM_APP + 211;
    static constexpr UINT kWmDesktopFileAdded = WM_APP + 212;
};

} // namespace dg
