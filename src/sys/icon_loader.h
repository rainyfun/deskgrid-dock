#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dg {

struct IconPixels {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra; // premultiplied 32bpp BGRA, top-down

    bool IsValid() const {
        return width > 0 && height > 0 &&
               bgra.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    }

    bool HasVisiblePixels() const {
        if (!IsValid()) return false;
        for (size_t i = 3; i < bgra.size(); i += 4) {
            if (bgra[i] > 16) return true;
        }
        return false;
    }
};

class IconLoader {
public:
    static constexpr int kDefaultIconSize = 256;

    static IconPixels LoadForDockItem(
        const std::string& id,
        const std::wstring& path,
        int targetSize = kDefaultIconSize);

    static IconPixels LoadFromPath(const std::wstring& path, int targetSize = kDefaultIconSize);
    static IconPixels LoadFromHIcon(void* hIconPtr, int targetSize = 36);
    static IconPixels LoadMyComputer(int targetSize = kDefaultIconSize);
    static IconPixels LoadRecycleBin(bool isEmpty, int targetSize = kDefaultIconSize);

    static bool IsRecycleBinEmpty();
    static std::wstring ResolveShortcutTarget(const std::wstring& path);
    static std::wstring ResolveExistingOrFallbackPath(const std::wstring& path);
};

} // namespace dg
