#pragma once

#include <Windows.h>
#include <wrl/client.h>

#include <string>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/icon_loader.h"

namespace dg {

class DragGhostWindow {
public:
    explicit DragGhostWindow(D2DContext& ctx);
    ~DragGhostWindow();

    DragGhostWindow(const DragGhostWindow&) = delete;
    DragGhostWindow& operator=(const DragGhostWindow&) = delete;

    void Show(
        HINSTANCE hInstance,
        const IconPixels& iconPx,
        const std::wstring& badgeText,
        POINT screenPt,
        bool isDark);

    void MoveTo(POINT screenPt, const std::wstring& badgeText = L"");
    void Hide();
    void Destroy();
    bool IsVisible() const { return visible_; }

private:
    void EnsureResources();
    void ReleaseResources();
    void Render();
    POINT WindowPosForCursor(POINT screenPt) const;

    D2DContext& ctx_;
    LayeredSurface surface_;
    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    std::wstring badgeText_;
    float scale_ = 1.0f;

    Microsoft::WRL::ComPtr<ID2D1Bitmap> iconBmp_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBadge_;

    static constexpr float kWinW = 164.0f;
    static constexpr float kWinH = 116.0f;
};

} // namespace dg
