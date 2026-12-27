#pragma once

#include <Windows.h>
#include <oleidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"

namespace dg {

struct HubPinnedItem {
    std::string id;
    std::wstring name;
    std::wstring path;
    std::wstring resolvedDir;
    bool isDir = false;
};

struct FolderStackCallbacks {
    std::function<std::vector<HubPinnedItem>()> getPinnedItems;
    std::function<void(const std::string& pinnedId)> onRemovePinnedItem;
    std::function<void(const std::string& pinnedId, const std::wstring& newName)> onRenamePinnedItem;
    std::function<void()> onEntriesChanged;
    std::function<std::wstring()> getStorageDir;
    std::function<void(const std::vector<std::wstring>& paths)> onDropFiles;
};

class FolderStackPopup {
public:
    explicit FolderStackPopup(D2DContext& ctx);
    ~FolderStackPopup();

    FolderStackPopup(const FolderStackPopup&) = delete;
    FolderStackPopup& operator=(const FolderStackPopup&) = delete;

    void ToggleOrShowHub(
        HINSTANCE hInstance,
        POINT anchorBottomCenterPx,
        bool isDark,
        FolderStackCallbacks callbacks);

    void RefreshIfVisible();
    void Hide();
    void Destroy();
    void UpdateTheme(bool isDark);

    bool IsVisible() const { return visible_; }
    bool IsInSelfOleDrag() const { return oleDragging_; }
    bool IsPinned() const { return pinned_; }
    void SetDropHover(bool hovering);
    void UpdateDropHover(bool hovering, POINT screenPt);
    void HandleDroppedFiles(const std::vector<std::wstring>& paths);
    void HandleDroppedFiles(const std::vector<std::wstring>& paths, POINT screenPt, bool shiftDown, bool ctrlDown);

    bool RenderPreview(
        HINSTANCE hInstance,
        bool isDark,
        const std::wstring& pngPath);

    HWND Handle() const { return surface_.Handle(); }

private:
    enum class FileKind {
        Folder,
        Pdf,
        Doc,
        Sheet,
        Slide,
        Image,
        Archive,
        Code,
        Media,
        Generic,
    };

    enum class SortMode {
        Modified,
        Name,
    };

    struct StackEntry {
        std::wstring name;
        std::wstring fullPath;
        std::wstring openDirPath;
        std::wstring sizeLabel;
        std::wstring timeLabel;
        std::wstring extBadge;
        FileKind kind = FileKind::Generic;
        bool isDir = false;
        uint64_t mtimeFiletime = 0;
        std::string organizerEntryId;
        std::string pinnedItemId;
    };

    struct NavFrame {
        std::wstring path;
        std::wstring title;
        bool isHubRoot = false;
    };

    struct HitRect {
        std::string id;
        D2D1_RECT_F rect{};
        int index = -1;
    };

    struct PendingDropOp {
        std::wstring srcPath;
        std::wstring targetDir;
        std::wstring fileName;
        bool isMove = false;
        bool isDir = false;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void EnsureResources();
    void ReleaseResources();
    void LoadCurrentDirectory();
    void SortEntries();
    void ComputeWindowBounds(float* outContentH);
    void PositionWindow(POINT anchorPx, float scale);
    void Render(bool updateWindow = true);
    void ShowItemContextMenu(size_t idx, POINT screenPt);
    void ShowBlankContextMenu(POINT screenPt);
    static bool CopyPathToClipboard(HWND ownerHwnd, const std::wstring& path);
    static bool ReadPathsFromClipboard(HWND ownerHwnd, std::vector<std::wstring>& outPaths);
    static bool DeletePathToRecycleBin(HWND ownerHwnd, const std::wstring& path);
    int HitTestDropFolderIndex(POINT screenPt) const;
    bool ExecuteFileOp(const PendingDropOp& op, bool replaceExisting, bool autoRename, std::wstring* outDstPath = nullptr);
    void ResolveCurrentConflict(int action);
    bool IsConflictActive() const { return !pendingConflicts_.empty(); }
    bool HasUnconsumedPaste() const;
    void PerformPasteFromClipboard();

    void DrawFileKindIcon(ID2D1DCRenderTarget* rt, const D2D1_RECT_F& rc, FileKind kind, const std::wstring& extBadge);
    static FileKind ClassifyPath(const std::wstring& name, bool isDir);
    static std::wstring ExtractExtBadge(const std::wstring& path);
    static std::wstring FormatFileSize(uint64_t bytes);
    static std::wstring FormatFileTimeShort(const FILETIME& ft);

    D2DContext& ctx_;
    LayeredSurface surface_;
    HINSTANCE hInstance_ = nullptr;
    FolderStackCallbacks callbacks_;

    bool created_ = false;
    bool visible_ = false;
    bool isDark_ = false;
    bool previewMode_ = false;
    bool listView_ = false; // user-locked: grid
    bool menuOpen_ = false;
    bool oleDragging_ = false;
    bool dropHover_ = false;
    bool dropRegistered_ = false;
    bool pinned_ = false;
    bool waitingDeactivateCheck_ = false;
    int dropTargetFolderIndex_ = -1;
    POINT deactivateDownPt_{};
    ULONGLONG dropJustFinishedMs_ = 0;
    std::vector<PendingDropOp> pendingConflicts_;
    std::vector<std::wstring> pendingPastePaths_;
    DWORD consumedClipboardSeq_ = 0;
    SortMode sortMode_ = SortMode::Modified; // user-locked: modified

    size_t hubFolderCount_ = 0;
    size_t hubFileCount_ = 0;
    std::vector<NavFrame> navStack_;
    std::vector<StackEntry> entries_;
    std::vector<HitRect> hits_;
    std::string hoverId_;
    int hoverIndex_ = -1;
    int pressItemIndex_ = -1;
    POINT pressScreenPt_{};
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    POINT lastAnchorPx_{};

    Microsoft::WRL::ComPtr<IDropTarget> dropTarget_;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontItemLabel_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontListName_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontListMeta_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontFooterPath_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontFooterBtn_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontEmpty_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fontIconTag_;

    // User-locked geometry tokens from folder-stack-studio/tokens.json
    static constexpr UINT_PTR kTimerDeactivateCheck = 301;
    static constexpr float kShadowPad = 18.0f;
    static constexpr float kPopW = 440.0f;
    static constexpr float kRadius = 25.0f;
    static constexpr float kBgOpacity = 0.85f;
    static constexpr int kColumns = 5;
    static constexpr float kHeaderH = 46.0f;
    static constexpr float kFooterH = 38.0f;
    static constexpr float kMaxBodyH = 268.0f;
};

} // namespace dg
