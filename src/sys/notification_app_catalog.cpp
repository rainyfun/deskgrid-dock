#include "sys/notification_app_catalog.h"

#include "app/config_store.h"
#include "app/logger.h"
#include "sys/icon_loader.h"
#include "sys/system_status.h"

#include <ShObjIdl.h>
#include <ShlObj.h>
#include <TlHelp32.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <fstream>
#include <sstream>

namespace dg {

using Microsoft::WRL::ComPtr;
using nlohmann::json;

namespace {

// PKEY_AppUserModel_ID = {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 5
const PROPERTYKEY kPkeyAumid = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    5
};

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::wstring TrimW(std::wstring s) {
    while (!s.empty() && std::iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Fnv1a64HexW(const std::wstring& s) {
    const std::string u8 = WideToUtf8(s);
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : u8) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    wchar_t buf[32]{};
    swprintf_s(buf, L"%016llx", static_cast<unsigned long long>(h));
    return buf;
}

int64_t NowEpochSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::wstring ExpandEnvW(const std::wstring& raw) {
    if (raw.find(L'%') == std::wstring::npos) return raw;
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = ExpandEnvironmentStringsW(raw.c_str(), buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return std::wstring(buf);
    }
    return raw;
}

std::wstring CleanIconFilePath(std::wstring raw) {
    raw = TrimW(raw);
    if (raw.empty()) return {};
    const std::wstring lo = ToLowerW(raw);
    if (lo.rfind(L"ms-appx://", 0) == 0 || lo.rfind(L"ms-appdata://", 0) == 0 ||
        lo.rfind(L"http://", 0) == 0 || lo.rfind(L"https://", 0) == 0) {
        return {};
    }
    if (lo.rfind(L"file:///", 0) == 0) {
        raw = raw.substr(8);
        std::replace(raw.begin(), raw.end(), L'/', L'\\');
    }
    // Strip trailing ,<iconIndex> (e.g., "C:\Foo\app.exe,0")
    if (!raw.empty() && raw.front() == L'"') {
        const size_t q = raw.find(L'"', 1);
        if (q != std::wstring::npos) {
            raw = raw.substr(1, q - 1);
        }
    } else {
        const size_t comma = raw.rfind(L',');
        if (comma != std::wstring::npos) {
            bool allDigits = (comma + 1 < raw.size());
            for (size_t i = comma + 1; i < raw.size(); ++i) {
                if (!(std::iswdigit(raw[i]) || (i == comma + 1 && raw[i] == L'-'))) {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits) {
                raw.resize(comma);
            }
        }
    }
    raw = TrimW(ExpandEnvW(raw));
    std::replace(raw.begin(), raw.end(), L'/', L'\\');
    return raw;
}

std::wstring ReadRegStringW(HKEY root, const std::wstring& subKey, const wchar_t* valueName) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) {
        return {};
    }
    wchar_t buf[1024]{};
    DWORD type = 0;
    DWORD cb = sizeof(buf);
    std::wstring out;
    if (RegQueryValueExW(hk, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof(wchar_t)) {
        out.assign(buf);
    }
    RegCloseKey(hk);
    return TrimW(out);
}

std::wstring ExtractStemFromAumidOrPath(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring s = ToLowerW(TrimW(raw));
    const size_t bang = s.find(L'!');
    if (bang != std::wstring::npos) s.resize(bang);
    const size_t slash = s.find_last_of(L"\\/");
    if (slash != std::wstring::npos) s = s.substr(slash + 1);
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".exe") == 0) {
        s.resize(s.size() - 4);
    }
    return TrimW(s);
}

std::vector<std::wstring> TokenizeIdentifier(const std::wstring& raw) {
    std::vector<std::wstring> tokens;
    const std::wstring lo = ToLowerW(raw);
    std::wstring cur;
    auto flush = [&]() {
        if (cur.size() >= 3 &&
            cur != L"com" && cur != L"org" && cur != L"net" && cur != L"app" &&
            cur != L"desktop" && cur != L"client" && cur != L"windows" &&
            cur != L"microsoft" && cur != L"electron" && cur != L"exe" &&
            cur != L"x64" && cur != L"x86" && cur != L"win" && cur != L"tray" &&
            cur != L"stable" && cur != L"inc" && cur != L"corp" && cur != L"llc" &&
            cur != L"ltd" && cur != L"installer" && cur != L"setup") {
            tokens.push_back(cur);
        }
        cur.clear();
    };
    for (wchar_t ch : lo) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9') || (ch >= 0x4E00 && ch <= 0x9FFF)) {
            cur.push_back(ch);
        } else {
            flush();
        }
    }
    flush();
    return tokens;
}

std::wstring QueryExePathFromPidLocal(DWORD pid) {
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD size = static_cast<DWORD>(std::size(buf));
    std::wstring out;
    if (QueryFullProcessImageNameW(hProc, 0, buf, &size) && size > 0) {
        out.assign(buf, size);
    }
    CloseHandle(hProc);
    return out;
}

bool HasVisibleAlphaPixels(const std::vector<uint8_t>& pbgra) {
    if (pbgra.size() < 4) return false;
    for (size_t i = 3; i < pbgra.size(); i += 4) {
        if (pbgra[i] > 16) return true;
    }
    return false;
}

bool DecodeWicFileToPbgra(const std::wstring& path, int targetSize, std::vector<uint8_t>& outPbgra, int& outW, int& outH) {
    outPbgra.clear();
    outW = 0;
    outH = 0;
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return false;

    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> converter;
    const UINT sz = static_cast<UINT>(targetSize);
    if (FAILED(wic->CreateBitmapScaler(&scaler)) || !scaler ||
        FAILED(scaler->Initialize(frame.Get(), sz, sz, WICBitmapInterpolationModeHighQualityCubic)) ||
        FAILED(wic->CreateFormatConverter(&converter)) || !converter ||
        FAILED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return false;
    }
    const UINT stride = sz * 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(stride) * sz);
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
        return false;
    }
    if (!HasVisibleAlphaPixels(pixels)) return false;
    outPbgra = std::move(pixels);
    outW = targetSize;
    outH = targetSize;
    return true;
}

bool ConvertHBitmapToPbgra(HBITMAP hbmp, int targetSize, std::vector<uint8_t>& outPbgra, int& outW, int& outH) {
    outPbgra.clear();
    outW = 0;
    outH = 0;
    if (!hbmp) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }

    auto tryMode = [&](WICBitmapAlphaChannelOption alphaOpt) -> bool {
        ComPtr<IWICBitmap> wbmp;
        if (FAILED(wic->CreateBitmapFromHBITMAP(hbmp, nullptr, alphaOpt, &wbmp)) || !wbmp) {
            return false;
        }
        UINT bw = 0, bh = 0;
        if (FAILED(wbmp->GetSize(&bw, &bh)) || bw == 0 || bh == 0) return false;

        ComPtr<IWICBitmapSource> src = wbmp;
        if (bw != static_cast<UINT>(targetSize) || bh != static_cast<UINT>(targetSize)) {
            ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
                SUCCEEDED(scaler->Initialize(wbmp.Get(), static_cast<UINT>(targetSize),
                                             static_cast<UINT>(targetSize),
                                             WICBitmapInterpolationModeHighQualityCubic))) {
                src = scaler;
            }
        }
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic->CreateFormatConverter(&converter)) || !converter ||
            FAILED(converter->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom))) {
            return false;
        }
        const UINT stride = static_cast<UINT>(targetSize) * 4;
        std::vector<uint8_t> pixels(static_cast<size_t>(stride) * static_cast<size_t>(targetSize));
        if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
            return false;
        }
        if (!HasVisibleAlphaPixels(pixels)) return false;
        outPbgra = std::move(pixels);
        outW = targetSize;
        outH = targetSize;
        return true;
    };

    if (tryMode(WICBitmapUsePremultipliedAlpha)) return true;
    if (tryMode(WICBitmapUseAlpha)) return true;
    return tryMode(WICBitmapIgnoreAlpha);
}

bool LoadAnyIconFileToPbgra(const std::wstring& path, int targetSize, std::vector<uint8_t>& outPbgra, int& outW, int& outH) {
    if (path.empty()) return false;
    const std::wstring lo = ToLowerW(path);
    const bool isRasterOrIco =
        (lo.size() > 4 && (lo.compare(lo.size() - 4, 4, L".png") == 0 ||
                           lo.compare(lo.size() - 4, 4, L".jpg") == 0 ||
                           lo.compare(lo.size() - 4, 4, L".bmp") == 0 ||
                           lo.compare(lo.size() - 4, 4, L".ico") == 0)) ||
        (lo.size() > 5 && lo.compare(lo.size() - 5, 5, L".jpeg") == 0);
    if (isRasterOrIco && DecodeWicFileToPbgra(path, targetSize, outPbgra, outW, outH)) {
        return true;
    }
    const IconPixels px = IconLoader::LoadFromPath(path, targetSize);
    if (px.HasVisiblePixels()) {
        outPbgra = px.bgra;
        outW = px.width;
        outH = px.height;
        return true;
    }
    return false;
}

std::wstring GetKnownFolderPathW(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &p)) || !p) return {};
    std::wstring out(p);
    CoTaskMemFree(p);
    return out;
}

} // namespace

NotificationAppCatalog& NotificationAppCatalog::Instance() {
    static NotificationAppCatalog inst;
    return inst;
}

NotificationAppCatalog::~NotificationAppCatalog() {
    Stop();
}

std::filesystem::path NotificationAppCatalog::CacheDir() const {
    std::lock_guard lock(mutex_);
    return cacheDir_;
}

size_t NotificationAppCatalog::EntryCount() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

void NotificationAppCatalog::ResetForTest(const std::filesystem::path& dir) {
    std::lock_guard lock(mutex_);
    cacheDir_ = dir;
    entries_.clear();
    stemToAumid_.clear();
    wpnHandlers_.clear();
    learningInFlight_.clear();
    learnFailedTick_.clear();
    std::error_code ec;
    if (!dir.empty()) {
        std::filesystem::create_directories(dir, ec);
    }
}

void NotificationAppCatalog::Start(std::filesystem::path cacheDir) {
    if (started_.load(std::memory_order_relaxed)) return;
    if (cacheDir.empty()) {
        cacheDir = ConfigStore::DefaultNativeBackupConfigPath().parent_path() / L"notif_app_cache";
    }
    {
        std::lock_guard lock(mutex_);
        cacheDir_ = cacheDir;
        std::error_code ec;
        std::filesystem::create_directories(cacheDir_, ec);
    }
    LoadCatalogFromDir(cacheDir);

    stopWatcher_.store(false, std::memory_order_relaxed);
    if (!stopEvent_) stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    else ResetEvent(stopEvent_);
    if (!rescanEvent_) rescanEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    else ResetEvent(rescanEvent_);

    started_.store(true, std::memory_order_relaxed);
    watcherThread_ = std::thread([this]() { WatcherThreadProc(); });
    Logger::Instance().Info("NotificationAppCatalog started (cached=" + std::to_string(EntryCount()) + ")");
}

void NotificationAppCatalog::Stop() {
    if (!started_.exchange(false, std::memory_order_relaxed)) return;
    stopWatcher_.store(true, std::memory_order_relaxed);
    if (stopEvent_) SetEvent(stopEvent_);
    if (watcherThread_.joinable()) watcherThread_.join();
    if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
    if (rescanEvent_) { CloseHandle(rescanEvent_); rescanEvent_ = nullptr; }
}

void NotificationAppCatalog::SyncFromWpnHandlers(const std::vector<WpnHandlerAsset>& handlers) {
    {
        std::lock_guard lock(mutex_);
        for (const auto& h : handlers) {
            if (h.primaryId.empty()) continue;
            const std::wstring key = ToLowerW(TrimW(h.primaryId));
            wpnHandlers_[key] = h;
            auto it = entries_.find(key);
            if (it != entries_.end()) {
                if (it->second.displayName.empty() && !h.displayName.empty()) {
                    it->second.displayName = h.displayName;
                }
                if (it->second.iconSource.empty() && !h.iconUri.empty()) {
                    it->second.iconSource = h.iconUri;
                }
            }
        }
    }
    if (rescanEvent_) SetEvent(rescanEvent_);
}

std::filesystem::path NotificationAppCatalog::MakePngPathLocked(const std::wstring& keyLower) const {
    if (cacheDir_.empty()) return {};
    return cacheDir_ / (Fnv1a64HexW(keyLower) + L".png");
}

bool NotificationAppCatalog::SaveIconPng(
    const std::filesystem::path& pngPath,
    const std::vector<uint8_t>& pbgra,
    int w,
    int h) {
    if (pngPath.empty() || w <= 0 || h <= 0 ||
        pbgra.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) {
        return false;
    }
    std::error_code ec;
    if (pngPath.has_parent_path()) {
        std::filesystem::create_directories(pngPath.parent_path(), ec);
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream ||
        FAILED(stream->InitializeFromFilename(pngPath.c_str(), GENERIC_WRITE))) {
        return false;
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || !frame ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)))) {
        return false;
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    const UINT stride = static_cast<UINT>(w) * 4;
    if (FAILED(frame->WritePixels(static_cast<UINT>(h), stride, stride * static_cast<UINT>(h),
                                  const_cast<BYTE*>(pbgra.data()))) ||
        FAILED(frame->Commit()) ||
        FAILED(encoder->Commit())) {
        return false;
    }
    return true;
}

bool NotificationAppCatalog::LoadIconPng(
    const std::filesystem::path& pngPath,
    std::vector<uint8_t>& outPbgra,
    int& outW,
    int& outH) {
    return DecodeWicFileToPbgra(pngPath.wstring(), kIconSize, outPbgra, outW, outH);
}

bool NotificationAppCatalog::LoadCatalogFromDir(const std::filesystem::path& dir) {
    const std::filesystem::path catPath = dir / L"catalog.json";
    std::ifstream ifs(catPath, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    json doc;
    try {
        doc = json::parse(oss.str());
    } catch (...) {
        return false;
    }
    if (!doc.contains("entries") || !doc["entries"].is_object()) return false;

    std::lock_guard lock(mutex_);
    cacheDir_ = dir;
    for (auto it = doc["entries"].begin(); it != doc["entries"].end(); ++it) {
        if (!it.value().is_object()) continue;
        const json& o = it.value();
        NotifAppEntry e;
        e.aumid = Utf8ToWide(o.value("aumid", it.key()));
        e.displayName = Utf8ToWide(o.value("displayName", ""));
        e.exePath = Utf8ToWide(o.value("exePath", ""));
        e.iconSource = Utf8ToWide(o.value("iconSource", ""));
        e.iconPngPath = Utf8ToWide(o.value("iconPngPath", ""));
        e.updatedAt = o.value("updatedAt", static_cast<int64_t>(0));
        const std::wstring key = ToLowerW(TrimW(e.aumid));
        if (key.empty()) continue;
        entries_[key] = e;
        const std::wstring stem = ExtractStemFromAumidOrPath(!e.exePath.empty() ? e.exePath : e.aumid);
        if (!stem.empty()) stemToAumid_[stem] = key;
    }
    return true;
}

void NotificationAppCatalog::SaveCatalogLocked() const {
    if (cacheDir_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(cacheDir_, ec);

    json root;
    root["version"] = 1;
    json obj = json::object();
    for (const auto& [k, e] : entries_) {
        obj[WideToUtf8(k)] = {
            {"aumid", WideToUtf8(e.aumid)},
            {"displayName", WideToUtf8(e.displayName)},
            {"exePath", WideToUtf8(e.exePath)},
            {"iconSource", WideToUtf8(e.iconSource)},
            {"iconPngPath", WideToUtf8(e.iconPngPath)},
            {"updatedAt", e.updatedAt},
        };
    }
    root["entries"] = std::move(obj);
    const std::filesystem::path tmp = cacheDir_ / L"catalog.json.tmp";
    const std::filesystem::path dst = cacheDir_ / L"catalog.json";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return;
        const std::string data = root.dump(2);
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void NotificationAppCatalog::StoreEntryAndPngLocked(
    const std::wstring& keyLower,
    NotifAppEntry entry,
    const std::vector<uint8_t>& pbgra,
    int w,
    int h) {
    if (keyLower.empty()) return;
    if (!pbgra.empty() && w > 0 && h > 0) {
        const std::filesystem::path pngPath = MakePngPathLocked(keyLower);
        if (!pngPath.empty() && SaveIconPng(pngPath, pbgra, w, h)) {
            entry.iconPngPath = pngPath.wstring();
        }
    }
    entry.updatedAt = NowEpochSec();
    auto existing = entries_.find(keyLower);
    if (existing != entries_.end()) {
        if (entry.displayName.empty()) entry.displayName = existing->second.displayName;
        if (entry.exePath.empty()) entry.exePath = existing->second.exePath;
        if (entry.iconSource.empty()) entry.iconSource = existing->second.iconSource;
        if (entry.iconPngPath.empty()) entry.iconPngPath = existing->second.iconPngPath;
    }
    entries_[keyLower] = entry;
    const std::wstring stem = ExtractStemFromAumidOrPath(!entry.exePath.empty() ? entry.exePath : entry.aumid);
    if (!stem.empty()) {
        stemToAumid_[stem] = keyLower;
    }
    SaveCatalogLocked();
}

void NotificationAppCatalog::RegisterLearnedEntryForTest(
    const std::wstring& aumid,
    const std::wstring& displayName,
    const std::vector<uint8_t>& pbgra,
    int w,
    int h) {
    std::lock_guard lock(mutex_);
    const std::wstring key = ToLowerW(TrimW(aumid));
    NotifAppEntry e;
    e.aumid = aumid;
    e.displayName = displayName;
    e.iconSource = L"test";
    StoreEntryAndPngLocked(key, std::move(e), pbgra, w, h);
}

bool NotificationAppCatalog::Lookup(
    const std::wstring& aumid,
    const std::wstring& exeStem,
    NotifAppEntry& outEntry) const {
    std::lock_guard lock(mutex_);
    if (!aumid.empty()) {
        const std::wstring key = ToLowerW(TrimW(aumid));
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            outEntry = it->second;
            return true;
        }
    }
    if (!exeStem.empty()) {
        const std::wstring stem = ToLowerW(TrimW(exeStem));
        auto sit = stemToAumid_.find(stem);
        if (sit != stemToAumid_.end()) {
            auto it = entries_.find(sit->second);
            if (it != entries_.end()) {
                outEntry = it->second;
                return true;
            }
        }
    }
    return false;
}

bool NotificationAppCatalog::ExtractAppsFolderIcon(
    const std::wstring& aumid,
    std::vector<uint8_t>& outPbgra,
    int& outW,
    int& outH,
    std::wstring& outDisplayName) {
    outPbgra.clear();
    outW = 0;
    outH = 0;
    outDisplayName.clear();
    if (aumid.empty()) return false;

    const std::wstring parsePath = L"shell:AppsFolder\\" + aumid;
    ComPtr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(parsePath.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item) {
        return false;
    }

    PWSTR rawName = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &rawName)) && rawName) {
        outDisplayName = rawName;
        CoTaskMemFree(rawName);
    }

    ComPtr<IShellItemImageFactory> imgFactory;
    if (FAILED(item.As(&imgFactory)) || !imgFactory) {
        return false;
    }
    HBITMAP hbmp = nullptr;
    HRESULT hr = imgFactory->GetImage(SIZE{kIconSize, kIconSize},
                                      SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
    if (FAILED(hr) || !hbmp) {
        hr = imgFactory->GetImage(SIZE{kIconSize, kIconSize}, SIIGBF_RESIZETOFIT, &hbmp);
    }
    if (FAILED(hr) || !hbmp) return false;

    const bool ok = ConvertHBitmapToPbgra(hbmp, kIconSize, outPbgra, outW, outH);
    DeleteObject(hbmp);
    return ok;
}

void NotificationAppCatalog::ScanAppsFolder(std::unordered_map<std::wstring, NotifAppEntry>& discovered) {
    ComPtr<IShellItem> appsFolder;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr,
                                    IID_PPV_ARGS(&appsFolder))) || !appsFolder) {
        return;
    }
    ComPtr<IEnumShellItems> enumerator;
    if (FAILED(appsFolder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&enumerator))) || !enumerator) {
        return;
    }

    ComPtr<IShellItem> item;
    while (enumerator->Next(1, &item, nullptr) == S_OK && item) {
        if (stopWatcher_.load(std::memory_order_relaxed)) break;

        ComPtr<IShellItem2> item2;
        if (SUCCEEDED(item.As(&item2)) && item2) {
            PROPVARIANT pv{};
            PropVariantInit(&pv);
            std::wstring aumid;
            if (SUCCEEDED(item2->GetProperty(kPkeyAumid, &pv))) {
                PWSTR p = nullptr;
                if (SUCCEEDED(PropVariantToStringAlloc(pv, &p)) && p) {
                    aumid = TrimW(p);
                    CoTaskMemFree(p);
                }
                PropVariantClear(&pv);
            }
            if (!aumid.empty()) {
                PWSTR rawName = nullptr;
                std::wstring dispName;
                if (SUCCEEDED(item2->GetDisplayName(SIGDN_NORMALDISPLAY, &rawName)) && rawName) {
                    dispName = TrimW(rawName);
                    CoTaskMemFree(rawName);
                }
                const std::wstring key = ToLowerW(aumid);
                auto& entry = discovered[key];
                entry.aumid = aumid;
                if (!dispName.empty()) entry.displayName = dispName;
                if (entry.iconSource.empty()) entry.iconSource = L"appsfolder:" + aumid;
            }
        }
        item.Reset();
    }
}

void NotificationAppCatalog::ScanAppUserModelIdRegistry(std::unordered_map<std::wstring, NotifAppEntry>& discovered) {
    const HKEY roots[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    for (HKEY root : roots) {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(root, L"Software\\Classes\\AppUserModelId", 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) {
            continue;
        }
        wchar_t nameBuf[512]{};
        DWORD idx = 0;
        while (!stopWatcher_.load(std::memory_order_relaxed)) {
            DWORD nameLen = static_cast<DWORD>(std::size(nameBuf));
            const LSTATUS st = RegEnumKeyExW(hk, idx++, nameBuf, &nameLen, nullptr, nullptr, nullptr, nullptr);
            if (st != ERROR_SUCCESS) break;
            const std::wstring aumid = TrimW(std::wstring(nameBuf, nameLen));
            if (aumid.empty()) continue;

            const std::wstring sub = L"Software\\Classes\\AppUserModelId\\" + aumid;
            const std::wstring dispName = ReadRegStringW(root, sub, L"DisplayName");
            const std::wstring iconUri = CleanIconFilePath(ReadRegStringW(root, sub, L"IconUri"));

            if (!dispName.empty() || !iconUri.empty()) {
                const std::wstring key = ToLowerW(aumid);
                auto& entry = discovered[key];
                if (entry.aumid.empty()) entry.aumid = aumid;
                if (entry.displayName.empty() && !dispName.empty()) entry.displayName = dispName;
                if (!iconUri.empty()) {
                    entry.iconSource = iconUri;
                    const std::wstring lo = ToLowerW(iconUri);
                    if (lo.size() > 4 && lo.compare(lo.size() - 4, 4, L".exe") == 0) {
                        entry.exePath = iconUri;
                    }
                }
            }
        }
        RegCloseKey(hk);
    }
}

bool NotificationAppCatalog::EnsurePngPathReady(const std::wstring& keyLower, NotifAppEntry& entry) {
    if (!entry.iconPngPath.empty() &&
        GetFileAttributesW(entry.iconPngPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    std::vector<uint8_t> pbgra;
    int w = 0, h = 0;
    std::wstring dispName;
    if (!entry.aumid.empty() && ExtractAppsFolderIcon(entry.aumid, pbgra, w, h, dispName)) {
        if (entry.displayName.empty() && !dispName.empty()) entry.displayName = dispName;
        std::lock_guard lock(mutex_);
        const std::filesystem::path pngPath = MakePngPathLocked(keyLower);
        if (!pngPath.empty() && SaveIconPng(pngPath, pbgra, w, h)) {
            entry.iconPngPath = pngPath.wstring();
            entry.updatedAt = NowEpochSec();
            return true;
        }
    }
    const std::wstring iconFile = CleanIconFilePath(entry.iconSource);
    if (!iconFile.empty() && LoadAnyIconFileToPbgra(iconFile, kIconSize, pbgra, w, h)) {
        std::lock_guard lock(mutex_);
        const std::filesystem::path pngPath = MakePngPathLocked(keyLower);
        if (!pngPath.empty() && SaveIconPng(pngPath, pbgra, w, h)) {
            entry.iconPngPath = pngPath.wstring();
            entry.updatedAt = NowEpochSec();
            return true;
        }
    }
    return false;
}

void NotificationAppCatalog::PerformFullScan(bool preCacheWpnIcons) {
    std::unordered_map<std::wstring, NotifAppEntry> discovered;
    ScanAppsFolder(discovered);
    ScanAppUserModelIdRegistry(discovered);

    if (stopWatcher_.load(std::memory_order_relaxed)) return;

    std::vector<std::wstring> newKeysToPreCache;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [k, disc] : discovered) {
            auto it = entries_.find(k);
            if (it == entries_.end()) {
                entries_[k] = disc;
                newKeysToPreCache.push_back(k);
            } else {
                if (!disc.displayName.empty()) it->second.displayName = disc.displayName;
                if (!disc.exePath.empty()) it->second.exePath = disc.exePath;
                if (it->second.iconSource.empty() && !disc.iconSource.empty()) {
                    it->second.iconSource = disc.iconSource;
                }
            }
            const std::wstring stem = ExtractStemFromAumidOrPath(!disc.exePath.empty() ? disc.exePath : disc.aumid);
            if (!stem.empty()) stemToAumid_[stem] = k;
        }
        if (preCacheWpnIcons) {
            for (const auto& [wk, wa] : wpnHandlers_) {
                if (entries_.count(wk) > 0) {
                    newKeysToPreCache.push_back(wk);
                } else if (!wa.displayName.empty() || !wa.iconUri.empty()) {
                    NotifAppEntry ne;
                    ne.aumid = wa.primaryId;
                    ne.displayName = wa.displayName;
                    ne.iconSource = wa.iconUri;
                    entries_[wk] = ne;
                    newKeysToPreCache.push_back(wk);
                }
            }
        }
    }

    // Proactively pre-cache PNG icons for WPN-registered apps and newly installed Start Menu apps
    // (capped per pass so startup stays ultra-lightweight and fast).
    size_t cachedNow = 0;
    const size_t cap = preCacheWpnIcons ? 64 : 16;
    for (const auto& k : newKeysToPreCache) {
        if (stopWatcher_.load(std::memory_order_relaxed) || cachedNow >= cap) break;
        NotifAppEntry copy;
        bool isWpn = false;
        {
            std::lock_guard lock(mutex_);
            auto it = entries_.find(k);
            if (it == entries_.end()) continue;
            copy = it->second;
            isWpn = (wpnHandlers_.count(k) > 0);
        }
        // On initial pass only rasterize WPN-registered handlers + skip bulk 244 PNG disk dump;
        // on Start Menu install delta, pre-cache newly installed apps immediately!
        if (preCacheWpnIcons && !isWpn) continue;
        if (EnsurePngPathReady(k, copy)) {
            std::lock_guard lock(mutex_);
            entries_[k] = copy;
            ++cachedNow;
        }
    }

    {
        std::lock_guard lock(mutex_);
        SaveCatalogLocked();
    }
    Logger::Instance().Info("NotificationAppCatalog scan done: totalEntries=" +
                            std::to_string(EntryCount()) + " preCached=" + std::to_string(cachedNow));
}

void NotificationAppCatalog::WatcherThreadProc() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // 1. Initial background scan (zero impact on Dock startup).
    PerformFullScan(/*preCacheWpnIcons=*/true);

    // 2. Watch both per-user and machine-wide Start Menu Programs for newly installed apps.
    std::vector<HANDLE> waitHandles;
    waitHandles.push_back(stopEvent_);
    waitHandles.push_back(rescanEvent_);

    const std::wstring userPrograms = GetKnownFolderPathW(FOLDERID_Programs);
    const std::wstring commonPrograms = GetKnownFolderPathW(FOLDERID_CommonPrograms);
    std::vector<HANDLE> dirHandles;
    auto addWatch = [&](const std::wstring& dir) {
        if (dir.empty()) return;
        HANDLE h = FindFirstChangeNotificationW(
            dir.c_str(), TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
        if (h && h != INVALID_HANDLE_VALUE) {
            dirHandles.push_back(h);
            waitHandles.push_back(h);
        }
    };
    addWatch(userPrograms);
    addWatch(commonPrograms);

    while (!stopWatcher_.load(std::memory_order_relaxed)) {
        const DWORD res = WaitForMultipleObjects(
            static_cast<DWORD>(waitHandles.size()), waitHandles.data(), FALSE, INFINITE);
        if (res == WAIT_OBJECT_0) {
            break;
        }
        if (res == WAIT_OBJECT_0 + 1) {
            // WPN baseline synced new handlers
            if (WaitForSingleObject(stopEvent_, 200) == WAIT_OBJECT_0) break;
            PerformFullScan(/*preCacheWpnIcons=*/true);
            continue;
        }
        if (res >= WAIT_OBJECT_0 + 2 && res < WAIT_OBJECT_0 + waitHandles.size()) {
            HANDLE changed = waitHandles[res - WAIT_OBJECT_0];
            FindNextChangeNotification(changed);
            // Debounce 2 seconds so installers finish dropping shortcuts before we scan.
            if (WaitForSingleObject(stopEvent_, 2000) == WAIT_OBJECT_0) break;
            for (HANDLE dh : dirHandles) {
                FindNextChangeNotification(dh);
            }
            PerformFullScan(/*preCacheWpnIcons=*/false);
        }
    }

    for (HANDLE dh : dirHandles) {
        FindCloseChangeNotification(dh);
    }
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
}

bool NotificationAppCatalog::TryResolveFromRegistryOrWpn(
    const std::wstring& aumid,
    std::vector<uint8_t>& outPbgra,
    int& outW,
    int& outH,
    std::wstring& outDisplayName,
    std::wstring& outIconSource) {
    if (aumid.empty()) return false;
    const std::wstring key = ToLowerW(TrimW(aumid));

    // Check WPN HandlerAssets first
    WpnHandlerAsset wpn;
    bool hasWpn = false;
    {
        std::lock_guard lock(mutex_);
        auto it = wpnHandlers_.find(key);
        if (it != wpnHandlers_.end()) {
            wpn = it->second;
            hasWpn = true;
        }
    }
    if (hasWpn) {
        if (outDisplayName.empty() && !wpn.displayName.empty()) outDisplayName = wpn.displayName;
        const std::wstring clean = CleanIconFilePath(wpn.iconUri);
        if (!clean.empty() && LoadAnyIconFileToPbgra(clean, kIconSize, outPbgra, outW, outH)) {
            outIconSource = clean;
            return true;
        }
    }

    // Check HKCU & HKLM AppUserModelId registry
    const HKEY roots[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    const std::wstring sub = L"Software\\Classes\\AppUserModelId\\" + aumid;
    for (HKEY root : roots) {
        const std::wstring dn = ReadRegStringW(root, sub, L"DisplayName");
        if (outDisplayName.empty() && !dn.empty()) outDisplayName = dn;
        const std::wstring iconFile = CleanIconFilePath(ReadRegStringW(root, sub, L"IconUri"));
        if (!iconFile.empty() && LoadAnyIconFileToPbgra(iconFile, kIconSize, outPbgra, outW, outH)) {
            outIconSource = iconFile;
            return true;
        }
    }
    return false;
}

bool NotificationAppCatalog::TryResolveFromRunningOrTray(
    const std::wstring& aumid,
    const std::wstring& exeStem,
    const std::wstring& hintExePath,
    std::vector<uint8_t>& outPbgra,
    int& outW,
    int& outH,
    std::wstring& outExePath) {
    // Direct hint exe path
    if (!hintExePath.empty() && LoadAnyIconFileToPbgra(hintExePath, kIconSize, outPbgra, outW, outH)) {
        outExePath = hintExePath;
        return true;
    }

    // Build fuzzy tokens from AUMID and exeStem
    std::vector<std::wstring> tokens = TokenizeIdentifier(aumid);
    if (!exeStem.empty()) {
        const std::wstring st = ToLowerW(exeStem);
        if (std::find(tokens.begin(), tokens.end(), st) == tokens.end()) {
            tokens.push_back(st);
        }
    }
    if (tokens.empty()) return false;

    // Running processes scan (exact stem match first, then fuzzy token match)
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        std::wstring fuzzyExe;
        if (Process32FirstW(snap, &pe)) {
            do {
                const std::wstring procStem = ExtractStemFromAumidOrPath(pe.szExeFile);
                if (procStem.empty() || procStem == L"svchost" || procStem == L"explorer" ||
                    procStem == L"rundll32" || procStem == L"conhost") {
                    continue;
                }
                if (!exeStem.empty() && procStem == ToLowerW(exeStem)) {
                    const std::wstring full = QueryExePathFromPidLocal(pe.th32ProcessID);
                    if (!full.empty() && LoadAnyIconFileToPbgra(full, kIconSize, outPbgra, outW, outH)) {
                        outExePath = full;
                        CloseHandle(snap);
                        return true;
                    }
                }
                if (fuzzyExe.empty()) {
                    for (const auto& tok : tokens) {
                        if (tok.size() >= 4 && (procStem == tok || procStem.find(tok) != std::wstring::npos)) {
                            const std::wstring full = QueryExePathFromPidLocal(pe.th32ProcessID);
                            if (!full.empty()) {
                                fuzzyExe = full;
                                break;
                            }
                        }
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        if (!fuzzyExe.empty() && LoadAnyIconFileToPbgra(fuzzyExe, kIconSize, outPbgra, outW, outH)) {
            outExePath = fuzzyExe;
            return true;
        }
    }

    // System tray live icon scan
    const auto trays = SystemStatus::Instance().ListTrayIcons(false, true);
    for (const auto& t : trays) {
        const std::wstring tLo = ToLowerW(t.exePath + L" " + t.label + L" " + t.tooltip);
        for (const auto& tok : tokens) {
            if (tok.size() >= 4 && tLo.find(tok) != std::wstring::npos) {
                if (!t.exePath.empty() && LoadAnyIconFileToPbgra(t.exePath, kIconSize, outPbgra, outW, outH)) {
                    outExePath = t.exePath;
                    return true;
                }
                if (t.icon.HasVisiblePixels()) {
                    outPbgra = t.icon.bgra;
                    outW = t.icon.width;
                    outH = t.icon.height;
                    outExePath = t.exePath;
                    return true;
                }
            }
        }
    }
    return false;
}

bool NotificationAppCatalog::ResolveAndCacheIconPixels(
    const std::wstring& aumid,
    const std::wstring& exeStem,
    const std::wstring& hintExePath,
    std::vector<uint8_t>& outPbgra,
    int& outW,
    int& outH,
    std::wstring& outDisplayName) {
    outPbgra.clear();
    outW = 0;
    outH = 0;

    const std::wstring key = !aumid.empty() ? ToLowerW(TrimW(aumid)) : ToLowerW(TrimW(exeStem));
    if (key.empty()) return false;

    // Tier 1: Hit persistent local PNG cache (O(1), <0.5ms)
    NotifAppEntry cached;
    bool hasCached = Lookup(aumid, exeStem, cached);
    if (hasCached) {
        if (outDisplayName.empty() && !cached.displayName.empty()) {
            outDisplayName = cached.displayName;
        }
        if (!cached.iconPngPath.empty() && LoadIconPng(cached.iconPngPath, outPbgra, outW, outH)) {
            return true;
        }
    }

    // Tier 2: Direct shell:AppsFolder\<aumid> (covers Win32 + Electron + UWP/MSIX)
    if (!aumid.empty()) {
        std::wstring afName;
        if (ExtractAppsFolderIcon(aumid, outPbgra, outW, outH, afName)) {
            if (!afName.empty()) outDisplayName = afName;
            NotifAppEntry ne;
            ne.aumid = aumid;
            ne.displayName = !afName.empty() ? afName : outDisplayName;
            ne.iconSource = L"appsfolder:" + aumid;
            std::lock_guard lock(mutex_);
            StoreEntryAndPngLocked(key, std::move(ne), outPbgra, outW, outH);
            return true;
        }
    }

    // Tier 2b: If catalog matched exeStem -> aumid, try that real AUMID via shell:AppsFolder
    if (hasCached && !cached.aumid.empty() && ToLowerW(cached.aumid) != key) {
        std::wstring afName;
        if (ExtractAppsFolderIcon(cached.aumid, outPbgra, outW, outH, afName)) {
            if (!afName.empty()) outDisplayName = afName;
            std::lock_guard lock(mutex_);
            StoreEntryAndPngLocked(ToLowerW(cached.aumid), cached, outPbgra, outW, outH);
            return true;
        }
    }

    // Tier 3: Registry AppUserModelId & WPN HandlerAssets IconUri
    std::wstring iconSrc;
    if (TryResolveFromRegistryOrWpn(aumid, outPbgra, outW, outH, outDisplayName, iconSrc)) {
        NotifAppEntry ne;
        ne.aumid = !aumid.empty() ? aumid : exeStem;
        ne.displayName = outDisplayName;
        ne.iconSource = iconSrc;
        std::lock_guard lock(mutex_);
        StoreEntryAndPngLocked(key, std::move(ne), outPbgra, outW, outH);
        return true;
    }

    // Tier 4: Hint exe / running process scan (exact + fuzzy AUMID tokens) / system tray icons
    std::wstring foundExe;
    if (TryResolveFromRunningOrTray(aumid, exeStem, hintExePath, outPbgra, outW, outH, foundExe)) {
        NotifAppEntry ne;
        ne.aumid = !aumid.empty() ? aumid : exeStem;
        ne.displayName = outDisplayName;
        ne.exePath = foundExe;
        ne.iconSource = !foundExe.empty() ? foundExe : L"tray";
        std::lock_guard lock(mutex_);
        StoreEntryAndPngLocked(key, std::move(ne), outPbgra, outW, outH);
        return true;
    }

    return false;
}

bool NotificationAppCatalog::TryLearnFromUninstallAndAppPaths(
    const std::wstring& aumid,
    const std::wstring& exeStem,
    const std::wstring& appName,
    std::vector<uint8_t>& outPbgra,
    int& outW,
    int& outH,
    std::wstring& outDisplayName,
    std::wstring& outExePath) {
    std::vector<std::wstring> tokens = TokenizeIdentifier(aumid + L" " + appName);
    if (!exeStem.empty()) {
        const std::wstring st = ToLowerW(exeStem);
        if (st.size() >= 3 && std::find(tokens.begin(), tokens.end(), st) == tokens.end()) {
            tokens.push_back(st);
        }
    }
    if (tokens.empty()) return false;

    // 1. Fuzzy match inside already-indexed AppsFolder catalog entries
    NotifAppEntry bestEntry;
    {
        std::lock_guard lock(mutex_);
        int bestScore = 0;
        for (const auto& [k, e] : entries_) {
            const std::wstring hay = ToLowerW(e.aumid + L" " + e.displayName);
            int score = 0;
            for (const auto& tok : tokens) {
                if (tok.size() >= 4 && hay.find(tok) != std::wstring::npos) {
                    score += static_cast<int>(tok.size());
                }
            }
            if (score > bestScore) {
                bestScore = score;
                bestEntry = e;
            }
        }
    }
    if (!bestEntry.aumid.empty()) {
        std::wstring disp;
        if (ExtractAppsFolderIcon(bestEntry.aumid, outPbgra, outW, outH, disp)) {
            outDisplayName = !disp.empty() ? disp : bestEntry.displayName;
            outExePath = bestEntry.exePath;
            return true;
        }
    }

    // 2. Scan Uninstall registry keys (HKCU, HKLM, WOW6432Node)
    struct RegRootPath { HKEY root; const wchar_t* path; };
    const RegRootPath uninstallKeys[3] = {
        {HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
    };
    for (const auto& rk : uninstallKeys) {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(rk.root, rk.path, 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) continue;
        wchar_t subBuf[512]{};
        DWORD idx = 0;
        while (true) {
            DWORD subLen = static_cast<DWORD>(std::size(subBuf));
            if (RegEnumKeyExW(hk, idx++, subBuf, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                break;
            }
            const std::wstring fullSub = std::wstring(rk.path) + L"\\" + std::wstring(subBuf, subLen);
            const std::wstring dn = ReadRegStringW(rk.root, fullSub, L"DisplayName");
            if (dn.empty()) continue;
            const std::wstring hay = ToLowerW(dn + L" " + std::wstring(subBuf, subLen));
            bool matched = false;
            for (const auto& tok : tokens) {
                if (tok.size() >= 4 && hay.find(tok) != std::wstring::npos) {
                    matched = true;
                    break;
                }
            }
            if (!matched) continue;
            const std::wstring iconFile = CleanIconFilePath(ReadRegStringW(rk.root, fullSub, L"DisplayIcon"));
            if (!iconFile.empty() && LoadAnyIconFileToPbgra(iconFile, kIconSize, outPbgra, outW, outH)) {
                outDisplayName = dn;
                outExePath = iconFile;
                RegCloseKey(hk);
                return true;
            }
        }
        RegCloseKey(hk);
    }

    // 3. Scan App Paths
    HKEY apKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths",
                      0, KEY_READ, &apKey) == ERROR_SUCCESS && apKey) {
        wchar_t subBuf[256]{};
        DWORD idx = 0;
        while (true) {
            DWORD subLen = static_cast<DWORD>(std::size(subBuf));
            if (RegEnumKeyExW(apKey, idx++, subBuf, &subLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                break;
            }
            const std::wstring stem = ExtractStemFromAumidOrPath(std::wstring(subBuf, subLen));
            bool matched = false;
            for (const auto& tok : tokens) {
                if (tok.size() >= 4 && (stem == tok || stem.find(tok) != std::wstring::npos)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) continue;
            const std::wstring fullSub = L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + std::wstring(subBuf, subLen);
            const std::wstring exe = CleanIconFilePath(ReadRegStringW(HKEY_LOCAL_MACHINE, fullSub, nullptr));
            if (!exe.empty() && LoadAnyIconFileToPbgra(exe, kIconSize, outPbgra, outW, outH)) {
                outExePath = exe;
                RegCloseKey(apKey);
                return true;
            }
        }
        RegCloseKey(apKey);
    }

    return false;
}

void NotificationAppCatalog::LearnMissingAppAsync(
    const std::wstring& aumid,
    const std::wstring& exeStem,
    const std::wstring& appName,
    LearnedCallback onLearned) {
    const std::wstring key = ToLowerW(TrimW(!aumid.empty() ? aumid : exeStem));
    if (key.empty()) return;

    {
        std::lock_guard lock(mutex_);
        if (learningInFlight_.count(key) > 0) return;
        const ULONGLONG now = GetTickCount64();
        auto fit = learnFailedTick_.find(key);
        if (fit != learnFailedTick_.end() && (now - fit->second) < 60000ULL) {
            return;
        }
        learningInFlight_.insert(key);
    }

    std::thread([this, key, aumid, exeStem, appName, onLearned = std::move(onLearned)]() {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::vector<uint8_t> pbgra;
        int w = 0, h = 0;
        std::wstring dispName = appName;
        std::wstring exePath;
        bool learned = false;

        if (!aumid.empty()) {
            std::wstring afName;
            if (ExtractAppsFolderIcon(aumid, pbgra, w, h, afName)) {
                if (!afName.empty()) dispName = afName;
                learned = true;
            }
        }
        if (!learned && TryResolveFromRunningOrTray(aumid, exeStem, L"", pbgra, w, h, exePath)) {
            learned = true;
        }
        if (!learned && TryLearnFromUninstallAndAppPaths(aumid, exeStem, appName, pbgra, w, h, dispName, exePath)) {
            learned = true;
        }

        NotifAppEntry saved;
        {
            std::lock_guard lock(mutex_);
            learningInFlight_.erase(key);
            if (learned) {
                learnFailedTick_.erase(key);
                NotifAppEntry ne;
                ne.aumid = !aumid.empty() ? aumid : exeStem;
                ne.displayName = dispName;
                ne.exePath = exePath;
                ne.iconSource = !exePath.empty() ? exePath : (L"learned:" + ne.aumid);
                StoreEntryAndPngLocked(key, ne, pbgra, w, h);
                saved = entries_[key];
                Logger::Instance().Info("NotificationAppCatalog learned missing app: key=" +
                                        WideToUtf8(key) + " name=" + WideToUtf8(saved.displayName));
            } else {
                learnFailedTick_[key] = GetTickCount64();
            }
        }

        if (learned && onLearned) {
            onLearned(aumid, saved, pbgra, w, h);
        }
        if (SUCCEEDED(comHr)) {
            CoUninitialize();
        }
    }).detach();
}

} // namespace dg
