// X-USB Simulator: a user-mode ASIO driver exposing 32 virtual inputs fed by
// the Session playback engine, plus 32 outputs whose first pair is monitored
// on the default Windows output device. The "hardware clock" is a
// high-priority thread paced with QueryPerformanceCounter.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>   // COM base + the `interface` macro iasiodrv.h relies on
#include <unknwn.h>

#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "monitor_wasapi.h"
#include "session.h"
#include "shm_protocol.h"

// {7A5C3E10-9B4D-4C8F-A1E2-D30F5C6B7A91}
extern const CLSID CLSID_XUsbSimAsio;

class XUsbSimDriver : public IASIO {
public:
    static constexpr long kNumInputs = 32;
    static constexpr long kNumOutputs = 32;

    XUsbSimDriver();
    virtual ~XUsbSimDriver();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IASIO
    ASIOBool init(void* sysHandle) override;
    void getDriverName(char* name) override;
    long getDriverVersion() override;
    void getErrorMessage(char* string) override;
    ASIOError start() override;
    ASIOError stop() override;
    ASIOError getChannels(long* numInputChannels, long* numOutputChannels) override;
    ASIOError getLatencies(long* inputLatency, long* outputLatency) override;
    ASIOError getBufferSize(long* minSize, long* maxSize, long* preferredSize,
                            long* granularity) override;
    ASIOError canSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getSampleRate(ASIOSampleRate* sampleRate) override;
    ASIOError setSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getClockSources(ASIOClockSource* clocks, long* numSources) override;
    ASIOError setClockSource(long reference) override;
    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override;
    ASIOError getChannelInfo(ASIOChannelInfo* info) override;
    ASIOError createBuffers(ASIOBufferInfo* bufferInfos, long numChannels,
                            long bufferSize, ASIOCallbacks* callbacks) override;
    ASIOError disposeBuffers() override;
    ASIOError controlPanel() override;
    ASIOError future(long selector, void* opt) override;
    ASIOError outputReady() override;

private:
    struct ChannelBuf {
        bool isInput = false;
        long channel = 0;
        std::vector<int32_t> half[2];
    };

    void ensureControlThread();
    void controlLoop();
    void clockLoop();
    void doLoad(const std::string& path);
    void publishNames();
    void stopClock();

    std::atomic<ULONG> refCount_{1};
    std::mutex stateMu_;
    std::mutex sessionOpMu_;  // serializes session_ load/transport/rate ops

    double sampleRate_ = 48000.0;
    long bufferFrames_ = 0;
    ASIOCallbacks callbacks_{};
    bool buffersCreated_ = false;
    bool useTimeInfo_ = false;
    std::vector<ChannelBuf> chans_;
    bool inputActive_[kNumInputs] = {};
    bool outputActive_[kNumOutputs] = {};

    std::atomic<bool> clockRunning_{false};
    std::thread clockThread_;
    std::atomic<uint64_t> samplePos_{0};

    Session session_;
    MonitorOut monitor_;

    // shared memory control surface
    HANDLE shmFile_ = nullptr;
    XUsbSimShm* shm_ = nullptr;
    std::atomic<bool> controlRunning_{false};
    std::thread controlThread_;
    std::string lastLoadedPath_;

    std::vector<float> renderBuf_;   // frames * 32, clock thread only
    std::vector<float> monBuf_;      // frames * 2, clock thread only
    float peaks_[kNumInputs] = {};
};
