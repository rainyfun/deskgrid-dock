#include "sys/media_controller.h"

#include <Windows.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>

#include "sys/app_launcher.h"
#include "sys/system_status.h"

using Microsoft::WRL::ComPtr;
using namespace winrt::Windows::Media::Control;
using namespace winrt::Windows::Storage::Streams;

namespace dg {

namespace {

std::wstring ToLower(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

std::wstring ExtractExeStem(const std::wstring& aumid) {
    if (aumid.empty()) return {};
    std::wstring s = aumid;
    const size_t slash = s.find_last_of(L"\\/");
    if (slash != std::wstring::npos) s = s.substr(slash + 1);
    const size_t bang = s.find(L'!');
    if (bang != std::wstring::npos) s = s.substr(0, bang);
    const size_t dotExe = ToLower(s).rfind(L".exe");
    if (dotExe != std::wstring::npos) s = s.substr(0, dotExe);
    // Common UWP / AUMID package prefixes
    const std::wstring lo = ToLower(s);
    if (lo.find(L"spotify") != std::wstring::npos) return L"spotify";
    if (lo.find(L"qqmusic") != std::wstring::npos) return L"qqmusic";
    if (lo.find(L"cloudmusic") != std::wstring::npos || lo.find(L"netease") != std::wstring::npos) return L"cloudmusic";
    if (lo.find(L"chrome") != std::wstring::npos) return L"chrome";
    if (lo.find(L"msedge") != std::wstring::npos || lo.find(L"microsoftedge") != std::wstring::npos) return L"msedge";
    if (lo.find(L"firefox") != std::wstring::npos) return L"firefox";
    if (lo.find(L"applemusic") != std::wstring::npos || lo.find(L"appleinc.applemusic") != std::wstring::npos) return L"applemusic";
    if (lo.find(L"kugou") != std::wstring::npos) return L"kugou";
    if (lo.find(L"kuwo") != std::wstring::npos) return L"kuwomusic";
    if (lo.find(L"potplayer") != std::wstring::npos) return L"potplayermini64";
    if (lo.find(L"vlc") != std::wstring::npos) return L"vlc";
    if (lo.find(L"zune") != std::wstring::npos || lo.find(L"mediaplayer") != std::wstring::npos) return L"microsoft.media.player";
    return ToLower(s);
}

std::wstring FriendlySourceName(const std::wstring& aumid) {
    const std::wstring lo = ToLower(aumid);
    if (lo.find(L"qqmusic") != std::wstring::npos) return L"QQ音乐";
    if (lo.find(L"cloudmusic") != std::wstring::npos || lo.find(L"netease") != std::wstring::npos) return L"网易云音乐";
    if (lo.find(L"spotify") != std::wstring::npos) return L"Spotify";
    if (lo.find(L"applemusic") != std::wstring::npos) return L"Apple Music";
    if (lo.find(L"kugou") != std::wstring::npos) return L"酷狗音乐";
    if (lo.find(L"kuwo") != std::wstring::npos) return L"酷我音乐";
    if (lo.find(L"chrome") != std::wstring::npos) return L"Chrome";
    if (lo.find(L"msedge") != std::wstring::npos || lo.find(L"microsoftedge") != std::wstring::npos) return L"Edge";
    if (lo.find(L"firefox") != std::wstring::npos) return L"Firefox";
    if (lo.find(L"potplayer") != std::wstring::npos) return L"PotPlayer";
    if (lo.find(L"vlc") != std::wstring::npos) return L"VLC";
    if (lo.find(L"bilibili") != std::wstring::npos) return L"哔哩哔哩";
    if (lo.find(L"zune") != std::wstring::npos || lo.find(L"mediaplayer") != std::wstring::npos) return L"媒体播放器";
    std::wstring stem = ExtractExeStem(aumid);
    if (!stem.empty()) {
        stem[0] = static_cast<wchar_t>(std::towupper(stem[0]));
        if (stem.size() > 14) stem.resize(14);
        return stem;
    }
    return L"媒体播放";
}

uint64_t HashBytes(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const size_t step = (len > 4096) ? (len / 1024) : 1;
    for (size_t i = 0; i < len; i += step) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    h ^= static_cast<uint64_t>(len);
    return h;
}

bool DecodeImageBytesWic(
    const std::vector<uint8_t>& raw,
    int& outW, int& outH,
    std::vector<uint8_t>& outBgra,
    uint8_t& outR, uint8_t& outG, uint8_t& outB) {
    if (raw.empty()) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(raw.data()), static_cast<DWORD>(raw.size())))) return false;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return false;

    UINT sw = 0, sh = 0;
    frame->GetSize(&sw, &sh);
    if (sw == 0 || sh == 0) return false;

    const UINT maxDim = 256;
    UINT tw = sw, th = sh;
    if (sw > maxDim || sh > maxDim) {
        if (sw >= sh) {
            tw = maxDim;
            th = (std::max)(1u, static_cast<UINT>(std::lround(static_cast<double>(sh) * maxDim / sw)));
        } else {
            th = maxDim;
            tw = (std::max)(1u, static_cast<UINT>(std::lround(static_cast<double>(sw) * maxDim / sh)));
        }
    }

    ComPtr<IWICBitmapSource> src = frame;
    if (tw != sw || th != sh) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(frame.Get(), tw, th, WICBitmapInterpolationModeFant))) {
            src = scaler;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    outW = static_cast<int>(tw);
    outH = static_cast<int>(th);
    outBgra.resize(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4);
    if (FAILED(conv->CopyPixels(nullptr, tw * 4, static_cast<UINT>(outBgra.size()), outBgra.data()))) {
        outBgra.clear();
        return false;
    }

    // Compute vivid average accent color for ambient-tint glow
    double sumR = 0, sumG = 0, sumB = 0, weight = 0;
    const size_t totalPx = static_cast<size_t>(tw) * static_cast<size_t>(th);
    const size_t stride = (std::max)(size_t{1}, totalPx / 512);
    for (size_t i = 0; i < totalPx; i += stride) {
        const uint8_t b = outBgra[i * 4 + 0];
        const uint8_t g = outBgra[i * 4 + 1];
        const uint8_t r = outBgra[i * 4 + 2];
        const uint8_t a = outBgra[i * 4 + 3];
        if (a < 128) continue;
        const int mx = (std::max)({r, g, b});
        const int mn = (std::min)({r, g, b});
        const double sat = (mx > 0) ? static_cast<double>(mx - mn) / mx : 0.0;
        const double w = 0.25 + sat * 1.8;
        sumR += r * w;
        sumG += g * w;
        sumB += b * w;
        weight += w;
    }
    if (weight > 0.01) {
        outR = static_cast<uint8_t>(std::clamp(std::lround(sumR / weight), 0L, 255L));
        outG = static_cast<uint8_t>(std::clamp(std::lround(sumG / weight), 0L, 255L));
        outB = static_cast<uint8_t>(std::clamp(std::lround(sumB / weight), 0L, 255L));
    } else {
        outR = 14; outG = 165; outB = 233;
    }
    return true;
}

std::wstring ProcessExeStem(DWORD pid) {
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring res;
    if (QueryFullProcessImageNameW(hProc, 0, buf, &len) && len > 0) {
        std::wstring full(buf, len);
        const size_t slash = full.find_last_of(L"\\/");
        if (slash != std::wstring::npos) full = full.substr(slash + 1);
        const size_t dot = full.rfind(L'.');
        if (dot != std::wstring::npos) full = full.substr(0, dot);
        res = ToLower(full);
    }
    CloseHandle(hProc);
    return res;
}

bool MatchesSourceExe(const std::wstring& procStem, const std::wstring& targetStem) {
    if (procStem.empty() || targetStem.empty()) return false;
    if (procStem == targetStem) return true;
    if (targetStem == L"potplayermini64" && procStem.find(L"potplayer") != std::wstring::npos) return true;
    if (procStem.find(targetStem) != std::wstring::npos && targetStem.size() >= 4) return true;
    if (targetStem.find(procStem) != std::wstring::npos && procStem.size() >= 4) return true;
    return false;
}

struct AppAudioSessionMatch {
    bool found = false;
    bool active = false;
    float volume = 1.0f;
    bool muted = false;
};

AppAudioSessionMatch QueryOrModifyAppAudioVolume(
    const std::wstring& targetStem,
    bool doSetVol, float newVol,
    bool doToggleMute) {
    AppAudioSessionMatch res;
    if (targetStem.empty()) return res;

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator))) || !enumerator) {
        return res;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) || !device) {
        return res;
    }
    ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) || !mgr) {
        return res;
    }
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(mgr->GetSessionEnumerator(&sessions)) || !sessions) {
        return res;
    }

    int count = 0;
    sessions->GetCount(&count);
    std::vector<ComPtr<ISimpleAudioVolume>> matchedVols;
    bool firstActiveFound = false;
    float refVol = 1.0f;
    bool refMuted = false;

    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(sessions->GetSession(i, &ctrl)) || !ctrl) continue;
        ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;
        DWORD pid = 0;
        if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0) continue;
        const std::wstring stem = ProcessExeStem(pid);
        if (!MatchesSourceExe(stem, targetStem)) continue;

        ComPtr<ISimpleAudioVolume> sav;
        if (FAILED(ctrl.As(&sav)) || !sav) continue;

        AudioSessionState st = AudioSessionStateInactive;
        ctrl->GetState(&st);
        const bool isAct = (st == AudioSessionStateActive);

        float v = 1.0f;
        BOOL m = FALSE;
        sav->GetMasterVolume(&v);
        sav->GetMute(&m);

        if (!res.found || (isAct && !firstActiveFound)) {
            res.found = true;
            res.active = isAct;
            refVol = v;
            refMuted = (m != FALSE);
            if (isAct) firstActiveFound = true;
        }
        matchedVols.push_back(sav);
    }

    if (res.found) {
        if (doSetVol) {
            const float clamped = std::clamp(newVol, 0.0f, 1.0f);
            for (auto& sav : matchedVols) {
                sav->SetMasterVolume(clamped, nullptr);
                if (clamped > 0.005f) sav->SetMute(FALSE, nullptr);
            }
            refVol = clamped;
            if (clamped > 0.005f) refMuted = false;
        }
        if (doToggleMute) {
            const BOOL targetMute = refMuted ? FALSE : TRUE;
            for (auto& sav : matchedVols) {
                sav->SetMute(targetMute, nullptr);
            }
            refMuted = (targetMute != FALSE);
        }
        res.volume = refVol;
        res.muted = refMuted;
    }
    return res;
}

float SampleLiveAudioPeak(const std::wstring& targetStem) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator))) || !enumerator) {
        return 0.0f;
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) || !device) {
        return 0.0f;
    }
    float bestPeak = 0.0f;
    if (!targetStem.empty()) {
        ComPtr<IAudioSessionManager2> mgr;
        if (SUCCEEDED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) && mgr) {
            ComPtr<IAudioSessionEnumerator> sessions;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&sessions)) && sessions) {
                int count = 0;
                sessions->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    ComPtr<IAudioSessionControl> ctrl;
                    if (FAILED(sessions->GetSession(i, &ctrl)) || !ctrl) continue;
                    ComPtr<IAudioSessionControl2> ctrl2;
                    if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;
                    DWORD pid = 0;
                    if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0) continue;
                    if (!MatchesSourceExe(ProcessExeStem(pid), targetStem)) continue;
                    ComPtr<IAudioMeterInformation> meter;
                    if (SUCCEEDED(ctrl.As(&meter)) && meter) {
                        float p = 0.0f;
                        if (SUCCEEDED(meter->GetPeakValue(&p)) && p > bestPeak) {
                            bestPeak = p;
                        }
                    }
                }
            }
        }
    }
    if (bestPeak < 0.002f) {
        ComPtr<IAudioMeterInformation> epMeter;
        if (SUCCEEDED(device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(epMeter.GetAddressOf()))) && epMeter) {
            float p = 0.0f;
            if (SUCCEEDED(epMeter->GetPeakValue(&p))) {
                bestPeak = p;
            }
        }
    }
    return std::clamp(bestPeak, 0.0f, 1.0f);
}

struct FindAppWndCtx {
    std::wstring targetStem;
    HWND bestHwnd = nullptr;
    std::wstring bestFullPath;
};

BOOL CALLBACK EnumFindAppWndProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<FindAppWndCtx*>(lParam);
    if (!IsWindowVisible(hwnd)) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    wchar_t title[64]{};
    if (GetWindowTextW(hwnd, title, static_cast<int>(std::size(title))) <= 0) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return TRUE;

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return TRUE;
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring fullPath;
    if (QueryFullProcessImageNameW(hProc, 0, buf, &len) && len > 0) {
        fullPath.assign(buf, len);
    }
    CloseHandle(hProc);
    if (fullPath.empty()) return TRUE;

    std::wstring stem = fullPath;
    const size_t slash = stem.find_last_of(L"\\/");
    if (slash != std::wstring::npos) stem = stem.substr(slash + 1);
    const size_t dot = stem.rfind(L'.');
    if (dot != std::wstring::npos) stem = stem.substr(0, dot);
    stem = ToLower(stem);

    if (MatchesSourceExe(stem, ctx->targetStem)) {
        ctx->bestHwnd = hwnd;
        ctx->bestFullPath = fullPath;
        return FALSE;
    }
    return TRUE;
}

std::wstring FindRunningExePathByStem(const std::wstring& targetStem) {
    if (targetStem.empty()) return {};
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    std::wstring found;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == GetCurrentProcessId()) continue;
            std::wstring exeName = pe.szExeFile;
            const size_t dot = exeName.rfind(L'.');
            if (dot != std::wstring::npos) exeName = exeName.substr(0, dot);
            if (!MatchesSourceExe(ToLower(exeName), targetStem)) continue;
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!hProc) continue;
            wchar_t buf[MAX_PATH * 2]{};
            DWORD len = static_cast<DWORD>(std::size(buf));
            if (QueryFullProcessImageNameW(hProc, 0, buf, &len) && len > 0) {
                found.assign(buf, len);
            }
            CloseHandle(hProc);
            if (!found.empty()) break;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

} // namespace

MediaController& MediaController::Instance() {
    static MediaController inst;
    return inst;
}

MediaController::~MediaController() {
    Stop();
}

void MediaController::Start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) return;
    worker_ = std::thread([this]() { WorkerLoop(); });
}

void MediaController::Stop() {
    if (!running_.exchange(false)) return;
    cmdCv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

MediaSnapshot MediaController::GetSnapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return snapshot_;
}

void MediaController::EnqueueCmd(PendingCmd cmd) {
    {
        std::lock_guard<std::mutex> lk(cmdMutex_);
        cmds_.push_back(cmd);
    }
    cmdCv_.notify_all();
}

void MediaController::TogglePlayPause() { EnqueueCmd({PendingCmd::Kind::Toggle, 0.0}); }
void MediaController::NextTrack()       { EnqueueCmd({PendingCmd::Kind::Next, 0.0}); }
void MediaController::PrevTrack()       { EnqueueCmd({PendingCmd::Kind::Prev, 0.0}); }
void MediaController::SeekTo(double s)  { EnqueueCmd({PendingCmd::Kind::Seek, s}); }
void MediaController::CycleSession()    { EnqueueCmd({PendingCmd::Kind::Cycle, 0.0}); }
void MediaController::SetAppVolume(float v) { EnqueueCmd({PendingCmd::Kind::SetVol, static_cast<double>(v)}); }
void MediaController::ToggleAppMute()   { EnqueueCmd({PendingCmd::Kind::ToggleMute, 0.0}); }

bool MediaController::ActivateSourceApp() {
    std::wstring stem;
    std::wstring fullPath;
    std::wstring friendly;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stem = lastSourceExeStem_;
        fullPath = lastSourceFullPath_;
        friendly = lastSourceDisplayName_;
    }
    if (stem.empty()) return false;

    FindAppWndCtx ctx{stem, nullptr, L""};
    EnumWindows(&EnumFindAppWndProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.bestHwnd) {
        if (!ctx.bestFullPath.empty()) {
            std::lock_guard<std::mutex> lk(mutex_);
            lastSourceFullPath_ = ctx.bestFullPath;
        }
        AppLauncher::FocusWindow(ctx.bestHwnd);
        return true;
    }
    if (fullPath.empty()) {
        fullPath = FindRunningExePathByStem(stem);
        if (!fullPath.empty()) {
            std::lock_guard<std::mutex> lk(mutex_);
            lastSourceFullPath_ = fullPath;
        }
    }
    if (SystemStatus::Instance().WakeTrayResidentApp(fullPath, friendly)) {
        return true;
    }
    if (!fullPath.empty()) {
        const INT_PTR rc = reinterpret_cast<INT_PTR>(
            ShellExecuteW(nullptr, L"open", fullPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        return rc > 32;
    }
    return false;
}

void MediaController::WorkerLoop() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
        // Apartment already initialized on this thread
    }

    GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
    try {
        manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    } catch (...) {
        manager = nullptr;
    }

    uint64_t cachedArtHash = 0;
    int cachedArtW = 0;
    int cachedArtH = 0;
    std::vector<uint8_t> cachedArtBgra;
    uint8_t cachedR = 14, cachedG = 165, cachedB = 233;
    std::wstring lastTrackKey;
    double cachedStartSec = 0.0;
    std::wstring cachedExeStem;
    bool wasPlaying = false;
    ULONGLONG nextFullPollAt = 0;

    while (running_.load()) {
        std::deque<PendingCmd> localCmds;
        {
            const DWORD waitMs = wasPlaying ? 45 : 600;
            std::unique_lock<std::mutex> lk(cmdMutex_);
            cmdCv_.wait_for(lk, std::chrono::milliseconds(waitMs), [&]() {
                return !running_.load() || !cmds_.empty();
            });
            if (!running_.load()) break;
            localCmds.swap(cmds_);
        }

        const ULONGLONG nowTick = GetTickCount64();
        if (wasPlaying && localCmds.empty() && nowTick < nextFullPollAt) {
            liveAudioPeak_.store(SampleLiveAudioPeak(cachedExeStem), std::memory_order_relaxed);
            continue;
        }
        nextFullPollAt = nowTick + 620ULL;

        if (!manager) {
            try {
                manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            } catch (...) {
                manager = nullptr;
                continue;
            }
        }

        try {
            const auto sessions = manager.GetSessions();
            const int sessionCount = static_cast<int>(sessions.Size());
            if (sessionCount <= 0) {
                wasPlaying = false;
                cachedExeStem.clear();
                cachedStartSec = 0.0;
                liveAudioPeak_.store(0.0f, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(mutex_);
                snapshot_ = MediaSnapshot{};
                lastSourceExeStem_.clear();
                lastSourceDisplayName_.clear();
                continue;
            }

            // Pick preferred session if valid, otherwise current system active session.
            GlobalSystemMediaTransportControlsSession active{nullptr};
            int activeIdx = 0;
            if (!localCmds.empty()) {
                for (const auto& c : localCmds) {
                    if (c.kind == PendingCmd::Kind::Cycle) {
                        preferredSessionIdx_ = (preferredSessionIdx_ + 1) % sessionCount;
                    }
                }
            }

            if (preferredSessionIdx_ >= 0 && preferredSessionIdx_ < sessionCount) {
                active = sessions.GetAt(static_cast<uint32_t>(preferredSessionIdx_));
                activeIdx = preferredSessionIdx_;
            } else {
                active = manager.GetCurrentSession();
                if (!active) active = sessions.GetAt(0);
                preferredSessionIdx_ = 0;
            }

            // If user didn't explicitly cycle away and preferred isn't playing while current IS playing, follow current.
            if (localCmds.empty()) {
                auto curSys = manager.GetCurrentSession();
                if (curSys && active) {
                    auto actInfo = active.GetPlaybackInfo();
                    auto curInfo = curSys.GetPlaybackInfo();
                    const bool actPlaying = actInfo && actInfo.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    const bool curPlaying = curInfo && curInfo.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    if (!actPlaying && curPlaying) {
                        active = curSys;
                        for (int i = 0; i < sessionCount; ++i) {
                            try {
                                if (sessions.GetAt(static_cast<uint32_t>(i)).SourceAppUserModelId() == curSys.SourceAppUserModelId()) {
                                    preferredSessionIdx_ = i;
                                    activeIdx = i;
                                    break;
                                }
                            } catch (...) {}
                        }
                    }
                }
            }
            (void)activeIdx;

            const std::wstring aumid(active.SourceAppUserModelId());
            const std::wstring exeStem = ExtractExeStem(aumid);
            const std::wstring friendly = FriendlySourceName(aumid);

            // Execute pending SMTC / CoreAudio commands
            bool doSetVol = false;
            float newVol = 1.0f;
            bool doToggleMute = false;
            for (const auto& c : localCmds) {
                try {
                    switch (c.kind) {
                        case PendingCmd::Kind::Toggle:
                            active.TryTogglePlayPauseAsync().get();
                            break;
                        case PendingCmd::Kind::Next:
                            active.TrySkipNextAsync().get();
                            break;
                        case PendingCmd::Kind::Prev:
                            active.TrySkipPreviousAsync().get();
                            break;
                        case PendingCmd::Kind::Seek: {
                            const int64_t ticks = static_cast<int64_t>(std::llround((cachedStartSec + (std::max)(0.0, c.value)) * 10000000.0));
                            active.TryChangePlaybackPositionAsync(ticks).get();
                            break;
                        }
                        case PendingCmd::Kind::SetVol:
                            doSetVol = true;
                            newVol = static_cast<float>(c.value);
                            break;
                        case PendingCmd::Kind::ToggleMute:
                            doToggleMute = true;
                            break;
                        case PendingCmd::Kind::Cycle:
                            break;
                    }
                } catch (...) {}
            }

            MediaSnapshot snap;
            snap.hasSession = true;
            snap.sessionCount = sessionCount;
            snap.sourceAppId = aumid;
            snap.sourceDisplayName = friendly;

            const auto pbInfo = active.GetPlaybackInfo();
            if (pbInfo) {
                snap.isPlaying = (pbInfo.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                const auto ctrls = pbInfo.Controls();
                if (ctrls) {
                    snap.canSeek = ctrls.IsPlaybackPositionEnabled();
                }
            }

            const auto tl = active.GetTimelineProperties();
            if (tl) {
                const double startSec = std::chrono::duration<double>(tl.StartTime()).count();
                const double endSec = std::chrono::duration<double>(tl.EndTime()).count();
                double posSec = std::chrono::duration<double>(tl.Position()).count();
                if (snap.isPlaying) {
                    const double elapsed = std::chrono::duration<double>(winrt::clock::now() - tl.LastUpdatedTime()).count();
                    if (elapsed > 0.0 && elapsed < 36000.0) {
                        posSec += elapsed;
                    }
                }
                cachedStartSec = startSec;
                snap.durationSec = (std::max)(0.0, endSec - startSec);
                snap.positionSec = std::clamp(posSec - startSec, 0.0, snap.durationSec > 0.0 ? snap.durationSec : posSec);
            } else {
                cachedStartSec = 0.0;
            }

            const auto props = active.TryGetMediaPropertiesAsync().get();
            if (props) {
                snap.title = std::wstring(props.Title());
                snap.artist = std::wstring(props.Artist());
                snap.album = std::wstring(props.AlbumTitle());
                const std::wstring trackKey = aumid + L"|" + snap.title + L"|" + snap.artist;
                if (trackKey != lastTrackKey) {
                    lastTrackKey = trackKey;
                    cachedArtHash = 0;
                    cachedArtBgra.clear();
                    cachedArtW = 0;
                    cachedArtH = 0;
                    cachedR = 14; cachedG = 165; cachedB = 233;

                    try {
                        const auto thumbRef = props.Thumbnail();
                        if (thumbRef) {
                            const auto stream = thumbRef.OpenReadAsync().get();
                            if (stream && stream.Size() > 0 && stream.Size() < 8 * 1024 * 1024) {
                                const uint32_t sz = static_cast<uint32_t>(stream.Size());
                                Buffer buf(sz);
                                stream.ReadAsync(buf, sz, InputStreamOptions::None).get();
                                const auto reader = DataReader::FromBuffer(buf);
                                std::vector<uint8_t> raw(buf.Length());
                                reader.ReadBytes(raw);
                                int dw = 0, dh = 0;
                                std::vector<uint8_t> bgra;
                                uint8_t ar = 14, ag = 165, ab = 233;
                                if (DecodeImageBytesWic(raw, dw, dh, bgra, ar, ag, ab)) {
                                    cachedArtHash = HashBytes(raw.data(), raw.size());
                                    if (cachedArtHash == 0) cachedArtHash = 1;
                                    cachedArtW = dw;
                                    cachedArtH = dh;
                                    cachedArtBgra = std::move(bgra);
                                    cachedR = ar; cachedG = ag; cachedB = ab;
                                }
                            }
                        }
                    } catch (...) {}
                }
            }

            if (cachedArtHash != 0) {
                snap.artworkHash = cachedArtHash;
                snap.artworkW = cachedArtW;
                snap.artworkH = cachedArtH;
                snap.artworkBgra = cachedArtBgra;
                snap.accentR = cachedR;
                snap.accentG = cachedG;
                snap.accentB = cachedB;
            }

            const auto audioMatch = QueryOrModifyAppAudioVolume(exeStem, doSetVol, newVol, doToggleMute);
            snap.hasAppVolume = audioMatch.found;
            snap.appVolume = audioMatch.volume;
            snap.appMuted = audioMatch.muted;

            cachedExeStem = exeStem;
            wasPlaying = snap.isPlaying;
            liveAudioPeak_.store(snap.isPlaying ? SampleLiveAudioPeak(exeStem) : 0.0f, std::memory_order_relaxed);

            {
                std::lock_guard<std::mutex> lk(mutex_);
                snapshot_ = std::move(snap);
                lastSourceExeStem_ = exeStem;
                lastSourceDisplayName_ = friendly;
            }
        } catch (...) {
            // Transient WinRT session switch / revoked token — retry cleanly next tick.
        }
    }

    winrt::uninit_apartment();
}

} // namespace dg
