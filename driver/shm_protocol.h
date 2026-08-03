// Shared-memory control protocol between the X-USB Simulator ASIO driver
// (which lives inside the DAW process) and external controllers (the tkinter
// control app, the test host). The Python side mirrors these offsets in
// control/xusb_sim_control.py -- keep both in sync and bump XUSB_SHM_VERSION
// on any layout change.
#pragma once
#include <cstdint>

#define XUSB_SHM_NAME   "Local\\XUSBSimShm"
#define XUSB_SHM_MAGIC  0x58555342u  // 'XUSB'
#define XUSB_SHM_VERSION 1u

// commands (control app -> driver)
enum XUsbCommand : uint32_t {
    XUSB_CMD_NONE = 0,
    XUSB_CMD_LOAD = 1,   // manifestPath: session folder, audio file, or manifest file
    XUSB_CMD_PLAY = 2,
    XUSB_CMD_STOP = 3,   // stop and rewind to loop start (or 0)
    XUSB_CMD_PAUSE = 4,
    XUSB_CMD_SEEK = 5,   // seekSeconds
    XUSB_CMD_UNLOAD = 6,
};

// playState values
enum XUsbPlayState : uint32_t {
    XUSB_STATE_STOPPED = 0,
    XUSB_STATE_PLAYING = 1,
    XUSB_STATE_PAUSED  = 2,
};

// warningFlags bits
#define XUSB_WARN_RESAMPLING 0x1u  // session rate != driver rate, linear resampling
#define XUSB_WARN_LOAD_ERROR 0x2u  // last load failed, see loadError

#pragma pack(push, 4)
struct XUsbSimShm {
    // -- header ------------------------------------------------ offset 0
    uint32_t magic;              // 0
    uint32_t version;            // 4
    // -- command area (written by controller) ------------------
    uint32_t cmdSeq;             // 8   bump AFTER filling the fields below
    uint32_t cmdAck;             // 12  driver sets = cmdSeq when handled
    uint32_t command;            // 16  XUsbCommand
    uint32_t reserved0;          // 20
    char     manifestPath[1024]; // 24  utf-8, NUL terminated
    double   seekSeconds;        // 1048
    // live settings, driver re-reads continuously (no cmdSeq needed)
    uint32_t loopEnabled;        // 1056
    uint32_t autoPlay;           // 1060  start playback when DAW starts the engine
    double   loopA;              // 1064  seconds
    double   loopB;              // 1072  seconds; <= 0 means "end of session"
    // -- status area (written by driver) -----------------------
    uint32_t heartbeat;          // 1080  increments while driver is alive
    uint32_t engineRunning;      // 1084  ASIO start()ed by the DAW
    uint32_t sessionLoaded;      // 1088
    uint32_t playState;          // 1092  XUsbPlayState
    uint32_t sessionChannels;    // 1096
    uint32_t warningFlags;       // 1100
    double   sampleRate;         // 1104  driver rate
    double   sessionLenSeconds;  // 1112
    double   playheadSeconds;    // 1120
    float    peaks[32];          // 1128  linear peak 0..1 per channel
    char     channelNames[32][64]; // 1256
    char     loadError[256];     // 3304
};                               // total 3560
#pragma pack(pop)

static_assert(sizeof(XUsbSimShm) == 3560, "shm layout changed - update python side");
