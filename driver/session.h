// Multitrack session playback engine. Streams a folder of mono/stereo files
// (wav/flac/mp3), a single interleaved multichannel wav, or an explicit
// manifest into 32 channels of float audio, clocked by the caller.
//
// Threading:
//   - load()/unload()/transport methods: driver control thread only.
//   - render(): ASIO clock thread. Lock-free against the prefetch thread in
//     steady state; a critical section (try-entered on the render side)
//     guards ring resets on seek/flush.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

struct SessionSource;  // one decoded file (defined in session.cpp)

class Session {
public:
    static constexpr uint32_t kMaxChannels = 32;

    Session();
    ~Session();

    // path may be: a directory (auto-scan, natural sort), a single audio
    // file (channels mapped 1..N), or a manifest file ("chan|path" lines).
    bool load(const std::string& pathUtf8, double driverRate, std::string& err);
    void unload();
    bool isLoaded() const { return loaded_.load(); }

    void play();
    void stop();   // rewind to loopA (or 0)
    void pause();
    void seekSeconds(double s);
    void setLoop(bool enabled, double aSec, double bSec);
    void setDriverRate(double rate);  // re-derives ratios, keeps session loaded

    // Fill dst with `frames` frames of 32-channel interleaved float audio.
    // Silent when stopped/paused/unloaded. Never blocks, never touches disk.
    void render(float* dst, uint32_t frames);

    uint32_t playState() const { return playState_.load(); }
    uint32_t channelCount() const { return channelCount_; }
    double   lengthSeconds() const;
    double   playheadSeconds() const;
    bool     isResampling() const { return resampling_; }
    // valid while loaded; ch < kMaxChannels
    const char* channelName(uint32_t ch) const;

private:
    void prefetchLoop();
    void produceBlock();
    void seekAllSources(uint64_t driverFrame);
    void requestFlush(uint64_t driverFrame);
    uint64_t ringReadable() const;
    uint64_t ringWritable() const;

    std::vector<std::unique_ptr<SessionSource>> sources_;
    char names_[kMaxChannels][64] = {};
    uint32_t channelCount_ = 0;
    double driverRate_ = 48000.0;
    uint64_t lengthFrames_ = 0;  // in driver-rate frames
    bool resampling_ = false;

    // ring of interleaved kMaxChannels-float frames
    std::vector<float> ring_;
    uint64_t ringFrames_ = 0;
    std::atomic<uint64_t> ringHead_{0};  // consumer (render) position, in frames
    std::atomic<uint64_t> ringTail_{0};  // producer position, in frames
    CRITICAL_SECTION ringLock_;          // held only for reset + memcpy-in

    std::atomic<uint32_t> playState_{0};
    std::atomic<bool> loaded_{false};
    std::atomic<bool> running_{false};   // prefetch thread alive
    std::atomic<uint64_t> producerPos_{0};   // session timeline, driver frames
    std::atomic<uint64_t> playheadFrames_{0};// consumer-side display position
    std::atomic<bool> seekPending_{false};
    std::atomic<uint64_t> seekTarget_{0};

    std::atomic<bool> loopEnabled_{false};
    std::atomic<uint64_t> loopAFrames_{0};
    std::atomic<uint64_t> loopBFrames_{0};  // 0 => end of session

    std::thread prefetchThread_;
    HANDLE wakeEvent_ = nullptr;
    std::vector<float> blockBuf_;    // producer scratch, interleaved
};
