#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <functional>
#include <string>
#include <vector>

#include "app/config_store.h"
#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"

namespace dg {

enum class SettingsTab {
    Appearance,
    Dock,
    Bars,
    Widgets,
    System,
    Shortcuts,
    SearchIndex,
    About,
};

struct SettingsCallbacks {
    std::function<void(const AppSettings&)> onSettingsApplied;
    std::function<void()> onReloadConfig;
    std::function<void()> onOpenConfigDir;
    std::function<void()> onExportConfig;
    std::function<void()> onImportConfig;
    std::function<void()> onBrowseOrganizeDir;
    std::function<void()> onResetOrganizeDir;
    std::function<bool(int kindIdx)> getWidgetCardEnabled;
    std::function<void(int kindIdx, bool enabled)> onWidgetCardToggled;
    std::function<void()> onResetWidgetsLayout;
    std::function<size_t()> getIndexedCount;
    std::function<bool()> isIndexScanning;
    std::function<bool()> isIndexWatching;
    std::function<void()> onRebuildIndex;
    std::function<void()> onAddIndexExcludeDir;
    std::function<void(int idx)> onRemoveIndexExcludeDir;
    std::function<double()> getDisplayHz;
    std::function<double()> getEffectiveIconSize;
    std::function<double()> getPrivateMemMB;
    std::function<void()> onCheckUpdate;
    std::function<void()> onOpenUpdateDownload;
    std::function<void()> onOpenWebsite;
};

class SettingsWindow {
public:
    explicit SettingsWindow(D2DContext& ctx);
    ~SettingsWindow();

    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;

    void ShowOrFocus(
        HINSTANCE hInstance,
        const AppSettings& settings,
        bool isDark,
        SettingsCallbacks callbacks);

    void UpdateTheme(bool isDark);
    void UpdateSettingsSnapshot(const AppSettings& settings);
    void ShowToast(bool success, const std::wstring& title, const std::wstring& detail = L"");
    void RefreshIfVisible();
    void Hide();
    void Destroy();
    bool IsVisible() const { return visible_; }
    bool IsDraggingSlider() const { return draggingSlider_ != HitKind::None; }

    bool RenderPreview(
        HINSTANCE hInstance,
        const AppSettings& settings,
        SettingsTab tab,
        bool isDark,
        const std::wstring& pngPath);

    HWND Handle() const { return surface_.Handle(); }

private:
    enum class HitKind {
        None,
        Close,
        DragArea,
        Tab,
        ThemeCard,
        ScaleSeg,
        SwitchTopMenuBar,
        SwitchTopBarHideFs,
        SwitchTopBarModule,
        SwitchHideTaskbar,
        SwitchLaunchAtLogin,
        SliderIconSize,
        SliderMagnify,
        SliderBottomOffset,
        SliderGlassOpacity,
        SwitchAutoHide,
        DockSpanSeg,
        BtnOpenConfigDir,
        BtnReloadConfig,
        BtnExportConfig,
        BtnImportConfig,
        BtnBrowseOrganizeDir,
        BtnResetOrganizeDir,
        HotkeySettings,
        HotkeyDockReveal,
        HotkeySpotlight,
        BtnResetShortcuts,
        CycleNewWindowTrigger,
        SwitchHoverSwitcher,
        SwitchDragReorder,
        SwitchDesktopWidgets,
        SwitchWidgetCard,
        BtnResetWidgetsLayout,
        BtnRebuildIndex,
        DriveChip,
        BtnAddExcludeDir,
        BtnRemoveExcludeDir,
        BtnCheckUpdate,
        BtnDownloadUpdate,
        BtnOpenWebsite,
        ToastCard,
    };

    struct HitRect {
        HitKind kind = HitKind::None;
        D2D1_RECT_F rect{};
        int index = 0;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void EnsureResources();
    void ReleaseResources();
    void Render(bool updateWindow = true);
    void EmitSettingsApplied();
    void ApplySliderAtX(HitKind slider, float dipX);

    void DrawTabIcon(ID2D1DCRenderTarget* rt, SettingsTab tab, const D2D1_RECT_F& rc);
    void DrawInsetCard(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc);
    void DrawSwitch(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, bool on);
    void DrawSlider(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& trackHit, float ratio);
    void DrawTabAppearance(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabDock(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabBars(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabWidgets(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabSystem(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabShortcuts(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabSearchIndex(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);
    void DrawTabAbout(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& body);

    D2DContext& ctx_;
    LayeredSurface surface_;
    HINSTANCE hInstance_ = nullptr;
    AppSettings settings_;
    SettingsCallbacks callbacks_;
    SettingsTab activeTab_ = SettingsTab::Appearance;

    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    bool hasCustomPosition_ = false;
    bool toastVisible_ = false;
    bool toastSuccess_ = true;
    std::wstring toastTitle_;
    std::wstring toastDetail_;
    HitKind recordingHotkey_ = HitKind::None;

    std::vector<HitRect> hits_;
    std::vector<std::wstring> fixedDrives_;
    HitKind hoverKind_ = HitKind::None;
    int hoverIndex_ = -1;
    HitKind draggingSlider_ = HitKind::None;
    D2D1_RECT_F sliderTrackIcon_{};
    D2D1_RECT_F sliderTrackMag_{};
    D2D1_RECT_F sliderTrackOffset_{};
    D2D1_RECT_F sliderTrackOpacity_{};

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBrand_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBrandSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontNav_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontNavBold_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontHeading_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSection_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontRowTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontRowSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontWrapSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCenterBold_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontValueRight_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontMono_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontHeroTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontClose_;

    static constexpr float kPad = 16.0f;
    static constexpr float kWinW = 720.0f;
    static constexpr float kWinH = 490.0f;
    static constexpr float kWinRadius = 18.0f;
    static constexpr float kCardRadius = 12.0f;
    static constexpr float kSidebarW = 196.0f;
    static constexpr float kGlassOpacity = 0.92f;
    static constexpr UINT_PTR kTimerIndexRefresh = 701;
    static constexpr UINT_PTR kTimerToast = 702;
};

} // namespace dg
