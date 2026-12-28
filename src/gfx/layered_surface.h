#pragma once

#include "gfx/d2d_context.h"

#include <Windows.h>
#include <wrl/client.h>

#include <string>

namespace dg {

class LayeredSurface {
public:
    LayeredSurface() = default;
    ~LayeredSurface();

    LayeredSurface(const LayeredSurface&) = delete;
    LayeredSurface& operator=(const LayeredSurface&) = delete;

    HRESULT Create(
        D2DContext& ctx,
        HINSTANCE hInstance,
        const wchar_t* className,
        const wchar_t* title,
        int x,
        int y,
        int width,
        int height,
        DWORD exStyleExtra = 0,
        WNDPROC wndProc = nullptr,
        void* userData = nullptr);

    void Destroy();
    void ReleaseTransientBuffers();

    HRESULT Resize(int width, int height);
    void SetPosition(int x, int y);
    void SyncPosition(int x, int y);
    void SetBounds(int x, int y, int width, int height);
    void SetDpi(float dpi);

    ID2D1DCRenderTarget* BeginDraw();
    HRESULT EndDrawAndPresent(bool updateWindow = true);
    HRESULT SavePng(const std::wstring& path) const;

    void Show(int nCmdShow = SW_SHOWNOACTIVATE);
    void Hide();

    ID2D1DCRenderTarget* RenderTarget() const { return renderTarget_.Get(); }
    HWND Handle() const { return hwnd_; }
    int X() const { return x_; }
    int Y() const { return y_; }
    int Width() const { return width_; }
    int Height() const { return height_; }
    float Dpi() const { return dpi_; }
    float Scale() const { return dpi_ / 96.0f; }

    static UINT QueryMonitorDpi(HMONITOR mon);
    static UINT QueryPrimaryMonitorDpi();
    static UINT QueryWindowDpi(HWND hwnd);

private:
    HRESULT EnsureRenderTargetAndBacking();
    HRESULT CreateBackingBuffer(int width, int height);
    void ReleaseBackingBuffer();
    static LRESULT CALLBACK DefaultWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    D2DContext* ctx_ = nullptr;
    HWND hwnd_ = nullptr;
    int x_ = 0;
    int y_ = 0;
    int width_ = 0;
    int height_ = 0;
    float dpi_ = 96.0f;
    bool drawing_ = false;

    HDC memDC_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    void* bits_ = nullptr;

    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> renderTarget_;
};

} // namespace dg
