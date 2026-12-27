#pragma once

#include <Windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dg {

struct MediaSnapshot {
    bool hasSession = false;
    bool isPlaying = false;
    int sessionCount = 0;

    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring sourceAppId;
    std::wstring sourceDisplayName;

    double positionSec = 0.0;
    double durationSec = 0.0;
    bool canSeek = false;

    bool hasAppVolume = false;
    float appVolume = 1.0f; // 0.0 .. 1.0
    bool appMuted = false;

    uint64_t artworkHash = 0;
    int artworkW = 0;
    int artworkH = 0;
    std::vector<uint8_t> artworkBgra; // premultiplied 32bpp BGRA
    uint8_t accentR = 14;
    uint8_t accentG = 165;
    uint8_t accentB = 233;
};

class MediaController {
public:
    static MediaController& Instance();

    void Start();
    void Stop();

    MediaSnapshot GetSnapshot() const;

    void TogglePlayPause();
    void NextTrack();
    void PrevTrack();
    void SeekTo(double seconds);
    void CycleSession();
    void SetAppVolume(float volume01);
    void ToggleAppMute();
    bool ActivateSourceApp();
    float GetLiveAudioPeak() const { return liveAudioPeak_.load(std::memory_order_relaxed); }

private:
    MediaController() = default;
    ~MediaController();

    MediaController(const MediaController&) = delete;
    MediaController& operator=(const MediaController&) = delete;

    struct PendingCmd {
        enum class Kind { Toggle, Next, Prev, Seek, Cycle, SetVol, ToggleMute } kind;
        double value = 0.0;
    };

    void WorkerLoop();
    void EnqueueCmd(PendingCmd cmd);

    mutable std::mutex mutex_;
    MediaSnapshot snapshot_;
    std::wstring lastSourceExeStem_;
    std::wstring lastSourceFullPath_;
    std::wstring lastSourceDisplayName_;

    std::mutex cmdMutex_;
    std::condition_variable cmdCv_;
    std::deque<PendingCmd> cmds_;
    std::atomic<bool> running_{false};
    std::atomic<float> liveAudioPeak_{0.0f};
    std::thread worker_;
    int preferredSessionIdx_ = 0;
};

} // namespace dg
