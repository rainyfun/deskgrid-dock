#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/config_store.h"
#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"

namespace dg {

struct SpotlightCallbacks {
    std::function<void()> onOpenSettings;
    std::function<void()> onToggleTheme;
    std::function<void()> onResetWidgets;
    std::function<void()> onOpenOrganizer;
    std::function<void()> onEmptyTrash;
    std::function<std::vector<DockItem>()> getDockItems;
};

class SpotlightWindow {
public:
    explicit SpotlightWindow(D2DContext& ctx);
    ~SpotlightWindow();

    SpotlightWindow(const SpotlightWindow&) = delete;
    SpotlightWindow& operator=(const SpotlightWindow&) = delete;

    void ShowOrToggle(
        HINSTANCE hInstance,
        bool isDark,
        const std::string& hotkeyLabel,
        SpotlightCallbacks callbacks);

    void Hide();
    void Destroy();
    void UpdateTheme(bool isDark);
    bool IsVisible() const { return visible_; }

    bool RenderPreview(
        HINSTANCE hInstance,
        bool isDark,
        bool previewFolderSplit,
        const std::wstring& pngPath,
        bool previewEmptyBar = false);

    HWND Handle() const { return surface_.Handle(); }

private:
    enum class ItemKind {
        App,
        Folder,
        OrganizerGroup,
        Document,
        Action,
    };

    enum class ActionId {
        None,
        OpenSettings,
        ToggleTheme,
        ResetWidgets,
        OpenOrganizer,
        LockScreen,
        EmptyTrash,
        SleepSystem,
        RestartSystem,
        ShutdownSystem,
        OpenTaskManager,
        OpenControlPanel,
        OpenWinSettings,
        ToggleMute,
        OpenUrl,
        WebSearch,
    };

    struct CatalogItem {
        ItemKind kind = ItemKind::App;
        ActionId action = ActionId::None;
        std::wstring title;
        std::wstring subtitle;
        std::wstring path;
        std::wstring groupName;
        std::wstring searchKeysLower;
        std::string sectionLabel;
    };

    struct FolderChild {
        std::wstring name;
        std::wstring sub;
        std::wstring path;
        bool isDir = false;
    };

    struct HitRect {
        std::string id;
        D2D1_RECT_F rect{};
        int index = -1;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void EnsureResources();
    void ReleaseResources();
    void ClearIconCache();
    void RebuildCatalog();
    void RefreshFiltered();
    void UpdateFolderChildrenForActive();
    void ResizeForCurrentMode(bool centerOnShow);
    void SyncImePos(HWND hwnd);
    void Render(bool updateWindow = true);

    void ExecuteActive(bool openLocation = false);
    void ExecuteChild(int childIdx);
    void CopyCalcResultToClipboard();
    void PreloadVisibleIcons();
    ID2D1Bitmap* GetOrLoadBitmap(const std::wstring& path);
    void DrawVectorItemIcon(
        ID2D1DCRenderTarget* rt,
        const D2D1_RECT_F& rc,
        const CatalogItem& item);
    void DrawFolderChildIcon(
        ID2D1DCRenderTarget* rt,
        const D2D1_RECT_F& rc,
        const FolderChild& ch);
    float MeasureQueryWidthDip() const;

    D2DContext& ctx_;
    LayeredSurface surface_;
    HINSTANCE hInstance_ = nullptr;
    SpotlightCallbacks callbacks_;
    std::string hotkeyLabel_ = "Alt+Space";

    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    bool previewMode_ = false;
    bool splitActive_ = false;
    bool focusRightPane_ = false;
    bool caretVisible_ = true;
    bool rendering_ = false;
    bool preloadingIcons_ = false;
    bool suppressDeactivate_ = false;
    bool syncingIme_ = false;

    std::wstring query_;
    std::wstring calcExpr_;
    std::wstring calcValue_;
    bool hasCalc_ = false;

    std::vector<CatalogItem> catalog_;
    std::vector<CatalogItem> dynamicItems_;
    std::vector<int> filteredIndices_; // >= 0 indexes catalog_; < 0 indexes dynamicItems_ as (-idx - 1)
    const CatalogItem& ItemAtFiltered(int fi) const {
        const int enc = filteredIndices_[static_cast<size_t>(fi)];
        return (enc >= 0) ? catalog_[static_cast<size_t>(enc)]
                          : dynamicItems_[static_cast<size_t>(-enc - 1)];
    }
    int activeIdx_ = 0;
    float scrollLeft_ = 0.0f;

    std::wstring activeFolderPath_;
    std::wstring activeFolderTitle_;
    std::vector<FolderChild> folderChildren_;
    int childActiveIdx_ = 0;
    float scrollRight_ = 0.0f;

    std::vector<HitRect> hits_;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> iconCache_;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSearch_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSection_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBadgeCenter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalcExpr_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontCalcVal_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontFooter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontKbd_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontEmptyTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontPaneTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontChildName_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontChildSub_;

    // Locked tokens from user's spotlight-studio/tokens.json (acrylic-clean + fixed-width internal split)
    static constexpr float kPad = 24.0f;
    static constexpr float kPanelWidthDip = 720.0f;
    static constexpr float kSplitLeftDip = 396.0f;
    static constexpr float kRadiusDip = 24.0f;
    static constexpr float kSearchHeightDip = 62.0f;
    static constexpr float kCalcHeightDip = 66.0f;
    static constexpr float kRowHeightDip = 48.0f;
    static constexpr float kFooterHeightDip = 36.0f;
    static constexpr float kBodyMaxHeightDip = 384.0f;
    static constexpr UINT_PTR kTimerCaret = 1;
};

} // namespace dg
