#include "sys/icon_loader.h"

#include <Windows.h>
#include <ShlObj.h>
#include <Shlwapi.h>
#include <ShObjIdl.h>
#include <commoncontrols.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <unordered_map>

namespace dg {

using Microsoft::WRL::ComPtr;

namespace {

bool EndsWithInsensitive(const std::wstring& str, const wchar_t* suffix) {
    const size_t slen = wcslen(suffix);
    if (str.size() < slen) return false;
    return _wcsicmp(str.c_str() + (str.size() - slen), suffix) == 0;
}

bool ExtractHBitmapBgra(HBITMAP hbm, IconPixels& out, bool forceOpaqueIfAllZeroAlpha) {
    if (!hbm) return false;

    BITMAP bm{};
    if (!GetObjectW(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        return false;
    }

    const int w = bm.bmWidth;
    const int h = std::abs(bm.bmHeight);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    HDC hdc = GetDC(nullptr);
    const int lines = GetDIBits(hdc, hbm, 0, static_cast<UINT>(h), buf.data(), &bmi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (lines != h) return false;

    bool anyAlpha = false;
    bool anyColor = false;
    for (size_t i = 0; i < buf.size(); i += 4) {
        if (buf[i + 3] != 0) anyAlpha = true;
        if (buf[i] != 0 || buf[i + 1] != 0 || buf[i + 2] != 0) anyColor = true;
    }

    if (!anyAlpha && !anyColor) {
        return false;
    }

    if (!anyAlpha && forceOpaqueIfAllZeroAlpha) {
        for (size_t i = 3; i < buf.size(); i += 4) {
            buf[i] = 255;
        }
    } else if (anyAlpha) {
        // Check if values appear un-premultiplied (any RGB channel > alpha).
        bool unpremul = false;
        for (size_t i = 0; i < buf.size(); i += 4) {
            const uint8_t a = buf[i + 3];
            if (buf[i] > a || buf[i + 1] > a || buf[i + 2] > a) {
                unpremul = true;
                break;
            }
        }
        if (unpremul) {
            for (size_t i = 0; i < buf.size(); i += 4) {
                const uint32_t a = buf[i + 3];
                buf[i]     = static_cast<uint8_t>((buf[i]     * a + 127) / 255);
                buf[i + 1] = static_cast<uint8_t>((buf[i + 1] * a + 127) / 255);
                buf[i + 2] = static_cast<uint8_t>((buf[i + 2] * a + 127) / 255);
            }
        }
    }

    out.width = w;
    out.height = h;
    out.bgra = std::move(buf);
    return true;
}

// Dual-background DrawIconEx alpha recovery: guarantees accurate transparency for legacy HICONs.
bool ExtractHIconDualBuffer(HICON hIcon, int size, IconPixels& out) {
    if (!hIcon || size <= 0) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size;
    bmi.bmiHeader.biHeight = -size;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDC = GetDC(nullptr);
    HDC dcBlack = CreateCompatibleDC(screenDC);
    HDC dcWhite = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);

    void* bitsBlack = nullptr;
    void* bitsWhite = nullptr;
    HBITMAP bmBlack = CreateDIBSection(dcBlack, &bmi, DIB_RGB_COLORS, &bitsBlack, nullptr, 0);
    HBITMAP bmWhite = CreateDIBSection(dcWhite, &bmi, DIB_RGB_COLORS, &bitsWhite, nullptr, 0);

    bool ok = false;
    if (dcBlack && dcWhite && bmBlack && bmWhite && bitsBlack && bitsWhite) {
        HGDIOBJ oldB = SelectObject(dcBlack, bmBlack);
        HGDIOBJ oldW = SelectObject(dcWhite, bmWhite);

        const size_t bytes = static_cast<size_t>(size) * static_cast<size_t>(size) * 4;
        std::memset(bitsBlack, 0x00, bytes);
        std::memset(bitsWhite, 0xFF, bytes);

        DrawIconEx(dcBlack, 0, 0, hIcon, size, size, 0, nullptr, DI_NORMAL);
        DrawIconEx(dcWhite, 0, 0, hIcon, size, size, 0, nullptr, DI_NORMAL);

        const auto* pb = static_cast<const uint8_t*>(bitsBlack);
        const auto* pw = static_cast<const uint8_t*>(bitsWhite);
        std::vector<uint8_t> res(bytes);

        bool anyVisible = false;
        for (size_t i = 0; i < bytes; i += 4) {
            const int db = static_cast<int>(pw[i]) - static_cast<int>(pb[i]);
            const int dg = static_cast<int>(pw[i + 1]) - static_cast<int>(pb[i + 1]);
            const int dr = static_cast<int>(pw[i + 2]) - static_cast<int>(pb[i + 2]);
            const int diff = (db + dg + dr) / 3;
            const int alpha = std::clamp(255 - diff, 0, 255);
            if (alpha > 0) anyVisible = true;
            // On black background, DrawIconEx already produces premultiplied RGB.
            res[i]     = static_cast<uint8_t>((std::min)(static_cast<int>(pb[i]), alpha));
            res[i + 1] = static_cast<uint8_t>((std::min)(static_cast<int>(pb[i + 1]), alpha));
            res[i + 2] = static_cast<uint8_t>((std::min)(static_cast<int>(pb[i + 2]), alpha));
            res[i + 3] = static_cast<uint8_t>(alpha);
        }

        if (anyVisible) {
            out.width = size;
            out.height = size;
            out.bgra = std::move(res);
            ok = true;
        }

        SelectObject(dcBlack, oldB);
        SelectObject(dcWhite, oldW);
    }

    if (bmBlack) DeleteObject(bmBlack);
    if (bmWhite) DeleteObject(bmWhite);
    if (dcBlack) DeleteDC(dcBlack);
    if (dcWhite) DeleteDC(dcWhite);
    return ok;
}

bool LoadViaShellItemImageFactory(IShellItem* item, int targetSize, IconPixels& out) {
    if (!item) return false;
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(item->QueryInterface(IID_PPV_ARGS(&factory)))) return false;

    const SIZE sz{targetSize, targetSize};
    HBITMAP hbm = nullptr;
    HRESULT hr = factory->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbm);
    if (FAILED(hr) || !hbm) {
        hr = factory->GetImage(sz, SIIGBF_RESIZETOFIT | SIIGBF_BIGGERSIZEOK, &hbm);
    }
    if (FAILED(hr) || !hbm) return false;

    const bool ok = ExtractHBitmapBgra(hbm, out, false);
    DeleteObject(hbm);
    return ok && out.HasVisiblePixels();
}

bool DownscalePixelsWic(const IconPixels& src, int targetSize, IconPixels& out) {
    if (!src.IsValid() || targetSize < 32 || src.width <= targetSize) {
        out = src;
        return src.HasVisiblePixels();
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        out = src;
        return src.HasVisiblePixels();
    }

    ComPtr<IWICBitmap> bmp;
    const UINT srcStride = static_cast<UINT>(src.width * 4);
    const UINT srcBytes = static_cast<UINT>(src.bgra.size());
    if (FAILED(wic->CreateBitmapFromMemory(
            static_cast<UINT>(src.width),
            static_cast<UINT>(src.height),
            GUID_WICPixelFormat32bppPBGRA,
            srcStride,
            srcBytes,
            const_cast<BYTE*>(src.bgra.data()),
            &bmp)) || !bmp) {
        out = src;
        return src.HasVisiblePixels();
    }

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) || !scaler) {
        out = src;
        return src.HasVisiblePixels();
    }

    const UINT dstW = static_cast<UINT>(targetSize);
    const UINT dstH = static_cast<UINT>(
        (std::max)(1, static_cast<int>(std::lround(static_cast<double>(src.height) * targetSize / src.width))));
    if (FAILED(scaler->Initialize(bmp.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
        out = src;
        return src.HasVisiblePixels();
    }

    IconPixels scaled;
    scaled.width = static_cast<int>(dstW);
    scaled.height = static_cast<int>(dstH);
    const UINT dstStride = dstW * 4;
    scaled.bgra.resize(static_cast<size_t>(dstStride) * dstH);
    if (FAILED(scaler->CopyPixels(nullptr, dstStride, static_cast<UINT>(scaled.bgra.size()), scaled.bgra.data()))) {
        out = src;
        return src.HasVisiblePixels();
    }

    out = std::move(scaled);
    return out.HasVisiblePixels();
}

bool LoadViaIconLocation(const std::wstring& lnkPath, int targetSize, IconPixels& out) {
    ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        return false;
    }
    ComPtr<IPersistFile> pf;
    if (FAILED(link.As(&pf)) || FAILED(pf->Load(lnkPath.c_str(), STGM_READ))) {
        return false;
    }

    wchar_t rawIcon[MAX_PATH * 2]{};
    int iconIndex = 0;
    if (FAILED(link->GetIconLocation(rawIcon, static_cast<int>(std::size(rawIcon)), &iconIndex)) || rawIcon[0] == L'\0') {
        return false;
    }

    wchar_t expanded[MAX_PATH * 2]{};
    const DWORD n = ExpandEnvironmentStringsW(rawIcon, expanded, static_cast<DWORD>(std::size(expanded)));
    const std::wstring iconPath = (n > 0 && n < std::size(expanded)) ? std::wstring(expanded) : std::wstring(rawIcon);

    if (iconPath.empty() || GetFileAttributesW(iconPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    const int extractSize = 256;

    // .ico file: LoadImageW loads the highest matching icon frame (up to 256x256) directly without any Shell border.
    if (EndsWithInsensitive(iconPath, L".ico")) {
        HICON hIcon = static_cast<HICON>(LoadImageW(nullptr, iconPath.c_str(), IMAGE_ICON, extractSize, extractSize, LR_LOADFROMFILE));
        if (hIcon) {
            IconPixels hiRes;
            const bool ok = ExtractHIconDualBuffer(hIcon, extractSize, hiRes);
            DestroyIcon(hIcon);
            if (ok && hiRes.HasVisiblePixels()) {
                return DownscalePixelsWic(hiRes, targetSize, out);
            }
        }
    }

    // .exe / .dll / .icl / fallback .ico: PrivateExtractIconsW extracts pure icon (up to 256x256) with zero thumbnail frame.
    HICON hIcon = nullptr;
    UINT iconId = 0;
    const UINT got = PrivateExtractIconsW(iconPath.c_str(), iconIndex, extractSize, extractSize, &hIcon, &iconId, 1, 0);
    if (got > 0 && hIcon) {
        IconPixels hiRes;
        const bool ok = ExtractHIconDualBuffer(hIcon, extractSize, hiRes);
        DestroyIcon(hIcon);
        if (ok && hiRes.HasVisiblePixels()) {
            return DownscalePixelsWic(hiRes, targetSize, out);
        }
    }

    return false;
}

bool LoadViaShellImageList(const std::wstring& path, int targetSize, IconPixels& out) {
    SHFILEINFOW sfi{};
    if (!SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX)) {
        return false;
    }

    const struct { int listId; int drawSz; } kTiers[] = {
        {SHIL_JUMBO, 256},
        {SHIL_EXTRALARGE, 48},
    };
    for (const auto& tier : kTiers) {
        ComPtr<IImageList> imgList;
        if (SUCCEEDED(SHGetImageList(tier.listId, IID_PPV_ARGS(&imgList))) && imgList) {
            HICON hIcon = nullptr;
            if (SUCCEEDED(imgList->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hIcon)) && hIcon) {
                IconPixels raw;
                const bool ok = ExtractHIconDualBuffer(hIcon, tier.drawSz, raw);
                DestroyIcon(hIcon);
                if (ok && raw.HasVisiblePixels()) {
                    if (raw.width > targetSize) {
                        return DownscalePixelsWic(raw, targetSize, out);
                    }
                    out = std::move(raw);
                    return true;
                }
            }
        }
    }

    SHFILEINFOW sfiLarge{};
    if (SHGetFileInfoW(path.c_str(), 0, &sfiLarge, sizeof(sfiLarge), SHGFI_ICON | SHGFI_LARGEICON) && sfiLarge.hIcon) {
        ExtractHIconDualBuffer(sfiLarge.hIcon, (std::min)(targetSize, 64), out);
        DestroyIcon(sfiLarge.hIcon);
        return out.HasVisiblePixels();
    }
    return false;
}

} // namespace

IconPixels IconLoader::LoadFromPath(const std::wstring& path, int targetSize) {
    IconPixels out;
    if (path.empty()) return out;

    const int desiredSize = std::clamp(targetSize, 32, 256);

    // 1. For .lnk shortcuts: honor explicit user/shortcut IconLocation directly at up to 256px.
    //    NEVER override shortcuts with forced shell:AppsFolder UWP blue tiles and NEVER modify .lnk files.
    if (EndsWithInsensitive(path, L".lnk")) {
        if (LoadViaIconLocation(path, desiredSize, out)) {
            return out;
        }
    }

    // 2. Shell item image factory at 256px + WIC Fant downscale.
    ComPtr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        IconPixels hiRes;
        if (LoadViaShellItemImageFactory(item.Get(), 256, hiRes)) {
            if (DownscalePixelsWic(hiRes, desiredSize, out)) {
                return out;
            }
        }
    }

    // 3. Resolve .lnk target: extract embedded 256px icon if present, then Shell item image factory.
    if (EndsWithInsensitive(path, L".lnk")) {
        const std::wstring target = ResolveShortcutTarget(path);
        if (!target.empty() && _wcsicmp(target.c_str(), path.c_str()) != 0) {
            if (PrivateExtractIconsW(target.c_str(), 0, 0, 0, nullptr, nullptr, 0, 0) > 0) {
                HICON hIcon = nullptr;
                UINT iconId = 0;
                if (PrivateExtractIconsW(target.c_str(), 0, 256, 256, &hIcon, &iconId, 1, 0) > 0 && hIcon) {
                    IconPixels hiRes;
                    const bool ok = ExtractHIconDualBuffer(hIcon, 256, hiRes);
                    DestroyIcon(hIcon);
                    if (ok && hiRes.HasVisiblePixels() && DownscalePixelsWic(hiRes, desiredSize, out)) {
                        return out;
                    }
                }
            }
            ComPtr<IShellItem> targetItem;
            if (SUCCEEDED(SHCreateItemFromParsingName(target.c_str(), nullptr, IID_PPV_ARGS(&targetItem)))) {
                IconPixels hiRes;
                if (LoadViaShellItemImageFactory(targetItem.Get(), 256, hiRes)) {
                    if (DownscalePixelsWic(hiRes, desiredSize, out)) {
                        return out;
                    }
                }
            }
        }
    }

    // 4. Fallback: SHIL_JUMBO (256x256) -> SHIL_EXTRALARGE (48x48) -> SHGFI_LARGEICON.
    if (LoadViaShellImageList(path, desiredSize, out)) {
        return out;
    }

    return out;
}

IconPixels IconLoader::LoadMyComputer(int targetSize) {
    IconPixels out;
    ComPtr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:MyComputerFolder", nullptr, IID_PPV_ARGS(&item)))) {
        if (LoadViaShellItemImageFactory(item.Get(), targetSize, out)) {
            return out;
        }
    }
    if (SUCCEEDED(SHCreateItemFromParsingName(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", nullptr, IID_PPV_ARGS(&item)))) {
        if (LoadViaShellItemImageFactory(item.Get(), targetSize, out)) {
            return out;
        }
    }
    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(SIID_DESKTOPPC, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon) {
        ExtractHIconDualBuffer(sii.hIcon, (std::min)(targetSize, 64), out);
        DestroyIcon(sii.hIcon);
    }
    return out;
}

IconPixels IconLoader::LoadRecycleBin(bool isEmpty, int targetSize) {
    IconPixels out;
    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    const SHSTOCKICONID id = isEmpty ? SIID_RECYCLER : SIID_RECYCLERFULL;
    if (SUCCEEDED(SHGetStockIconInfo(id, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon) {
        ExtractHIconDualBuffer(sii.hIcon, (std::min)(targetSize, 64), out);
        DestroyIcon(sii.hIcon);
    }
    return out;
}

IconPixels IconLoader::LoadForDockItem(const std::string& id, const std::wstring& path, int targetSize) {
    if (id == "explorer") {
        auto pc = LoadMyComputer(targetSize);
        if (pc.HasVisiblePixels()) return pc;
    }
    if (id == "__trash__") {
        return LoadRecycleBin(IsRecycleBinEmpty(), targetSize);
    }
    return LoadFromPath(path, targetSize);
}

bool IconLoader::IsRecycleBinEmpty() {
    SHQUERYRBINFO info{};
    info.cbSize = sizeof(info);
    if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &info))) {
        return info.i64NumItems == 0;
    }
    return true;
}

std::wstring IconLoader::ResolveShortcutTarget(const std::wstring& path) {
    if (path.empty() || !EndsWithInsensitive(path, L".lnk")) {
        return path;
    }

    ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        return {};
    }

    ComPtr<IPersistFile> pf;
    if (FAILED(link.As(&pf))) {
        return {};
    }

    if (FAILED(pf->Load(path.c_str(), STGM_READ))) {
        return {};
    }

    wchar_t target[MAX_PATH]{};
    auto expandIfNeeded = [](const wchar_t* raw) -> std::wstring {
        if (!raw || raw[0] == L'\0') return {};
        wchar_t expanded[MAX_PATH]{};
        const DWORD n = ExpandEnvironmentStringsW(raw, expanded, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            return std::wstring(expanded);
        }
        return std::wstring(raw);
    };

    std::wstring resolved;
    if (SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) && target[0] != L'\0') {
        resolved = expandIfNeeded(target);
    }
    if (resolved.empty()) {
        ZeroMemory(target, sizeof(target));
        if (SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, 0)) && target[0] != L'\0') {
            resolved = expandIfNeeded(target);
        }
    }
    if (resolved.empty()) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(link->GetIDList(&pidl)) && pidl) {
            ZeroMemory(target, sizeof(target));
            if (SHGetPathFromIDListW(pidl, target) && target[0] != L'\0') {
                resolved = expandIfNeeded(target);
            }
            CoTaskMemFree(pidl);
        }
    }

    if (!resolved.empty() && GetFileAttributesW(resolved.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return resolved;
    }

    // Fallback to the shortcut's real working directory if it exists on disk.
    wchar_t wd[MAX_PATH]{};
    if (SUCCEEDED(link->GetWorkingDirectory(wd, MAX_PATH)) && wd[0] != L'\0') {
        const std::wstring wdExpanded = expandIfNeeded(wd);
        const DWORD attrs = GetFileAttributesW(wdExpanded.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            return wdExpanded;
        }
    }
    return resolved;
}

namespace {

std::wstring GetKnownFolderDir(const KNOWNFOLDERID& folderId) {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(folderId, 0, nullptr, &p)) && p) {
        std::wstring dir(p);
        CoTaskMemFree(p);
        return dir;
    }
    return {};
}

std::wstring FindFileInDirShallow(const std::filesystem::path& dir, const std::wstring& fileName, int maxDepth) {
    if (dir.empty()) return {};
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return {};

    // Fast direct check first.
    const auto direct = dir / fileName;
    if (GetFileAttributesW(direct.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return direct.wstring();
    }

    if (maxDepth <= 0) return {};

    for (std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::directory_iterator();
         it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const auto nested = FindFileInDirShallow(it->path(), fileName, maxDepth - 1);
        if (!nested.empty()) return nested;
    }
    return {};
}

} // namespace

std::wstring IconLoader::ResolveExistingOrFallbackPath(const std::wstring& path) {
    if (path.empty()) return path;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return path;
    }

    const std::filesystem::path fsPath(path);
    const std::wstring fileName = fsPath.filename().wstring();
    if (fileName.empty()) return path;

    const KNOWNFOLDERID searchFolders[] = {
        FOLDERID_Desktop,
        FOLDERID_PublicDesktop,
        FOLDERID_Programs,
        FOLDERID_CommonPrograms,
    };

    for (const auto& fid : searchFolders) {
        const std::wstring dir = GetKnownFolderDir(fid);
        if (dir.empty()) continue;
        const int depth = (fid == FOLDERID_Programs || fid == FOLDERID_CommonPrograms) ? 2 : 1;
        const std::wstring hit = FindFileInDirShallow(std::filesystem::path(dir), fileName, depth);
        if (!hit.empty()) {
            return hit;
        }
    }
    return path;
}

IconPixels IconLoader::LoadFromHIcon(void* hIconPtr, int targetSize) {
    IconPixels out;
    if (!hIconPtr || targetSize <= 0) return out;
    ExtractHIconDualBuffer(reinterpret_cast<HICON>(hIconPtr), targetSize, out);
    return out;
}

} // namespace dg
