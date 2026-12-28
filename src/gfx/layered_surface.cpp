#include "gfx/layered_surface.h"

#include <ShellScalingApi.h>
#include <d2d1helper.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace dg {

using Microsoft::WRL::ComPtr;

LayeredSurface::~LayeredSurface() {
    Destroy();
}

UINT LayeredSurface::QueryMonitorDpi(HMONITOR mon) {
    if (mon) {
        UINT dx = 0;
        UINT dy = 0;
        if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
            return dx;
        }
    }
    const UINT sysDpi = GetDpiForSystem();
    return sysDpi > 0 ? sysDpi : 96;
}

UINT LayeredSurface::QueryPrimaryMonitorDpi() {
    return QueryMonitorDpi(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
}

UINT LayeredSurface::QueryWindowDpi(HWND hwnd) {
    if (hwnd && IsWindow(hwnd)) {
        const UINT wDpi = GetDpiForWindow(hwnd);
        if (wDpi > 0) {
            return wDpi;
        }
    }
    return QueryPrimaryMonitorDpi();
}

LRESULT CALLBACK LayeredSurface::DefaultWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

HRESULT LayeredSurface::Create(
    D2DContext& ctx,
    HINSTANCE hInstance,
    const wchar_t* className,
    const wchar_t* title,
    int x,
    int y,
    int width,
    int height,
    DWORD exStyleExtra,
    WNDPROC wndProc,
    void* userData) {
    Destroy();

    if (!ctx.IsInitialized()) {
        return E_UNEXPECTED;
    }

    ctx_ = &ctx;
    x_ = x;
    y_ = y;
    width_ = (std::max)(width, 1);
    height_ = (std::max)(height, 1);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wndProc ? wndProc : &LayeredSurface::DefaultWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = className;

    if (!RegisterClassExW(&wc)) {
        const DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            return HRESULT_FROM_WIN32(err);
        }
    }

    const DWORD exStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | exStyleExtra;
    const DWORD style = WS_POPUP;

    hwnd_ = CreateWindowExW(
        exStyle,
        className,
        title,
        style,
        x_,
        y_,
        width_,
        height_,
        nullptr,
        nullptr,
        hInstance,
        userData);
    if (!hwnd_) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    const UINT dpi = GetDpiForWindow(hwnd_);
    dpi_ = (dpi > 0) ? static_cast<float>(dpi) : 96.0f;

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi_,
        dpi_,
        D2D1_RENDER_TARGET_USAGE_NONE,
        D2D1_FEATURE_LEVEL_DEFAULT);

    HRESULT hr = ctx_->D2DFactory()->CreateDCRenderTarget(&props, &renderTarget_);
    if (FAILED(hr)) {
        Destroy();
        return hr;
    }

    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    hr = CreateBackingBuffer(width_, height_);
    if (FAILED(hr)) {
        Destroy();
        return hr;
    }

    return S_OK;
}

HRESULT LayeredSurface::CreateBackingBuffer(int width, int height) {
    ReleaseBackingBuffer();

    HDC screenDC = GetDC(nullptr);
    memDC_ = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);
    if (!memDC_) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dib_ = CreateDIBSection(memDC_, &bmi, DIB_RGB_COLORS, &bits_, nullptr, 0);
    if (!dib_ || !bits_) {
        const DWORD err = GetLastError();
        ReleaseBackingBuffer();
        return err ? HRESULT_FROM_WIN32(err) : E_OUTOFMEMORY;
    }

    oldBmp_ = SelectObject(memDC_, dib_);
    std::memset(bits_, 0, static_cast<size_t>(width) * static_cast<size_t>(height) * 4);

    if (renderTarget_) {
        RECT rc{0, 0, width, height};
        return renderTarget_->BindDC(memDC_, &rc);
    }
    return S_OK;
}

void LayeredSurface::ReleaseBackingBuffer() {
    if (memDC_) {
        if (oldBmp_) {
            SelectObject(memDC_, oldBmp_);
            oldBmp_ = nullptr;
        }
        if (dib_) {
            DeleteObject(dib_);
            dib_ = nullptr;
        }
        DeleteDC(memDC_);
        memDC_ = nullptr;
    }
    bits_ = nullptr;
}

HRESULT LayeredSurface::EnsureRenderTargetAndBacking() {
    if (!ctx_ || !ctx_->IsInitialized() || !hwnd_) {
        return E_UNEXPECTED;
    }
    if (!renderTarget_) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            dpi_,
            dpi_,
            D2D1_RENDER_TARGET_USAGE_NONE,
            D2D1_FEATURE_LEVEL_DEFAULT);
        HRESULT hr = ctx_->D2DFactory()->CreateDCRenderTarget(&props, &renderTarget_);
        if (FAILED(hr)) {
            return hr;
        }
        renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }
    if (!dib_ || !memDC_) {
        return CreateBackingBuffer(width_, height_);
    }
    return S_OK;
}

void LayeredSurface::ReleaseTransientBuffers() {
    if (drawing_) return;
    ReleaseBackingBuffer();
    renderTarget_.Reset();
}

HRESULT LayeredSurface::Resize(int width, int height) {
    const int newW = (std::max)(width, 1);
    const int newH = (std::max)(height, 1);
    const bool sizeChanged = (newW != width_ || newH != height_);
    if (!sizeChanged && dib_ && renderTarget_) {
        return S_OK;
    }
    width_ = newW;
    height_ = newH;
    if (sizeChanged) {
        ReleaseBackingBuffer();
    }
    return EnsureRenderTargetAndBacking();
}

void LayeredSurface::SetPosition(int x, int y) {
    x_ = x;
    y_ = y;
    if (hwnd_) {
        SetWindowPos(hwnd_, nullptr, x_, y_, width_, height_,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
}

void LayeredSurface::SyncPosition(int x, int y) {
    x_ = x;
    y_ = y;
}

void LayeredSurface::SetBounds(int x, int y, int width, int height) {
    x_ = x;
    y_ = y;
    Resize(width, height);
    if (hwnd_) {
        SetWindowPos(hwnd_, nullptr, x_, y_, width_, height_,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
}

void LayeredSurface::SetDpi(float dpi) {
    dpi_ = (dpi > 0.0f) ? dpi : 96.0f;
    if (renderTarget_) {
        renderTarget_->SetDpi(dpi_, dpi_);
    }
}

ID2D1DCRenderTarget* LayeredSurface::BeginDraw() {
    if (drawing_) return nullptr;
    if (!renderTarget_ || !memDC_ || !dib_) {
        if (FAILED(EnsureRenderTargetAndBacking())) return nullptr;
    }
    renderTarget_->SetDpi(dpi_, dpi_);
    renderTarget_->BeginDraw();
    drawing_ = true;
    return renderTarget_.Get();
}

HRESULT LayeredSurface::EndDrawAndPresent(bool updateWindow) {
    if (!renderTarget_ || !drawing_) return E_UNEXPECTED;
    HRESULT hr = renderTarget_->EndDraw();
    drawing_ = false;
    if (FAILED(hr)) return hr;

    if (updateWindow && hwnd_ && memDC_) {
        POINT ptDst{x_, y_};
        POINT ptSrc{0, 0};
        SIZE sz{width_, height_};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        if (!UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &sz, memDC_, &ptSrc, 0, &bf, ULW_ALPHA)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }
    return S_OK;
}

HRESULT LayeredSurface::SavePng(const std::wstring& path) const {
    if (!ctx_ || !ctx_->WICFactory() || !bits_ || width_ <= 0 || height_ <= 0) {
        return E_UNEXPECTED;
    }

    IWICImagingFactory* wic = ctx_->WICFactory();

    ComPtr<IWICStream> stream;
    HRESULT hr = wic->CreateStream(&stream);
    if (FAILED(hr)) return hr;

    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return hr;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return hr;

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) return hr;

    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) return hr;

    hr = frame->SetSize(static_cast<UINT>(width_), static_cast<UINT>(height_));
    if (FAILED(hr)) return hr;

    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&format);
    if (FAILED(hr)) return hr;

    // Un-premultiply so standard PNG viewers show accurate RGB + alpha.
    const UINT stride = static_cast<UINT>(width_) * 4;
    const size_t totalBytes = static_cast<size_t>(stride) * static_cast<size_t>(height_);
    std::vector<uint8_t> straight(totalBytes);
    const auto* src = static_cast<const uint8_t*>(bits_);
    for (size_t i = 0; i < totalBytes; i += 4) {
        const uint8_t b = src[i];
        const uint8_t g = src[i + 1];
        const uint8_t r = src[i + 2];
        const uint8_t a = src[i + 3];
        if (a == 0 || a == 255) {
            straight[i] = b;
            straight[i + 1] = g;
            straight[i + 2] = r;
            straight[i + 3] = a;
        } else {
            straight[i] = static_cast<uint8_t>((std::min)(255, (static_cast<int>(b) * 255 + a / 2) / a));
            straight[i + 1] = static_cast<uint8_t>((std::min)(255, (static_cast<int>(g) * 255 + a / 2) / a));
            straight[i + 2] = static_cast<uint8_t>((std::min)(255, (static_cast<int>(r) * 255 + a / 2) / a));
            straight[i + 3] = a;
        }
    }

    hr = frame->WritePixels(static_cast<UINT>(height_), stride, static_cast<UINT>(totalBytes), straight.data());
    if (FAILED(hr)) return hr;

    hr = frame->Commit();
    if (FAILED(hr)) return hr;

    return encoder->Commit();
}

void LayeredSurface::Show(int nCmdShow) {
    if (hwnd_) {
        ShowWindow(hwnd_, nCmdShow);
    }
}

void LayeredSurface::Hide() {
    if (hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void LayeredSurface::Destroy() {
    if (renderTarget_ && drawing_) {
        renderTarget_->EndDraw();
        drawing_ = false;
    }
    renderTarget_.Reset();
    ReleaseBackingBuffer();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    ctx_ = nullptr;
    width_ = 0;
    height_ = 0;
}

} // namespace dg
