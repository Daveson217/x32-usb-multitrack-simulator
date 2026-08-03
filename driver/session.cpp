#include "session.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>

#include "dr_wav.h"
#include "dr_flac.h"
#include "dr_mp3.h"

namespace {

constexpr uint32_t kRingFrames  = 32768;  // ~0.68 s @ 48k, per 32-ch frame
constexpr uint32_t kBlockFrames = 1024;

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

std::string baseName(const std::string& path) {
    size_t p = path.find_last_of("\\/");
    std::string b = (p == std::string::npos) ? path : path.substr(p + 1);
    size_t d = b.find_last_of('.');
    if (d != std::string::npos && d > 0) b = b.substr(0, d);
    return b;
}

std::string extLower(const std::wstring& path) {
    size_t d = path.find_last_of(L'.');
    if (d == std::wstring::npos) return {};
    std::string e;
    for (size_t i = d + 1; i < path.size(); i++)
        e.push_back((char)std::tolower((int)path[i] & 0x7f));
    return e;
}

// natural sort: digit runs compare numerically, rest case-insensitive
bool naturalLess(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        wchar_t ca = a[i], cb = b[j];
        if (iswdigit(ca) && iswdigit(cb)) {
            size_t i0 = i, j0 = j;
            while (i < a.size() && iswdigit(a[i])) i++;
            while (j < b.size() && iswdigit(b[j])) j++;
            // strip leading zeros
            size_t ia = i0, jb = j0;
            while (ia < i - 1 && a[ia] == L'0') ia++;
            while (jb < j - 1 && b[jb] == L'0') jb++;
            size_t la = i - ia, lb = j - jb;
            if (la != lb) return la < lb;
            int c = wcsncmp(a.c_str() + ia, b.c_str() + jb, la);
            if (c != 0) return c < 0;
        } else {
            wchar_t la = towlower(ca), lb = towlower(cb);
            if (la != lb) return la < lb;
            i++; j++;
        }
    }
    return (a.size() - i) < (b.size() - j);
}

}  // namespace

// ---------------------------------------------------------------------------

struct SessionSource {
    enum Type { WAV, FLAC, MP3 } type = WAV;
    drwav wav{};
    drflac* flac = nullptr;
    drmp3 mp3{};
    bool openOk = false;

    uint32_t srcChannels = 0, srcRate = 0;
    uint64_t srcTotalFrames = 0;
    int dstStart = 0, dstCount = 0;
    double ratio = 1.0;    // src frames per driver frame
    double phase = 0.0;    // fractional src offset from `last`
    bool ended = false;
    std::vector<float> last;     // previous src frame (srcChannels)
    std::vector<float> scratch;
    std::string displayName;

    ~SessionSource() { close(); }

    bool open(const std::wstring& path) {
        std::string ext = extLower(path);
        if (ext == "wav" || ext == "w64" || ext == "rf64") {
            if (!drwav_init_file_w(&wav, path.c_str(), nullptr)) return false;
            type = WAV;
            srcChannels = wav.channels;
            srcRate = wav.sampleRate;
            srcTotalFrames = wav.totalPCMFrameCount;
        } else if (ext == "flac") {
            flac = drflac_open_file_w(path.c_str(), nullptr);
            if (!flac) return false;
            type = FLAC;
            srcChannels = flac->channels;
            srcRate = flac->sampleRate;
            srcTotalFrames = flac->totalPCMFrameCount;
        } else if (ext == "mp3") {
            if (!drmp3_init_file_w(&mp3, path.c_str(), nullptr)) return false;
            type = MP3;
            srcChannels = mp3.channels;
            srcRate = mp3.sampleRate;
            srcTotalFrames = drmp3_get_pcm_frame_count(&mp3);  // full scan
            drmp3_seek_to_pcm_frame(&mp3, 0);
        } else {
            return false;
        }
        openOk = true;
        if (srcChannels == 0 || srcRate == 0) { close(); return false; }
        last.assign(srcChannels, 0.f);
        return true;
    }

    void close() {
        if (!openOk) return;
        switch (type) {
            case WAV:  drwav_uninit(&wav); break;
            case FLAC: drflac_close(flac); flac = nullptr; break;
            case MP3:  drmp3_uninit(&mp3); break;
        }
        openOk = false;
    }

    uint64_t readFrames(float* out, uint64_t n) {
        if (ended || n == 0) return 0;
        uint64_t got = 0;
        switch (type) {
            case WAV:  got = drwav_read_pcm_frames_f32(&wav, n, out); break;
            case FLAC: got = drflac_read_pcm_frames_f32(flac, n, out); break;
            case MP3:  got = drmp3_read_pcm_frames_f32(&mp3, n, out); break;
        }
        if (got < n) ended = true;
        return got;
    }

    bool seekToDriverFrame(uint64_t driverFrame) {
        double srcPos = (double)driverFrame * ratio;
        uint64_t ip = (uint64_t)srcPos;
        phase = srcPos - (double)ip;
        std::fill(last.begin(), last.end(), 0.f);
        if (ip >= srcTotalFrames) { ended = true; return true; }
        ended = false;
        drmp3_bool32 ok = DRMP3_TRUE;
        switch (type) {
            case WAV:  ok = drwav_seek_to_pcm_frame(&wav, ip); break;
            case FLAC: ok = drflac_seek_to_pcm_frame(flac, ip); break;
            case MP3:  ok = drmp3_seek_to_pcm_frame(&mp3, ip); break;
        }
        if (!ok) ended = true;
        return ok != 0;
    }

    // Mix this source's channels into 32-ch interleaved dst (dst is pre-zeroed).
    void produce(float* dst, uint32_t frames) {
        if (dstCount <= 0) return;
        const uint32_t sc = srcChannels;
        if (ratio == 1.0) {
            scratch.resize((size_t)frames * sc);
            uint64_t got = readFrames(scratch.data(), frames);
            std::memset(scratch.data() + got * sc, 0,
                        (size_t)(frames - got) * sc * sizeof(float));
            for (uint32_t f = 0; f < frames; f++)
                for (int c = 0; c < dstCount; c++)
                    dst[(size_t)f * Session::kMaxChannels + dstStart + c] =
                        scratch[(size_t)f * sc + c];
            return;
        }
        // linear-interp resample: consume nSrc new frames, interpolate between
        // virtual frames v[0]=last, v[1..nSrc]=scratch
        double endPos = phase + (double)frames * ratio;
        uint64_t nSrc = (uint64_t)endPos;
        scratch.resize((size_t)(nSrc + 1) * sc);
        uint64_t got = readFrames(scratch.data(), nSrc);
        std::memset(scratch.data() + got * sc, 0,
                    (size_t)(nSrc - got) * sc * sizeof(float));
        auto v = [&](uint64_t i, uint32_t c) -> float {
            if (i == 0) return last[c];
            if (i > nSrc) i = nSrc;                    // rare edge, clamp
            return i == 0 ? last[c] : scratch[(size_t)(i - 1) * sc + c];
        };
        for (uint32_t f = 0; f < frames; f++) {
            double p = phase + (double)f * ratio;
            uint64_t i = (uint64_t)p;
            float frac = (float)(p - (double)i);
            for (int c = 0; c < dstCount; c++) {
                float s0 = v(i, c), s1 = v(i + 1, c);
                dst[(size_t)f * Session::kMaxChannels + dstStart + c] =
                    s0 + frac * (s1 - s0);
            }
        }
        for (uint32_t c = 0; c < sc; c++) last[c] = v(nSrc, c);
        phase = endPos - (double)nSrc;
    }
};

// ---------------------------------------------------------------------------

Session::Session() {
    InitializeCriticalSection(&ringLock_);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

Session::~Session() {
    unload();
    if (wakeEvent_) CloseHandle(wakeEvent_);
    DeleteCriticalSection(&ringLock_);
}

double Session::lengthSeconds() const {
    return driverRate_ > 0 ? (double)lengthFrames_ / driverRate_ : 0.0;
}

double Session::playheadSeconds() const {
    uint64_t pos = producerPos_.load();
    uint64_t readable = ringTail_.load() - ringHead_.load();
    uint64_t ahead = readable > pos ? pos : readable;
    return driverRate_ > 0 ? (double)(pos - ahead) / driverRate_ : 0.0;
}

const char* Session::channelName(uint32_t ch) const {
    return (ch < kMaxChannels) ? names_[ch] : "";
}

// --- loading ---------------------------------------------------------------

static bool isDirectory(const std::wstring& w) {
    DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool Session::load(const std::string& pathUtf8, double driverRate, std::string& err) {
    unload();
    driverRate_ = driverRate;

    // chan >= 0: explicit destination; -1: '*' map all from ch 1; -2: sequential
    struct Entry { int chan; std::wstring path; };
    std::vector<Entry> entries;

    std::wstring wpath = utf8ToWide(pathUtf8);
    if (wpath.empty()) { err = "empty path"; return false; }

    if (isDirectory(wpath)) {
        // scan folder for audio files, natural sort
        std::vector<std::wstring> files;
        for (const wchar_t* pat : {L"\\*.wav", L"\\*.flac", L"\\*.mp3",
                                   L"\\*.w64", L"\\*.rf64"}) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((wpath + pat).c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    files.push_back(fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        if (files.empty()) { err = "no audio files (.wav/.flac/.mp3) in folder"; return false; }
        std::sort(files.begin(), files.end(), naturalLess);
        for (auto& f : files) entries.push_back({-2, wpath + L"\\" + f});
    } else {
        std::string ext = extLower(wpath);
        if (ext == "wav" || ext == "flac" || ext == "mp3" || ext == "w64" || ext == "rf64") {
            entries.push_back({-1, wpath});  // single file, map all channels
        } else {
            // manifest file: lines "chan|path" or "*|path", utf-8
            HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) { err = "cannot open: " + pathUtf8; return false; }
            DWORD sz = GetFileSize(h, nullptr);
            if (sz == INVALID_FILE_SIZE || sz > (1u << 20)) {
                CloseHandle(h);
                err = "manifest too large (max 1 MB)";
                return false;
            }
            std::string text(sz, '\0');
            DWORD rd = 0;
            ReadFile(h, &text[0], sz, &rd, nullptr);
            CloseHandle(h);
            text.resize(rd);
            size_t pos = 0;
            std::wstring dir = wpath.substr(0, wpath.find_last_of(L"\\/") + 1);
            while (pos < text.size()) {
                size_t eol = text.find('\n', pos);
                std::string line = text.substr(pos, eol == std::string::npos
                                                        ? std::string::npos : eol - pos);
                pos = eol == std::string::npos ? text.size() : eol + 1;
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                size_t bar = line.find('|');
                if (bar == std::string::npos) continue;
                std::string chanStr = line.substr(0, bar);
                std::wstring p = utf8ToWide(line.substr(bar + 1));
                if (p.size() > 1 && p[1] != L':' && p[0] != L'\\')
                    p = dir + p;  // relative to manifest
                int chan;
                if (chanStr == "*") chan = -1;       // map all channels from 1
                else if (chanStr == "+") chan = -2;  // next free (sequential)
                else {
                    int n = atoi(chanStr.c_str());
                    if (n < 1 || n > (int)kMaxChannels) continue;
                    chan = n - 1;
                }
                entries.push_back({chan, p});
            }
            if (entries.empty()) { err = "manifest has no usable lines"; return false; }
        }
    }

    // open decoders and assign destination channels
    int nextDst = 0;
    bool anyResample = false;
    uint64_t maxLen = 0;
    std::string firstErr;
    for (auto& e : entries) {
        int dst;
        if (e.chan >= 0)       dst = e.chan;     // explicit "N|path"
        else if (e.chan == -1) dst = 0;          // "*|path": map from channel 1
        else                   dst = nextDst;    // sequential ("+" / folder scan)
        if (dst >= (int)kMaxChannels) {
            if (e.chan == -2) break;  // sequential and full: stop opening files
            continue;
        }
        auto src = std::make_unique<SessionSource>();
        if (!src->open(e.path)) {
            if (firstErr.empty())
                firstErr = "failed to open: " + wideToUtf8(e.path);
            continue;
        }
        // sanity limits on decoder-reported properties (files are untrusted)
        if (src->srcRate < 8000 || src->srcRate > 384000 ||
            src->srcChannels > kMaxChannels) {
            if (firstErr.empty())
                firstErr = "rejected (implausible format): " + wideToUtf8(e.path);
            continue;
        }
        src->dstStart = dst;
        src->dstCount = std::min<int>((int)src->srcChannels, (int)kMaxChannels - dst);
        src->ratio = (double)src->srcRate / driverRate_;
        if (src->srcRate != (uint32_t)driverRate_) anyResample = true;
        src->displayName = baseName(wideToUtf8(e.path));
        uint64_t lenDrv = (uint64_t)std::llround(
            (double)src->srcTotalFrames * driverRate_ / (double)src->srcRate);
        maxLen = std::max(maxLen, lenDrv);
        // channel names
        if (src->dstCount == 1) {
            strncpy(names_[dst], src->displayName.c_str(), 63);
        } else if (src->dstCount == 2 && entries.size() > 1) {
            snprintf(names_[dst], 64, "%s L", src->displayName.c_str());
            snprintf(names_[dst + 1], 64, "%s R", src->displayName.c_str());
        } else {
            for (int c = 0; c < src->dstCount; c++)
                snprintf(names_[dst + c], 64, "%s %02d",
                         src->displayName.c_str(), c + 1);
        }
        nextDst = std::max(nextDst, dst + src->dstCount);
        sources_.push_back(std::move(src));
    }
    if (sources_.empty()) {
        err = firstErr.empty() ? "no sources loaded" : firstErr;
        return false;
    }

    channelCount_ = (uint32_t)nextDst;
    lengthFrames_ = maxLen;
    resampling_ = anyResample;

    ring_.assign((size_t)kRingFrames * kMaxChannels, 0.f);
    ringFrames_ = kRingFrames;
    ringHead_.store(0);
    ringTail_.store(0);
    producerPos_.store(0);
    playState_.store(0);
    seekPending_.store(false);
    blockBuf_.assign((size_t)kBlockFrames * kMaxChannels, 0.f);

    running_.store(true);
    prefetchThread_ = std::thread([this] { prefetchLoop(); });

    loaded_.store(true);
    if (!firstErr.empty()) err = firstErr;  // partial load: report but succeed
    return true;
}

void Session::unload() {
    if (running_.load()) {
        running_.store(false);
        SetEvent(wakeEvent_);
        if (prefetchThread_.joinable()) prefetchThread_.join();
    }
    EnterCriticalSection(&ringLock_);   // wait out any in-flight render()
    loaded_.store(false);
    sources_.clear();
    ring_.clear();
    ringFrames_ = 0;
    channelCount_ = 0;
    lengthFrames_ = 0;
    resampling_ = false;
    playState_.store(0);
    producerPos_.store(0);
    memset(names_, 0, sizeof(names_));
    LeaveCriticalSection(&ringLock_);
}

// --- transport (control thread) --------------------------------------------

void Session::play() {
    if (!loaded_.load()) return;
    if (producerPos_.load() >= lengthFrames_ && !seekPending_.load()) {
        // at end: rewind to loop start (or 0) first
        uint64_t a = loopEnabled_.load() ? loopAFrames_.load() : 0;
        requestFlush(a < lengthFrames_ ? a : 0);
    }
    playState_.store(1);
    SetEvent(wakeEvent_);
}

void Session::stop() {
    if (!loaded_.load()) return;
    playState_.store(0);
    uint64_t a = loopEnabled_.load() ? loopAFrames_.load() : 0;
    requestFlush(a < lengthFrames_ ? a : 0);
}

void Session::pause() {
    if (!loaded_.load()) return;
    if (playState_.load() == 1) playState_.store(2);
}

void Session::seekSeconds(double s) {
    if (!loaded_.load()) return;
    if (!std::isfinite(s) || s < 0) s = 0;  // shm values are untrusted
    if (s > 3.6e6) s = 3.6e6;               // keep the cast below in range
    uint64_t f = (uint64_t)(s * driverRate_);
    if (f > lengthFrames_) f = lengthFrames_;
    requestFlush(f);
}

void Session::setLoop(bool enabled, double aSec, double bSec) {
    // shm values are untrusted: NaN/Inf -> disabled, clamp to 1000 h
    if (!std::isfinite(aSec) || aSec < 0 || aSec > 3.6e6) aSec = 0;
    if (!std::isfinite(bSec) || bSec < 0 || bSec > 3.6e6) bSec = 0;
    uint64_t a = (uint64_t)(aSec * driverRate_);
    uint64_t b = bSec > 0 ? (uint64_t)(bSec * driverRate_) : 0;
    loopAFrames_.store(a);
    loopBFrames_.store(b);
    loopEnabled_.store(enabled);
}

void Session::setDriverRate(double rate) {
    if (rate <= 0 || rate == driverRate_) return;
    if (!loaded_.load()) { driverRate_ = rate; return; }
    // stop producer, rescale, restart at equivalent position
    double posSec = playheadSeconds();
    uint32_t state = playState_.load();
    running_.store(false);
    SetEvent(wakeEvent_);
    if (prefetchThread_.joinable()) prefetchThread_.join();

    double old = driverRate_;
    driverRate_ = rate;
    bool anyResample = false;
    uint64_t maxLen = 0;
    for (auto& s : sources_) {
        s->ratio = (double)s->srcRate / rate;
        if (s->srcRate != (uint32_t)rate) anyResample = true;
        maxLen = std::max(maxLen, (uint64_t)std::llround(
            (double)s->srcTotalFrames * rate / (double)s->srcRate));
    }
    resampling_ = anyResample;
    lengthFrames_ = maxLen;
    loopAFrames_.store((uint64_t)((double)loopAFrames_.load() * rate / old));
    uint64_t b = loopBFrames_.load();
    if (b) loopBFrames_.store((uint64_t)((double)b * rate / old));

    running_.store(true);
    prefetchThread_ = std::thread([this] { prefetchLoop(); });
    seekSeconds(posSec);
    playState_.store(state);
}

void Session::requestFlush(uint64_t driverFrame) {
    seekTarget_.store(driverFrame);
    seekPending_.store(true);
    SetEvent(wakeEvent_);
}

// --- producer ---------------------------------------------------------------

uint64_t Session::ringReadable() const {
    return ringTail_.load(std::memory_order_acquire) -
           ringHead_.load(std::memory_order_acquire);
}
uint64_t Session::ringWritable() const {
    return ringFrames_ - ringReadable();
}

void Session::seekAllSources(uint64_t driverFrame) {
    for (auto& s : sources_) s->seekToDriverFrame(driverFrame);
}

void Session::prefetchLoop() {
    bool endReached = false;
    while (running_.load()) {
        if (seekPending_.load()) {
            uint64_t target = seekTarget_.load();
            seekPending_.store(false);
            // drop everything queued: fast-forward the consumer
            ringHead_.store(ringTail_.load(), std::memory_order_release);
            seekAllSources(target);
            producerPos_.store(target);
            endReached = target >= lengthFrames_;
            continue;
        }
        if (!endReached && ringWritable() >= kBlockFrames) {
            uint64_t pos = producerPos_.load();
            // determine block boundary (loop point or end)
            uint64_t boundary = lengthFrames_;
            bool wrap = false;
            if (loopEnabled_.load()) {
                uint64_t a = loopAFrames_.load();
                uint64_t b = loopBFrames_.load();
                uint64_t effB = (b == 0 || b > lengthFrames_) ? lengthFrames_ : b;
                if (a < effB) {
                    if (pos >= effB) {  // jumped past loop end: wrap now
                        seekAllSources(a);
                        producerPos_.store(a);
                        continue;
                    }
                    boundary = effB;
                    wrap = true;
                }
            }
            if (pos >= boundary) {
                if (wrap) {
                    uint64_t a = loopAFrames_.load();
                    seekAllSources(a);
                    producerPos_.store(a);
                    continue;
                }
                endReached = true;
                continue;
            }
            uint32_t frames = (uint32_t)std::min<uint64_t>(kBlockFrames, boundary - pos);
            std::memset(blockBuf_.data(), 0,
                        (size_t)frames * kMaxChannels * sizeof(float));
            for (auto& s : sources_) s->produce(blockBuf_.data(), frames);
            // copy into ring (SPSC: only we move tail)
            uint64_t tail = ringTail_.load(std::memory_order_relaxed);
            for (uint32_t f = 0; f < frames; f++) {
                size_t slot = (size_t)((tail + f) % ringFrames_) * kMaxChannels;
                std::memcpy(&ring_[slot], &blockBuf_[(size_t)f * kMaxChannels],
                            kMaxChannels * sizeof(float));
            }
            ringTail_.store(tail + frames, std::memory_order_release);
            producerPos_.store(pos + frames);
        } else {
            if (endReached && (seekPending_.load() ||
                               producerPos_.load() < lengthFrames_))
                endReached = false;
            if (endReached && ringReadable() == 0 && playState_.load() == 1)
                playState_.store(0);  // drained past the end: auto-stop
            WaitForSingleObject(wakeEvent_, 20);
        }
    }
}

// --- consumer (ASIO clock thread) -------------------------------------------

void Session::render(float* dst, uint32_t frames) {
    std::memset(dst, 0, (size_t)frames * kMaxChannels * sizeof(float));
    if (!TryEnterCriticalSection(&ringLock_)) return;  // unloading: silence
    if (loaded_.load() && ringFrames_ && playState_.load() == 1) {
        uint64_t head = ringHead_.load(std::memory_order_relaxed);
        uint64_t tail = ringTail_.load(std::memory_order_acquire);
        uint64_t readable = tail - head;
        uint32_t n = (uint32_t)std::min<uint64_t>(frames, readable);
        for (uint32_t f = 0; f < n; f++) {
            size_t slot = (size_t)((head + f) % ringFrames_) * kMaxChannels;
            std::memcpy(&dst[(size_t)f * kMaxChannels], &ring_[slot],
                        kMaxChannels * sizeof(float));
        }
        ringHead_.store(head + n, std::memory_order_release);
        SetEvent(wakeEvent_);
    }
    LeaveCriticalSection(&ringLock_);
}
