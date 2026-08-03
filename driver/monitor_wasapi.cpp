#include "monitor_wasapi.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <cmath>
#include <cstring>

// define the GUIDs locally: MinGW's libuuid coverage varies
static const CLSID kCLSID_MMDeviceEnumerator =
    {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID kIID_IMMDeviceEnumerator =
    {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const IID kIID_IAudioClient =
    {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const IID kIID_IAudioRenderClient =
    {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
static const GUID kSubtypeFloat =
    {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

MonitorOut::MonitorOut() {
    ring_.assign((size_t)kRingFrames * 2, 0.f);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

MonitorOut::~MonitorOut() {
    stop();
    if (wakeEvent_) CloseHandle(wakeEvent_);
}

void MonitorOut::start(double asioRate) {
    asioRate_.store(asioRate);
    if (running_.load()) return;
    head_.store(0);
    tail_.store(0);
    running_.store(true);
    thread_ = std::thread([this] { threadMain(); });
}

void MonitorOut::stop() {
    if (!running_.load()) return;
    running_.store(false);
    SetEvent(wakeEvent_);
    if (thread_.joinable()) thread_.join();
}

void MonitorOut::push(const float* lr, uint32_t frames) {
    if (!running_.load()) return;
    uint64_t head = head_.load(std::memory_order_acquire);
    uint64_t tail = tail_.load(std::memory_order_relaxed);
    uint64_t space = kRingFrames - (tail - head);
    if (frames > space) frames = (uint32_t)space;  // overflow: drop the excess
    for (uint32_t f = 0; f < frames; f++) {
        size_t slot = (size_t)((tail + f) % kRingFrames) * 2;
        ring_[slot] = lr[(size_t)f * 2];
        ring_[slot + 1] = lr[(size_t)f * 2 + 1];
    }
    tail_.store(tail + frames, std::memory_order_release);
}

void MonitorOut::threadMain() {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (running_.load()) {
        if (!renderOnce() && running_.load()) {
            // device gone / init failed: retry once a second
            for (int i = 0; i < 10 && running_.load(); i++) Sleep(100);
        }
    }
    if (SUCCEEDED(hrInit)) CoUninitialize();
}

bool MonitorOut::renderOnce() {
    IMMDeviceEnumerator* enumr = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    WAVEFORMATEX* fmt = nullptr;
    HANDLE ev = nullptr;
    bool ok = false;

    auto cleanup = [&]() {
        if (client) client->Stop();
        if (render) render->Release();
        if (client) client->Release();
        if (dev) dev->Release();
        if (enumr) enumr->Release();
        if (fmt) CoTaskMemFree(fmt);
        if (ev) CloseHandle(ev);
    };

    do {
        if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr,
                                    CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                    (void**)&enumr))) break;
        if (FAILED(enumr->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) break;
        if (FAILED(dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr,
                                 (void**)&client))) break;
        if (FAILED(client->GetMixFormat(&fmt))) break;

        bool isFloat =
            fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
            (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             !memcmp(&((WAVEFORMATEXTENSIBLE*)fmt)->SubFormat, &kSubtypeFloat,
                     sizeof(GUID)));
        if (!isFloat || fmt->nChannels < 1) break;  // unexpected mix format

        if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                      300000 /*30 ms*/, 0, fmt, nullptr))) break;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (FAILED(client->SetEventHandle(ev))) break;
        UINT32 bufFrames = 0;
        if (FAILED(client->GetBufferSize(&bufFrames))) break;
        if (FAILED(client->GetService(kIID_IAudioRenderClient,
                                      (void**)&render))) break;
        if (FAILED(client->Start())) break;

        const uint32_t outCh = fmt->nChannels;
        const double mixRate = (double)fmt->nSamplesPerSec;
        phase_ = 0.0;
        lastL_ = lastR_ = 0.f;

        ok = true;
        while (running_.load()) {
            if (WaitForSingleObject(ev, 500) != WAIT_OBJECT_0) continue;
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) { ok = false; break; }
            UINT32 want = bufFrames - padding;
            if (!want) continue;
            BYTE* p = nullptr;
            if (FAILED(render->GetBuffer(want, &p))) { ok = false; break; }
            float* out = (float*)p;
            const double ratio = asioRate_.load() / mixRate;  // src per dst frame

            uint64_t head = head_.load(std::memory_order_relaxed);
            uint64_t tail = tail_.load(std::memory_order_acquire);
            uint64_t readable = tail - head;
            // drift control: if the ring backs up, jump ahead to ~50% fill
            if (readable > kRingFrames * 3 / 4) {
                uint64_t drop = readable - kRingFrames / 2;
                head += drop;
                readable -= drop;
            }
            for (UINT32 f = 0; f < want; f++) {
                float L = 0.f, R = 0.f;
                // consume src frames while phase >= 1
                while (phase_ >= 1.0 && readable) {
                    size_t slot = (size_t)(head % kRingFrames) * 2;
                    lastL_ = ring_[slot];
                    lastR_ = ring_[slot + 1];
                    head++; readable--;
                    phase_ -= 1.0;
                }
                if (readable) {
                    size_t slot = (size_t)(head % kRingFrames) * 2;
                    float nl = ring_[slot], nr = ring_[slot + 1];
                    float fr = (float)phase_;
                    L = lastL_ + fr * (nl - lastL_);
                    R = lastR_ + fr * (nr - lastR_);
                    phase_ += ratio;
                }  // else: underrun, emit silence and hold phase
                float* dst = out + (size_t)f * outCh;
                dst[0] = L;
                if (outCh > 1) dst[1] = R;
                for (uint32_t c = 2; c < outCh; c++) dst[c] = 0.f;
            }
            head_.store(head, std::memory_order_release);
            render->ReleaseBuffer(want, 0);
        }
    } while (false);

    cleanup();
    return ok;
}
