#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/desktop_organizer.h"

namespace dg {

struct OrganizerPopupCallbacks {
    std::function<void()> onOrganizeAll;
    std::function<void()> onRestoreAll;
    std::function<void(const OrganizedEntry&)> onPinToDock;
    std::function<void(const std::string& id, std::optional<POINT> dropScreenPt)> onRestoreSingle;
    std::function<void(const OrganizedEntry&)> onLaunchEntry;
    std::function<bool(POINT screenPt)> isScreenPointOnDock;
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
        POINT anchorCenterScreen,
        bool isDark,
        OrganizerPopupCallbacks callbacks);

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
        BtnOrganize,
        BtnRestoreAll,
        FilterTab,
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
    ID2D1Bitmap* GetOrLoadIcon(const OrganizedEntry& e);
    void Render(bool updateWindow = true);
    void ShowTileContextMenu(const OrganizedEntry& entry, POINT screenPt);

    D2DContext& ctx_;
    LayeredSurface surface_;
    HINSTANCE hInstance_ = nullptr;
    OrganizerPopupCallbacks callbacks_;

    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    bool previewMode_ = false;

    Filter activeFilter_ = Filter::All;
    std::vector<OrganizedEntry> allEntries_;
    std::vector<OrganizedEntry> filtered_;
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID2D1Bitmap>> iconCache_;

    std::vector<HitRect> hits_;
    HitKind hoverKind_ = HitKind::None;
    int hoverIndex_ = -1;
    float scrollY_ = 0.0f;

    int pressTileIdx_ = -1;
    POINT pressScreenPt_{};
    bool draggingTile_ = false;
    POINT dragScreenPt_{};

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBtn_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontPill_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTile_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontGlyph_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontHint_;

    static constexpr float kPad = 14.0f;
    static constexpr float kWinW = 468.0f;
    static constexpr float kWinH = 388.0f;
    static constexpr float kWinRadius = 18.0f;
    static constexpr UINT_PTR kTimerOutside = 1;
};

} // namespace dg
