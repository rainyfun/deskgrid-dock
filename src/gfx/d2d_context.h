#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <string>

namespace dg {

class D2DContext {
public:
    D2DContext() = default;
    ~D2DContext() = default;

    D2DContext(const D2DContext&) = delete;
    D2DContext& operator=(const D2DContext&) = delete;

    HRESULT Initialize();
    HRESULT Recreate();
    void Reset();

    bool IsInitialized() const { return d2dFactory_ && dwriteFactory_ && wicFactory_; }

    ID2D1Factory* D2DFactory() const { return d2dFactory_.Get(); }
    IDWriteFactory* DWriteFactory() const { return dwriteFactory_.Get(); }
    IWICImagingFactory* WICFactory() const { return wicFactory_.Get(); }

    const std::string& RendererNameUtf8() const { return rendererName_; }

private:
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory_;
    std::string rendererName_ = "Direct2D Software + UpdateLayeredWindow";
};

} // namespace dg
