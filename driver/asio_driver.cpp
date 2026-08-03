#include "asio_driver.h"

#include <avrt.h>
#include <timeapi.h>
#include <cmath>
#include <cstdio>
#include <cstring>

const CLSID CLSID_XUsbSimAsio =
    {0x7a5c3e10, 0x9b4d, 0x4c8f, {0xa1, 0xe2, 0xd3, 0x0f, 0x5c, 0x6b, 0x7a, 0x91}};

extern std::atomic<long> g_objCount;  // com_glue.cpp

static const char* kDriverName = "X-USB Simulator";
static const wchar_t* kRegKey = L"Software\\X-USB Simulator";

// ---------------------------------------------------------------------------

XUsbSimDriver::XUsbSimDriver() { g_objCount++; }

XUsbSimDriver::~XUsbSimDriver() {
    stopClock();
    monitor_.stop();
    if (controlRunning_.load()) {
        controlRunning_.store(false);
        if (controlThread_.joinable()) controlThread_.join();
    }
    session_.unload();
    if (shm_) UnmapViewOfFile(shm_);
    if (shmFile_) CloseHandle(shmFile_);
    g_objCount--;
}

HRESULT STDMETHODCALLTYPE XUsbSimDriver::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    // ASIO hosts request the driver's own CLSID as the interface id
    if (riid == IID_IUnknown || riid == CLSID_XUsbSimAsio) {
        *ppv = this;
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE XUsbSimDriver::AddRef() { return ++refCount_; }

ULONG STDMETHODCALLTYPE XUsbSimDriver::Release() {
    ULONG n = --refCount_;
    if (n == 0) delete this;
    return n;
}

// --- lifecycle --------------------------------------------------------------

ASIOBool XUsbSimDriver::init(void* /*sysHandle*/) {
    ensureControlThread();
    return ASIOTrue;
}

void XUsbSimDriver::getDriverName(char* name) {
    strcpy(name, kDriverName);
}

long XUsbSimDriver::getDriverVersion() { return 1; }

void XUsbSimDriver::getErrorMessage(char* string) {
    strcpy(string, "X-USB Simulator: no error");
}

// --- capabilities -----------------------------------------------------------

ASIOError XUsbSimDriver::getChannels(long* in, long* out) {
    if (in) *in = kNumInputs;
    if (out) *out = kNumOutputs;
    return ASE_OK;
}

ASIOError XUsbSimDriver::getLatencies(long* in, long* out) {
    long b = bufferFrames_ ? bufferFrames_ : 256;
    if (in) *in = b;
    if (out) *out = b;
    return ASE_OK;
}

ASIOError XUsbSimDriver::getBufferSize(long* minSize, long* maxSize,
                                       long* preferredSize, long* granularity) {
    if (minSize) *minSize = 64;
    if (maxSize) *maxSize = 2048;
    if (preferredSize) *preferredSize = 256;
    if (granularity) *granularity = -1;  // powers of two
    return ASE_OK;
}

ASIOError XUsbSimDriver::canSampleRate(ASIOSampleRate rate) {
    return (rate == 44100.0 || rate == 48000.0 || rate == 88200.0 ||
            rate == 96000.0)
               ? ASE_OK
               : ASE_NoClock;
}

ASIOError XUsbSimDriver::getSampleRate(ASIOSampleRate* rate) {
    if (!rate) return ASE_InvalidParameter;
    *rate = sampleRate_;
    return ASE_OK;
}

ASIOError XUsbSimDriver::setSampleRate(ASIOSampleRate rate) {
    if (canSampleRate(rate) != ASE_OK) return ASE_NoClock;
    if (rate == sampleRate_) return ASE_OK;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        sampleRate_ = rate;
    }
    {
        std::lock_guard<std::mutex> lk(sessionOpMu_);
        session_.setDriverRate(rate);
    }
    if (buffersCreated_ && callbacks_.sampleRateDidChange)
        callbacks_.sampleRateDidChange(rate);
    return ASE_OK;
}

ASIOError XUsbSimDriver::getClockSources(ASIOClockSource* clocks, long* num) {
    if (!clocks || !num || *num < 1) return ASE_InvalidParameter;
    clocks[0].index = 0;
    clocks[0].associatedChannel = -1;
    clocks[0].associatedGroup = -1;
    clocks[0].isCurrentSource = ASIOTrue;
    strcpy(clocks[0].name, "Internal");
    *num = 1;
    return ASE_OK;
}

ASIOError XUsbSimDriver::setClockSource(long reference) {
    return reference == 0 ? ASE_OK : ASE_InvalidParameter;
}

ASIOError XUsbSimDriver::getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) {
    uint64_t pos = samplePos_.load();
    if (sPos) {
        sPos->hi = (unsigned long)(pos >> 32);
        sPos->lo = (unsigned long)(pos & 0xffffffffu);
    }
    if (tStamp) {
        LARGE_INTEGER f, c;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&c);
        uint64_t ns = (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
        tStamp->hi = (unsigned long)(ns >> 32);
        tStamp->lo = (unsigned long)(ns & 0xffffffffu);
    }
    return ASE_OK;
}

ASIOError XUsbSimDriver::getChannelInfo(ASIOChannelInfo* info) {
    if (!info) return ASE_InvalidParameter;
    long n = info->isInput ? kNumInputs : kNumOutputs;
    if (info->channel < 0 || info->channel >= n) return ASE_InvalidParameter;
    info->type = ASIOSTInt32LSB;
    info->channelGroup = 0;
    info->isActive = buffersCreated_ &&
                     (info->isInput ? inputActive_[info->channel]
                                    : outputActive_[info->channel])
                         ? ASIOTrue
                         : ASIOFalse;
    if (info->isInput) {
        const char* nm = session_.isLoaded() ? session_.channelName(info->channel) : "";
        if (nm && nm[0])
            snprintf(info->name, 32, "%.31s", nm);
        else
            snprintf(info->name, 32, "In %02ld", info->channel + 1);
    } else {
        if (info->channel == 0)      snprintf(info->name, 32, "Out 01 (Monitor L)");
        else if (info->channel == 1) snprintf(info->name, 32, "Out 02 (Monitor R)");
        else                         snprintf(info->name, 32, "Out %02ld", info->channel + 1);
    }
    return ASE_OK;
}

// --- buffers ----------------------------------------------------------------

ASIOError XUsbSimDriver::createBuffers(ASIOBufferInfo* bufferInfos, long numChannels,
                                       long bufferSize, ASIOCallbacks* callbacks) {
    if (!bufferInfos || !callbacks || numChannels <= 0) return ASE_InvalidParameter;
    if (bufferSize < 64 || bufferSize > 2048 ||
        (bufferSize & (bufferSize - 1)) != 0)
        return ASE_InvalidMode;

    std::lock_guard<std::mutex> lk(stateMu_);
    if (clockRunning_.load()) return ASE_InvalidMode;

    chans_.clear();
    chans_.resize(numChannels);
    memset(inputActive_, 0, sizeof(inputActive_));
    memset(outputActive_, 0, sizeof(outputActive_));

    for (long i = 0; i < numChannels; i++) {
        ASIOBufferInfo& bi = bufferInfos[i];
        long lim = bi.isInput ? kNumInputs : kNumOutputs;
        if (bi.channelNum < 0 || bi.channelNum >= lim) {
            chans_.clear();
            return ASE_InvalidParameter;
        }
        ChannelBuf& cb = chans_[i];
        cb.isInput = bi.isInput == ASIOTrue;
        cb.channel = bi.channelNum;
        cb.half[0].assign(bufferSize, 0);
        cb.half[1].assign(bufferSize, 0);
        bi.buffers[0] = cb.half[0].data();
        bi.buffers[1] = cb.half[1].data();
        (cb.isInput ? inputActive_ : outputActive_)[cb.channel] = true;
    }

    bufferFrames_ = bufferSize;
    callbacks_ = *callbacks;
    useTimeInfo_ = callbacks_.asioMessage &&
                   callbacks_.asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1;
    renderBuf_.assign((size_t)bufferSize * Session::kMaxChannels, 0.f);
    monBuf_.assign((size_t)bufferSize * 2, 0.f);
    buffersCreated_ = true;
    return ASE_OK;
}

ASIOError XUsbSimDriver::disposeBuffers() {
    std::lock_guard<std::mutex> lk(stateMu_);
    if (clockRunning_.load()) stopClock();
    chans_.clear();
    memset(inputActive_, 0, sizeof(inputActive_));
    memset(outputActive_, 0, sizeof(outputActive_));
    buffersCreated_ = false;
    return ASE_OK;
}

// --- engine -----------------------------------------------------------------

ASIOError XUsbSimDriver::start() {
    std::lock_guard<std::mutex> lk(stateMu_);
    if (!buffersCreated_) return ASE_InvalidMode;
    if (clockRunning_.load()) return ASE_OK;
    samplePos_.store(0);
    monitor_.start(sampleRate_);
    clockRunning_.store(true);
    clockThread_ = std::thread([this] { clockLoop(); });
    if (shm_ && shm_->autoPlay && session_.isLoaded()) session_.play();
    return ASE_OK;
}

ASIOError XUsbSimDriver::stop() {
    std::lock_guard<std::mutex> lk(stateMu_);
    stopClock();
    monitor_.stop();
    return ASE_OK;
}

void XUsbSimDriver::stopClock() {
    if (!clockRunning_.load()) return;
    clockRunning_.store(false);
    if (clockThread_.joinable()) clockThread_.join();
}

void XUsbSimDriver::clockLoop() {
    timeBeginPeriod(1);
    DWORD taskIdx = 0;
    HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);

    LARGE_INTEGER qf, qc;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&qc);
    const double ticksPerBuf = (double)bufferFrames_ * (double)qf.QuadPart / sampleRate_;
    double next = (double)qc.QuadPart + ticksPerBuf;
    const long frames = bufferFrames_;
    int idx = 0;

    while (clockRunning_.load()) {
        // 1) pull session audio and fill the host's input buffers
        session_.render(renderBuf_.data(), (uint32_t)frames);
        for (int c = 0; c < kNumInputs; c++) {
            float pk = peaks_[c] * 0.85f;  // decay
            const float* src = renderBuf_.data() + c;
            for (long f = 0; f < frames; f++) {
                float a = fabsf(src[(size_t)f * Session::kMaxChannels]);
                if (std::isfinite(a) && a > pk) pk = a;
            }
            peaks_[c] = pk;
        }
        for (auto& cb : chans_) {
            if (!cb.isInput) continue;
            int32_t* dst = cb.half[idx].data();
            const float* src = renderBuf_.data() + cb.channel;
            for (long f = 0; f < frames; f++) {
                float v = src[(size_t)f * Session::kMaxChannels];
                // NaN/Inf from a crafted float file must not reach the cast
                if (!std::isfinite(v)) v = 0.f;
                else if (v > 1.f) v = 1.f;
                else if (v < -1.f) v = -1.f;
                dst[f] = (int32_t)(v * 2147483520.f);
            }
        }

        // 2) hand the cycle to the host
        if (useTimeInfo_ && callbacks_.bufferSwitchTimeInfo) {
            ASIOTime t{};
            uint64_t pos = samplePos_.load();
            t.timeInfo.samplePosition.hi = (unsigned long)(pos >> 32);
            t.timeInfo.samplePosition.lo = (unsigned long)(pos & 0xffffffffu);
            LARGE_INTEGER c2;
            QueryPerformanceCounter(&c2);
            uint64_t ns = (uint64_t)((double)c2.QuadPart * 1e9 / (double)qf.QuadPart);
            t.timeInfo.systemTime.hi = (unsigned long)(ns >> 32);
            t.timeInfo.systemTime.lo = (unsigned long)(ns & 0xffffffffu);
            t.timeInfo.sampleRate = sampleRate_;
            t.timeInfo.speed = 1.0;
            t.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
            callbacks_.bufferSwitchTimeInfo(&t, idx, ASIOTrue);
        } else if (callbacks_.bufferSwitch) {
            callbacks_.bufferSwitch(idx, ASIOTrue);
        }

        // 3) host has now written its outputs for this half: monitor 1-2
        {
            const int32_t* L = nullptr; const int32_t* R = nullptr;
            for (auto& cb : chans_) {
                if (cb.isInput) continue;
                if (cb.channel == 0) L = cb.half[idx].data();
                if (cb.channel == 1) R = cb.half[idx].data();
            }
            const float inv = 1.0f / 2147483648.0f;
            for (long f = 0; f < frames; f++) {
                monBuf_[(size_t)f * 2] = L ? (float)L[f] * inv : 0.f;
                monBuf_[(size_t)f * 2 + 1] = R ? (float)R[f] * inv : 0.f;
            }
            monitor_.push(monBuf_.data(), (uint32_t)frames);
        }

        samplePos_.fetch_add((uint64_t)frames);
        idx ^= 1;

        // 4) publish fast-changing status
        if (shm_) {
            shm_->heartbeat++;
            shm_->playheadSeconds = session_.playheadSeconds();
            shm_->playState = session_.playState();
            for (int c = 0; c < kNumInputs; c++) shm_->peaks[c] = peaks_[c];
        }

        // 5) wait until the next buffer boundary
        next += ticksPerBuf;
        QueryPerformanceCounter(&qc);
        double now = (double)qc.QuadPart;
        if (next > now) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((next - now) * 1e7 / (double)qf.QuadPart);
            if (due.QuadPart < 0 &&
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, 1000);
        } else if (now - next > (double)qf.QuadPart / 4.0) {
            next = now;  // >250 ms stall (debugger?): resync instead of bursting
        }
    }

    if (timer) CloseHandle(timer);
    if (avrt) AvRevertMmThreadCharacteristics(avrt);
    timeEndPeriod(1);
}

// --- misc ASIO --------------------------------------------------------------

ASIOError XUsbSimDriver::controlPanel() {
    MessageBoxW(nullptr,
                L"X-USB Simulator virtual ASIO driver.\n\n"
                L"32 inputs are fed by the session loaded in the control app\n"
                L"(control\\xusb_sim_control.py). Outputs 1-2 are monitored on\n"
                L"the default Windows playback device.",
                L"X-USB Simulator", MB_OK | MB_ICONINFORMATION);
    return ASE_OK;
}

ASIOError XUsbSimDriver::future(long /*selector*/, void* /*opt*/) {
    return ASE_NotPresent;
}

ASIOError XUsbSimDriver::outputReady() { return ASE_NotPresent; }

// --- control surface --------------------------------------------------------

void XUsbSimDriver::ensureControlThread() {
    if (controlRunning_.load()) return;
    if (!shmFile_) {
        shmFile_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr,
                                      PAGE_READWRITE, 0, sizeof(XUsbSimShm),
                                      XUSB_SHM_NAME);
        if (!shmFile_) return;
        shm_ = (XUsbSimShm*)MapViewOfFile(shmFile_, FILE_MAP_ALL_ACCESS, 0, 0,
                                          sizeof(XUsbSimShm));
        if (!shm_) { CloseHandle(shmFile_); shmFile_ = nullptr; return; }
        shm_->magic = XUSB_SHM_MAGIC;
        shm_->version = XUSB_SHM_VERSION;
        shm_->cmdAck = shm_->cmdSeq;  // discard commands queued before we existed
        shm_->sampleRate = sampleRate_;
    }
    controlRunning_.store(true);
    controlThread_ = std::thread([this] { controlLoop(); });
}

void XUsbSimDriver::doLoad(const std::string& path) {
    std::string err;
    bool ok = session_.load(path, sampleRate_, err);
    if (!shm_) return;
    if (ok) {
        shm_->warningFlags = (session_.isResampling() ? XUSB_WARN_RESAMPLING : 0);
        snprintf(shm_->loadError, sizeof(shm_->loadError), "%s", err.c_str());
        lastLoadedPath_ = path;
        publishNames();
        HKEY k;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0,
                            KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
            RegSetValueExA(k, "LastSession", 0, REG_SZ, (const BYTE*)path.c_str(),
                           (DWORD)path.size() + 1);
            RegCloseKey(k);
        }
    } else {
        shm_->warningFlags |= XUSB_WARN_LOAD_ERROR;
        snprintf(shm_->loadError, sizeof(shm_->loadError), "%s", err.c_str());
    }
}

void XUsbSimDriver::publishNames() {
    if (!shm_) return;
    for (int c = 0; c < kNumInputs; c++) {
        const char* nm = session_.channelName(c);
        snprintf(shm_->channelNames[c], 64, "%s", nm ? nm : "");
    }
}

void XUsbSimDriver::controlLoop() {
    // restore last session so channel names/audio are ready when the DAW opens
    {
        HKEY k;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_QUERY_VALUE, &k) ==
            ERROR_SUCCESS) {
            char buf[1024] = {};
            DWORD sz = sizeof(buf) - 1, type = 0;
            if (RegQueryValueExA(k, "LastSession", nullptr, &type, (BYTE*)buf,
                                 &sz) == ERROR_SUCCESS && type == REG_SZ && buf[0]) {
                DWORD attr = GetFileAttributesA(buf);
                if (attr != INVALID_FILE_ATTRIBUTES) {
                    std::lock_guard<std::mutex> lk(sessionOpMu_);
                    doLoad(buf);
                }
            }
            RegCloseKey(k);
        }
    }

    while (controlRunning_.load()) {
        if (shm_) {
            if (shm_->cmdSeq != shm_->cmdAck) {
                uint32_t cmd = shm_->command;
                char path[1024];
                memcpy(path, shm_->manifestPath, sizeof(path));
                path[1023] = 0;
                double seekS = shm_->seekSeconds;
                shm_->cmdAck = shm_->cmdSeq;  // ack first: load can take a while
                std::lock_guard<std::mutex> lk(sessionOpMu_);
                switch (cmd) {
                    case XUSB_CMD_LOAD:  if (path[0]) doLoad(path); break;
                    case XUSB_CMD_PLAY:  session_.play(); break;
                    case XUSB_CMD_STOP:  session_.stop(); break;
                    case XUSB_CMD_PAUSE: session_.pause(); break;
                    case XUSB_CMD_SEEK:  session_.seekSeconds(seekS); break;
                    case XUSB_CMD_UNLOAD:
                        session_.unload();
                        publishNames();
                        break;
                    default: break;  // unknown commands are ignored
                }
            }
            session_.setLoop(shm_->loopEnabled != 0, shm_->loopA, shm_->loopB);
            shm_->heartbeat++;
            shm_->engineRunning = clockRunning_.load() ? 1 : 0;
            shm_->sessionLoaded = session_.isLoaded() ? 1 : 0;
            shm_->sessionChannels = session_.channelCount();
            shm_->sampleRate = sampleRate_;
            shm_->sessionLenSeconds = session_.lengthSeconds();
            if (!clockRunning_.load()) {
                shm_->playState = session_.playState();
                shm_->playheadSeconds = session_.playheadSeconds();
            }
        }
        Sleep(50);
    }
}
