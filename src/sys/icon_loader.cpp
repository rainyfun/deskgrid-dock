#include "sys/icon_loader.h"

#include <Windows.h>
#include <ShlObj.h>
#include <Shlwapi.h>
#include <ShObjIdl.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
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

    const int drawSize = std::clamp(targetSize, 48, 128);

    // .ico file: LoadImageW loads the highest matching icon frame directly without any Shell border.
    if (EndsWithInsensitive(iconPath, L".ico")) {
        HICON hIcon = static_cast<HICON>(LoadImageW(nullptr, iconPath.c_str(), IMAGE_ICON, drawSize, drawSize, LR_LOADFROMFILE));
        if (hIcon) {
            const bool ok = ExtractHIconDualBuffer(hIcon, drawSize, out);
            DestroyIcon(hIcon);
            if (ok && out.HasVisiblePixels()) return true;
        }
    }

    // .exe / .dll / .icl / fallback .ico: PrivateExtractIconsW extracts pure icon with zero thumbnail frame.
    HICON hIcon = nullptr;
    UINT iconId = 0;
    const UINT got = PrivateExtractIconsW(iconPath.c_str(), iconIndex, drawSize, drawSize, &hIcon, &iconId, 1, 0);
    if (got > 0 && hIcon) {
        const bool ok = ExtractHIconDualBuffer(hIcon, drawSize, out);
        DestroyIcon(hIcon);
        if (ok && out.HasVisiblePixels()) return true;
    }

    return false;
}

bool LoadViaAppsFolderAumid(const std::wstring& lnkPath, int targetSize, IconPixels& out) {
    ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        return false;
    }
    ComPtr<IPersistFile> pf;
    if (FAILED(link.As(&pf)) || FAILED(pf->Load(lnkPath.c_str(), STGM_READ))) {
        return false;
    }

    std::wstring aumid;
    ComPtr<IPropertyStore> store;
    if (SUCCEEDED(link.As(&store)) && store) {
        PROPVARIANT pv{};
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0] != L'\0') {
                aumid = pv.pwszVal;
            }
            PropVariantClear(&pv);
        }
    }

    if (aumid.empty()) {
        // Also try shell item property store directly on the .lnk file.
        ComPtr<IShellItem2> item2;
        if (SUCCEEDED(SHCreateItemFromParsingName(lnkPath.c_str(), nullptr, IID_PPV_ARGS(&item2))) && item2) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item2->GetString(PKEY_AppUserModel_ID, &p)) && p) {
                aumid = p;
                CoTaskMemFree(p);
            }
        }
    }

    if (!aumid.empty()) {
        const std::wstring appsPath = L"shell:AppsFolder\\" + aumid;
        ComPtr<IShellItem> appItem;
        if (SUCCEEDED(SHCreateItemFromParsingName(appsPath.c_str(), nullptr, IID_PPV_ARGS(&appItem))) && appItem) {
            if (LoadViaShellItemImageFactory(appItem.Get(), targetSize, out)) {
                return true;
            }
        }
    }

    // Fallback: match the shortcut stem name directly inside shell:AppsFolder (cached once per process).
    std::wstring stem = std::filesystem::path(lnkPath).stem().wstring();
    if (stem.empty()) return false;

    auto toLower = [](std::wstring s) {
        std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
            return static_cast<wchar_t>(std::towlower(ch));
        });
        return s;
    };

    static bool s_appsLoaded = false;
    static std::unordered_map<std::wstring, std::wstring> s_appsMap;

    if (!s_appsLoaded) {
        s_appsLoaded = true;
        ComPtr<IShellItem> appsFolder;
        if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:AppsFolder", nullptr, IID_PPV_ARGS(&appsFolder))) && appsFolder) {
            ComPtr<IEnumShellItems> enumerator;
            if (SUCCEEDED(appsFolder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&enumerator))) && enumerator) {
                ComPtr<IShellItem> candidate;
                ULONG fetched = 0;
                while (enumerator->Next(1, &candidate, &fetched) == S_OK && fetched == 1) {
                    PWSTR namePtr = nullptr;
                    PWSTR parsePtr = nullptr;
                    if (SUCCEEDED(candidate->GetDisplayName(SIGDN_NORMALDISPLAY, &namePtr)) && namePtr) {
                        if (SUCCEEDED(candidate->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &parsePtr)) && parsePtr) {
                            const std::wstring key = toLower(namePtr);
                            const std::wstring val(parsePtr);
                            const bool isUwp = (val.find(L'!') != std::wstring::npos);
                            auto it = s_appsMap.find(key);
                            if (it == s_appsMap.end() || (isUwp && it->second.find(L'!') == std::wstring::npos)) {
                                s_appsMap[key] = val;
                            }
                            CoTaskMemFree(parsePtr);
                        }
                        CoTaskMemFree(namePtr);
                    }
                    candidate.Reset();
                }
            }
        }
    }

    const auto it = s_appsMap.find(toLower(stem));
    if (it != s_appsMap.end() && !it->second.empty()) {
        const std::wstring appsPath = L"shell:AppsFolder\\" + it->second;
        ComPtr<IShellItem> appItem;
        if (SUCCEEDED(SHCreateItemFromParsingName(appsPath.c_str(), nullptr, IID_PPV_ARGS(&appItem))) && appItem) {
            return LoadViaShellItemImageFactory(appItem.Get(), targetSize, out);
        }
    }
    return false;
}

} // namespace

IconPixels IconLoader::LoadFromPath(const std::wstring& path, int targetSize) {
    IconPixels out;
    if (path.empty()) return out;

    // 1. For .lnk shortcuts:
    //    a) Explicit IconLocation (crisp, zero thumbnail border on CATIA & regular apps).
    //    b) Store/UWP AppsFolder AUMID (survives WindowsApps version updates for Muse, ChatGPT, Terminal!).
    if (EndsWithInsensitive(path, L".lnk")) {
        if (LoadViaIconLocation(path, targetSize, out)) {
            return out;
        }
        if (LoadViaAppsFolderAumid(path, targetSize, out)) {
            return out;
        }
    }

    // 2. Shell item image factory (crisp 96x96 for regular apps/folders).
    ComPtr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        if (LoadViaShellItemImageFactory(item.Get(), targetSize, out)) {
            return out;
        }
    }

    // 3. Resolve .lnk target and try Shell item factory on the real target.
    if (EndsWithInsensitive(path, L".lnk")) {
        const std::wstring target = ResolveShortcutTarget(path);
        if (!target.empty() && _wcsicmp(target.c_str(), path.c_str()) != 0) {
            ComPtr<IShellItem> targetItem;
            if (SUCCEEDED(SHCreateItemFromParsingName(target.c_str(), nullptr, IID_PPV_ARGS(&targetItem)))) {
                if (LoadViaShellItemImageFactory(targetItem.Get(), targetSize, out)) {
                    return out;
                }
            }
        }
    }

    // 4. Fallback: SHGetFileInfoW + dual-buffer DrawIconEx alpha recovery.
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
        ExtractHIconDualBuffer(sfi.hIcon, (std::min)(targetSize, 64), out);
        DestroyIcon(sfi.hIcon);
        if (out.HasVisiblePixels()) return out;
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
    if (SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) && target[0] != L'\0') {
        wchar_t expanded[MAX_PATH]{};
        const DWORD n = ExpandEnvironmentStringsW(target, expanded, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            return std::wstring(expanded);
        }
        return std::wstring(target);
    }
    return {};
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

} // namespace dg
