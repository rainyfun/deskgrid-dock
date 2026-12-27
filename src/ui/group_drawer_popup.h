#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/desktop_organizer.h"
#include "ui/drag_ghost.h"

namespace dg {

struct GroupDrawerCallbacks {
    std::function<void(const OrganizedEntry&)> onLaunchEntry;
    std::function<void(const OrganizedEntry&)> onPinToDock;
    std::function<void(const std::string& id)> onRestoreSingle;
    std::function<void(const std::string& groupName)> onOpenOrganizer;
    std::function<void()> onEntriesChanged;
};

class GroupDrawerPopup {
public:
    explicit GroupDrawerPopup(D2DContext& ctx);
    ~GroupDrawerPopup();

    GroupDrawerPopup(const GroupDrawerPopup&) = delete;
    GroupDrawerPopup& operator=(const GroupDrawerPopup&) = delete;

    void ToggleOrShowGroup(
        HINSTANCE hInstance,
        HWND dockHwnd,
        POINT anchorBottomCenterPx,
        bool isDark,
        const std::string& groupName,
        GroupDrawerCallbacks callbacks);

    void RefreshIfVisible();
    void Hide();
    void Destroy();
    void UpdateTheme(bool isDark);

    bool IsVisible() const { return visible_; }
    const std::string& ActiveGroup() const { return activeGroup_; }
    HWND Handle() const { return surface_.Handle(); }

    bool RenderPreview(
        HINSTANCE hInstance,
        bool isDark,
        const std::wstring& pngPath);

private:
    struct HitRect {
        std::string id;
        D2D1_RECT_F rect{};
        int index = -1;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void EnsureResources();
    void ReleaseResources();
    void LoadGroupEntries();
    void ComputeWindowBounds(float* outBodyH);
    void PositionWindow(POINT anchorPx, float scale);
    ID2D1Bitmap* GetOrLoadIcon(const OrganizedEntry& e);
    void Render(bool updateWindow = true);
    void ShowItemContextMenu(size_t idx, POINT screenPt);

    D2DContext& ctx_;
    LayeredSurface surface_;
    std::unique_ptr<DragGhostWindow> dragGhost_;
    HINSTANCE hInstance_ = nullptr;
    HWND dockHwnd_ = nullptr;
    GroupDrawerCallbacks callbacks_;

    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    bool previewMode_ = false;
    bool menuOpen_ = false;

    std::string activeGroup_;
    std::vector<OrganizedEntry> entries_;
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID2D1Bitmap>> iconCache_;
    std::vector<HitRect> hits_;
    std::string hoverId_;
    int hoverIndex_ = -1;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    POINT lastAnchorPx_{};

    int pressIdx_ = -1;
    int dragCurIdx_ = -1;
    bool dragging_ = false;
    POINT pressScreenPt_{};

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontLabel_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontFooter_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontFooterBtn_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontEmpty_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontGlyph_;

    // User-locked geometry tokens from group-drawer-studio/tokens.json
    static constexpr float kShadowPad = 18.0f;
    static constexpr float kPopW = 400.0f;
    static constexpr float kRadius = 24.0f;
    static constexpr float kBgOpacity = 0.80f;
    static constexpr int kColumns = 4;
    static constexpr float kHeaderH = 46.0f;
    static constexpr float kFooterH = 38.0f;
    static constexpr float kMaxBodyH = 264.0f;
    static constexpr float kCellH = 86.0f;
};

} // namespace dg
