// Headless ASIO host used to exercise the X-USB Simulator driver WITHOUT
// registering it and without risking a DAW crash. Loads the DLL directly,
// drives a full init/createBuffers/start cycle, optionally loads+plays a
// session through the shared-memory control surface, and captures the 32
// inputs to WAV files for verification.
//
//   asio_host_test.exe --dll build\x_usb_sim_asio.dll [--seconds 5]
//       [--rate 48000] [--buffer 256] [--session <folder|file|manifest>]
//       [--outdir capture] [--no-timeinfo]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <unknwn.h>

#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"
#include "shm_protocol.h"

#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const CLSID kClsid =
    {0x7a5c3e10, 0x9b4d, 0x4c8f, {0xa1, 0xe2, 0xd3, 0x0f, 0x5c, 0x6b, 0x7a, 0x91}};

static constexpr int kIn = 32, kOut = 2;

static ASIOBufferInfo g_infos[kIn + kOut];
static long g_frames = 0;
static std::vector<std::vector<int32_t>> g_capture(kIn);
static volatile long g_switchCount = 0;
static std::vector<double> g_switchTimes;
static LARGE_INTEGER g_qpf;
static bool g_useTimeInfo = true;

static void onSwitchCommon(long index) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_switchTimes.push_back((double)now.QuadPart / (double)g_qpf.QuadPart);
    for (int c = 0; c < kIn; c++) {
        const int32_t* src = (const int32_t*)g_infos[c].buffers[index];
        g_capture[c].insert(g_capture[c].end(), src, src + g_frames);
    }
    // write a ramp into the outputs so the monitor path has data to chew on
    for (int c = 0; c < kOut; c++) {
        int32_t* dst = (int32_t*)g_infos[kIn + c].buffers[index];
        for (long f = 0; f < g_frames; f++) dst[f] = (int32_t)(f * 1000);
    }
    InterlockedIncrement(&g_switchCount);
}

static void bufferSwitch(long index, ASIOBool) { onSwitchCommon(index); }

static ASIOTime* bufferSwitchTimeInfo(ASIOTime* t, long index, ASIOBool) {
    onSwitchCommon(index);
    return t;
}

static void sampleRateDidChange(ASIOSampleRate rate) {
    printf("  callback: sampleRateDidChange(%.0f)\n", rate);
}

static long asioMessage(long selector, long value, void*, double*) {
    switch (selector) {
        case kAsioSelectorSupported:
            return (value == kAsioEngineVersion || value == kAsioSupportsTimeInfo) ? 1 : 0;
        case kAsioEngineVersion: return 2;
        case kAsioSupportsTimeInfo: return g_useTimeInfo ? 1 : 0;
        default: return 0;
    }
}

static bool sendCommand(XUsbSimShm* shm, uint32_t cmd, const char* path,
                        double seek, int timeoutMs) {
    if (path) {
        strncpy(shm->manifestPath, path, sizeof(shm->manifestPath) - 1);
        shm->manifestPath[sizeof(shm->manifestPath) - 1] = 0;
    }
    shm->seekSeconds = seek;
    shm->command = cmd;
    shm->cmdSeq++;
    for (int i = 0; i < timeoutMs / 10; i++) {
        if (shm->cmdAck == shm->cmdSeq) return true;
        Sleep(10);
    }
    return false;
}

int main(int argc, char** argv) {
    std::string dllPath = "build\\x_usb_sim_asio.dll";
    std::string session, outdir = "capture";
    double rate = 48000.0;
    long bufFrames = 256;
    int seconds = 5;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--dll") dllPath = next();
        else if (a == "--session") session = next();
        else if (a == "--outdir") outdir = next();
        else if (a == "--seconds") seconds = atoi(next());
        else if (a == "--rate") rate = atof(next());
        else if (a == "--buffer") bufFrames = atol(next());
        else if (a == "--no-timeinfo") g_useTimeInfo = false;
    }
    QueryPerformanceFrequency(&g_qpf);

    printf("loading %s\n", dllPath.c_str());
    HMODULE mod = LoadLibraryA(dllPath.c_str());
    if (!mod) { printf("FAIL: LoadLibrary (%lu)\n", GetLastError()); return 2; }
    auto getObj = (HRESULT(WINAPI*)(REFCLSID, REFIID, void**))
        GetProcAddress(mod, "DllGetClassObject");
    if (!getObj) { printf("FAIL: no DllGetClassObject\n"); return 2; }

    IClassFactory* factory = nullptr;
    if (FAILED(getObj(kClsid, IID_IClassFactory, (void**)&factory))) {
        printf("FAIL: DllGetClassObject\n"); return 2;
    }
    IASIO* asio = nullptr;
    // ASIO convention: the driver CLSID doubles as the interface id
    if (FAILED(factory->CreateInstance(nullptr, kClsid, (void**)&asio))) {
        printf("FAIL: CreateInstance\n"); return 2;
    }
    factory->Release();

    if (!asio->init(nullptr)) { printf("FAIL: init\n"); return 2; }
    char name[64] = {};
    asio->getDriverName(name);
    long nin = 0, nout = 0;
    asio->getChannels(&nin, &nout);
    long mn, mx, pref, gran;
    asio->getBufferSize(&mn, &mx, &pref, &gran);
    printf("driver: '%s' v%ld  channels %ld in / %ld out  buffers %ld..%ld pref %ld\n",
           name, asio->getDriverVersion(), nin, nout, mn, mx, pref);
    if (nin != 32) { printf("FAIL: expected 32 inputs\n"); return 1; }

    if (asio->setSampleRate(rate) != ASE_OK) { printf("FAIL: setSampleRate\n"); return 1; }
    ASIOSampleRate got = 0;
    asio->getSampleRate(&got);
    printf("sample rate: %.0f\n", got);

    for (int c = 0; c < kIn; c++) {
        g_infos[c].isInput = ASIOTrue;
        g_infos[c].channelNum = c;
    }
    for (int c = 0; c < kOut; c++) {
        g_infos[kIn + c].isInput = ASIOFalse;
        g_infos[kIn + c].channelNum = c;
    }
    ASIOCallbacks cb{bufferSwitch, sampleRateDidChange, asioMessage,
                     bufferSwitchTimeInfo};
    if (asio->createBuffers(g_infos, kIn + kOut, bufFrames, &cb) != ASE_OK) {
        printf("FAIL: createBuffers\n"); return 1;
    }
    g_frames = bufFrames;
    for (auto& v : g_capture) {
        v.clear();
        v.reserve((size_t)(rate * seconds * 1.2));
    }
    g_switchTimes.reserve((size_t)(rate * seconds / bufFrames * 1.2));

    // session load via the shared-memory control surface
    XUsbSimShm* shm = nullptr;
    HANDLE shmH = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, XUSB_SHM_NAME);
    if (shmH)
        shm = (XUsbSimShm*)MapViewOfFile(shmH, FILE_MAP_ALL_ACCESS, 0, 0,
                                         sizeof(XUsbSimShm));
    if (!session.empty()) {
        if (!shm) { printf("FAIL: no shared memory surface\n"); return 1; }
        printf("loading session: %s\n", session.c_str());
        if (!sendCommand(shm, XUSB_CMD_LOAD, session.c_str(), 0, 60000)) {
            printf("FAIL: load command timeout\n"); return 1;
        }
        for (int i = 0; i < 1000; i++) {  // up to 10 s for status to publish
            if (shm->sessionLoaded ||
                (shm->warningFlags & XUSB_WARN_LOAD_ERROR)) break;
            Sleep(10);
        }
        if (!shm->sessionLoaded) {
            printf("FAIL: session did not load: %s\n", shm->loadError);
            return 1;
        }
        printf("session: %u channels, %.2f s%s\n", shm->sessionChannels,
               shm->sessionLenSeconds,
               (shm->warningFlags & XUSB_WARN_RESAMPLING) ? "  [resampling]" : "");
        for (int c = 0; c < 8; c++) {
            ASIOChannelInfo ci{};
            ci.channel = c;
            ci.isInput = ASIOTrue;
            asio->getChannelInfo(&ci);
            printf("  ch %02d: '%s'\n", c + 1, ci.name);
        }
        sendCommand(shm, XUSB_CMD_PLAY, nullptr, 0, 2000);
    }

    printf("starting engine for %d s...\n", seconds);
    if (asio->start() != ASE_OK) { printf("FAIL: start\n"); return 1; }
    Sleep(seconds * 1000);
    asio->stop();
    long switches = g_switchCount;
    if (shm && !session.empty()) sendCommand(shm, XUSB_CMD_STOP, nullptr, 0, 2000);
    asio->disposeBuffers();
    asio->Release();

    // timing stats
    double expected = rate * seconds / bufFrames;
    double minP = 1e9, maxP = 0, sum = 0;
    for (size_t i = 1; i < g_switchTimes.size(); i++) {
        double p = (g_switchTimes[i] - g_switchTimes[i - 1]) * 1000.0;
        minP = std::fmin(minP, p);
        maxP = std::fmax(maxP, p);
        sum += p;
    }
    double avgP = g_switchTimes.size() > 1 ? sum / (double)(g_switchTimes.size() - 1) : 0;
    double idealP = bufFrames / rate * 1000.0;
    printf("bufferSwitch: %ld calls (expected ~%.0f)  period avg %.3f ms "
           "(ideal %.3f) min %.3f max %.3f\n",
           switches, expected, avgP, idealP, minP, maxP);

    // dump capture
    CreateDirectoryA(outdir.c_str(), nullptr);
    for (int c = 0; c < kIn; c++) {
        char path[512];
        snprintf(path, sizeof(path), "%s\\cap_%02d.wav", outdir.c_str(), c + 1);
        drwav_data_format fmt{};
        fmt.container = drwav_container_riff;
        fmt.format = DR_WAVE_FORMAT_PCM;
        fmt.channels = 1;
        fmt.sampleRate = (drwav_uint32)rate;
        fmt.bitsPerSample = 32;
        drwav w;
        if (drwav_init_file_write(&w, path, &fmt, nullptr)) {
            drwav_write_pcm_frames(&w, g_capture[c].size(), g_capture[c].data());
            drwav_uninit(&w);
        }
    }
    printf("capture written to %s\\cap_NN.wav\n", outdir.c_str());

    if (shm) UnmapViewOfFile(shm);
    if (shmH) CloseHandle(shmH);

    bool pass = switches > expected * 0.95 && switches < expected * 1.05;
    printf(pass ? "PASS\n" : "FAIL: switch count out of tolerance\n");
    return pass ? 0 : 1;
}
