#pragma once

#include <Windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <climits>
#include <functional>
#include <string>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/notification_center.h"

namespace dg {

class NotificationBannerWindow {
public:
    using ActivateCallback = std::function<void(const AppNotification&)>;

    NotificationBannerWindow() = default;
    ~NotificationBannerWindow();

    HRESULT Create(D2DContext& ctx, HINSTANCE hInstance, bool isDark);
    void Destroy();

    void SetDarkTheme(bool isDark);
    void SetOnActivate(ActivateCallback cb) { onActivate_ = std::move(cb); }

    void PushNotification(const AppNotification& notif);
    void DismissById(uint64_t id);
    void ClearAll();
    bool HasActiveBanners() const { return !items_.empty(); }
    bool IsAnimating() const;
    void StepAnimation(double dtSeconds);

    bool RenderPreview(
        D2DContext& ctx,
        HINSTANCE hInstance,
        bool isDark,
        const std::vector<AppNotification>& sampleItems,
        const std::wstring& pngPath);

private:
    struct BannerItem {
        AppNotification data;
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F closeRect{};
        float currentY = 0.0f;
        float targetY = 0.0f;
        bool yInitialized = false;
        float enterProgress = 0.0f;
        float exitProgress = 0.0f;
        bool exiting = false;
        bool hovered = false;
        bool closeHovered = false;
        double elapsedMs = 0.0;
        bool iconAttempted = false;
        bool iconIsPhotoAvatar = false;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> avatarBmp;
        ID2D1RenderTarget* avatarBmpRt = nullptr;
    };

    static constexpr int kMaxVisible = 3;
    static constexpr UINT_PTR kIdleTimerId = 4102;
    static constexpr float kCardWidth = 350.0f;
    static constexpr float kCardHeight = 82.0f;
    static constexpr float kCardGap = 10.0f;
    static constexpr float kCardRadius = 18.0f;
    static constexpr float kOuterPad = 16.0f;
    static constexpr double kAutoDismissMs = 6000.0;

    void EnsureFormats();
    void EnsureCachedBrushes(ID2D1RenderTarget* rt);
    void EnsureBannerIcon(ID2D1RenderTarget* rt, BannerItem& item);
    void ComputeTopRightBounds(int winW, int winH, int& outX, int& outY) const;
    void UpdateTargetsAndGeometry(bool snapY = false);
    void Render(bool updateWindow = true);
    void StartIdleTimer();
    void StopIdleTimer();
    void OnIdleTick();

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    D2DContext* ctx_ = nullptr;
    LayeredSurface surface_;
    bool isDark_ = false;
    bool idleTimerActive_ = false;
    ULONGLONG lastIdleTickMs_ = 0;
    int lastWinX_ = INT_MIN;
    int lastWinY_ = INT_MIN;

    std::vector<BannerItem> items_;
    ActivateCallback onActivate_;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> gradLight_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> gradDark_;
    ID2D1RenderTarget* gradBrushRt_ = nullptr;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontApp_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTime_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBody_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontClose_;
};

} // namespace dg
