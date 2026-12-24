#include "gfx/d2d_context.h"

namespace dg {

void D2DContext::Reset() {
    wicFactory_.Reset();
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
}

HRESULT D2DContext::Recreate() {
    Reset();
    return Initialize();
}

HRESULT D2DContext::Initialize() {
    Reset();

    D2D1_FACTORY_OPTIONS factoryOptions{};
    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory),
        &factoryOptions,
        reinterpret_cast<void**>(d2dFactory_.GetAddressOf()));
    if (FAILED(hr)) return hr;

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));
    if (FAILED(hr)) {
        Reset();
        return hr;
    }

    hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&wicFactory_));
    if (FAILED(hr)) {
        Reset();
        return hr;
    }

    return S_OK;
}

} // namespace dg
