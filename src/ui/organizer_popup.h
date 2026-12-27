#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/desktop_organizer.h"
#include "ui/drag_ghost.h"

namespace dg {

struct OrganizerPopupCallbacks {
    std::function<void()> onOrganizeAll;
    std::function<void()> onRestoreAll;
    std::function<void(const OrganizedEntry&)> onPinToDock;
    std::function<void(const std::string& id, std::optional<POINT> dropScreenPt)> onRestoreSingle;
    std::function<void(const OrganizedEntry&)> onLaunchEntry;
    std::function<bool(POINT screenPt)> isScreenPointOnDock;
    std::function<void()> onPinnedGroupsChanged;
    std::function<void()> onClosed;
};

class OrganizerPopup {
public:
    explicit OrganizerPopup(D2DContext& ctx);
    ~OrganizerPopup();

    OrganizerPopup(const OrganizerPopup&) = delete;
    OrganizerPopup& operator=(const OrganizerPopup&) = delete;

    void ToggleAt(
        HINSTANCE hInstance,
        HWND dockHwnd,
        POINT anchorCenterScreen,
        bool isDark,
        OrganizerPopupCallbacks callbacks,
        const std::string& initialGroup = "");

    void RefreshEntries(bool repaint = true);
    void UpdateTheme(bool isDark);
    void Hide();
    void Destroy();
    bool IsVisible() const { return visible_; }
    HWND Handle() const { return surface_.Handle(); }

    bool RenderPreview(HINSTANCE hInstance, bool isDark, const std::wstring& pngPath);

private:
    enum class Filter { All, App, Folder, Document };

    enum class HitKind {
        None,
        BtnActionsMenu,
        BtnClose,
        AllTab,
        CustomGroupTab,
        Tile,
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
    void RebuildFilteredList();
    float MaxScrollDip() const;
    ID2D1Bitmap* GetOrLoadIcon(const OrganizedEntry& e);
    void Render(bool updateWindow = true);
    void ShowActionsMenu(POINT screenPt);
    void ShowTileContextMenu(const OrganizedEntry& entry, POINT screenPt);
    void ShowGroupContextMenu(const std::string& groupName, POINT screenPt);

    D2DContext& ctx_;
    LayeredSurface surface_;
    std::unique_ptr<DragGhostWindow> dragGhost_;
    HINSTANCE hInstance_ = nullptr;
    HWND dockHwnd_ = nullptr;
    OrganizerPopupCallbacks callbacks_;

    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    bool previewMode_ = false;
    ULONGLONG lastClosedAt_ = 0;

    Filter activeFilter_ = Filter::All;
    std::string activeCustomGroup_;
    std::vector<std::string> customGroups_;
    std::vector<OrganizedEntry> allEntries_;
    std::vector<OrganizedEntry> filtered_;
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID2D1Bitmap>> iconCache_;

    std::vector<HitRect> hits_;
    HitKind hoverKind_ = HitKind::None;
    int hoverIndex_ = -1;
    float scrollY_ = 0.0f;

    int pressTileIdx_ = -1;
    int dragCurIdx_ = -1;
    OrganizedEntry draggedEntry_{};
    int dropGroupIdx_ = -1;
    POINT pressScreenPt_{};
    bool draggingTile_ = false;
    int pressGroupIdx_ = -1;
    int dragGroupTargetIdx_ = -1;
    int dragGroupInsertSlot_ = -1;
    float dragGroupCursorX_ = 0.0f;
    bool draggingGroup_ = false;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBtn_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontPill_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontLabel_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTile_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontGlyph_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontHint_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontClose_;

    static constexpr float kPad = 16.0f;
    static constexpr float kWinW = 820.0f;
    static constexpr float kWinH = 560.0f;
    static constexpr float kWinRadius = 22.0f;
    static constexpr int kCols = 6;
    static constexpr float kColW = 126.0f;
    static constexpr float kRowH = 112.0f;
    static constexpr float kViewportH = 446.0f;
    static constexpr UINT_PTR kTimerOutside = 1;
};

} // namespace dg
