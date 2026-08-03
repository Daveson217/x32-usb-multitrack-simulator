// Monitoring path: DAW's ASIO outputs 1-2 -> default Windows render device
// (WASAPI shared mode). Fed from the ASIO clock thread via a lock-free SPSC
// ring; a dedicated thread owns all WASAPI objects and re-initializes on
// device errors (default-device change, unplug). Drift between the ASIO
// clock and the render device is absorbed by dropping ring content when it
// backs up; glitches here never affect what the DAW records.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

class MonitorOut {
public:
    MonitorOut();
    ~MonitorOut();

    void start(double asioRate);
    void stop();
    // stereo interleaved, from the ASIO clock thread; never blocks
    void push(const float* lr, uint32_t frames);

private:
    void threadMain();
    bool renderOnce();  // one device session; false = retry after delay

    static constexpr uint32_t kRingFrames = 16384;  // stereo frames
    std::vector<float> ring_;
    std::atomic<uint64_t> head_{0}, tail_{0};
    std::atomic<bool> running_{false};
    std::atomic<double> asioRate_{48000.0};
    std::thread thread_;
    HANDLE wakeEvent_ = nullptr;
    // resampler state (thread-owned)
    double phase_ = 0.0;
    float lastL_ = 0.f, lastR_ = 0.f;
};
