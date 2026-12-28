#pragma once

#include <Windows.h>

#include <string>

#include "gfx/d2d_context.h"

namespace dg {

enum class GlassConfirmIcon {
    PowerOff,
    Restart,
    LogOff,
    Warning,
};

struct GlassConfirmOptions {
    std::wstring title;
    std::wstring message;
    std::wstring confirmLabel = L"确定";
    std::wstring cancelLabel = L"取消";
    GlassConfirmIcon icon = GlassConfirmIcon::Warning;
    bool dangerConfirm = false;
    bool allowEnterToConfirm = false;
};

bool ShowGlassConfirmDialog(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    float dpi,
    const GlassConfirmOptions& opts);

bool RenderGlassConfirmDialogPreview(
    D2DContext& ctx,
    HINSTANCE hInstance,
    bool isDark,
    const GlassConfirmOptions& opts,
    const std::wstring& pngPath);

} // namespace dg
