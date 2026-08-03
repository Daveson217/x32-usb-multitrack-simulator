# X-USB Simulator — Architecture

How the virtual 32-channel ASIO driver works, piece by piece, and how the
pieces talk to each other.

## 1. The big picture

The project simulates a Behringer X-USB (X32 USB expansion card) audio
interface without any hardware. It has **two processes** and **one shared
contract** between them:

```
════════════════ DAW process (REAPER etc.) ═══════════════   ═══ Control app process ═══

 REAPER audio engine                                          XUSB-Sim-Control.exe
   │  ASIO API calls (init, createBuffers, start, ...)          (or xusb_sim_control.py)
   ▼                                                                    │
 ┌─────────────────── x_usb_sim_asio.dll ─────────────────┐             │
 │                                                         │            │
 │  com_glue.cpp      COM class factory + registration     │            │
 │  asio_driver.cpp   IASIO implementation                 │            │
 │    ├── clock thread     "hardware" pacing, buffer swap  │            │
 │    ├── control thread   command polling, status         │◄──────────┘
 │    │                                                    │   shared memory
 │  session.cpp       playback engine                      │   Local\XUSBSimShm
 │    ├── prefetch thread  disk → ring buffer              │   (3560-byte struct)
 │  monitor_wasapi.cpp                                     │
 │    └── monitor thread   outputs 1-2 → speakers          │
 └─────────────────────────────────────────────────────────┘
        ▲                          │
        │ reads                    ▼ plays
   session files             default Windows
   (wav/flac/mp3,            output device
    manifest, json)          (WASAPI shared)
```

Key fact that makes the whole thing possible: **an ASIO "driver" on Windows is
not a kernel driver.** It is a plain user-mode COM DLL listed under
`HKLM\SOFTWARE\ASIO`. The DAW reads that registry list, `CoCreateInstance`s
the chosen driver's CLSID, and from then on calls C++ virtual methods on the
`IASIO` interface — all inside the DAW's own process. So a DLL that *pretends*
to be an audio interface is indistinguishable from a real one as far as the
DAW is concerned.

## 2. Component by component

### 2.1 COM glue and discovery ([driver/com_glue.cpp](driver/com_glue.cpp))

Registration (`DllRegisterServer`, invoked by `regsvr32` or the installer)
writes two registry areas:

- `HKLM\Software\Classes\CLSID\{7A5C3E10-…}\InprocServer32` → path to the DLL,
  so COM can load it;
- `HKLM\SOFTWARE\ASIO\X-USB Simulator` → the CLSID, so ASIO hosts list it as a
  device.

At runtime the DAW calls `DllGetClassObject` → `IClassFactory::CreateInstance`
→ one `XUsbSimDriver` object. One ASIO quirk handled here: hosts pass the
**driver's own CLSID as the interface IID**, so `QueryInterface` accepts that
CLSID in addition to `IID_IUnknown`.

### 2.2 The ASIO driver core ([driver/asio_driver.cpp](driver/asio_driver.cpp))

`XUsbSimDriver` implements the `IASIO` interface (Steinberg SDK headers,
`third_party/ASIOSDK`). What it reports to the host:

| Property | Value |
|---|---|
| Channels | 32 in / 32 out |
| Sample rates | 44.1 / 48 / 88.2 / 96 kHz |
| Buffer sizes | 64–2048 frames, preferred 256, powers of two |
| Sample format | `ASIOSTInt32LSB` (32-bit int, little-endian) |
| Input names | taken from the loaded session's file names (falls back to "In NN") |

**Buffer model.** In `createBuffers` the host says which channels it wants and
the buffer size; the driver allocates the classic ASIO **double buffer** (two
halves per channel) and hands the pointers back. From then on the driver and
host ping-pong: while the host processes half `A`, the driver fills half `B`.

**The clock thread — the heart of the simulation.** Real interfaces interrupt
the CPU when the converter finishes a buffer. Here, a `TIME_CRITICAL` thread
(boosted further via MMCSS "Pro Audio") plays that role. Per cycle:

1. `session_.render()` — pull one buffer of 32-channel float audio from the
   playback engine (silence if nothing is playing). Never blocks, never
   touches disk.
2. Update per-channel peak values (for the control app's meters).
3. Convert float → int32 into the host's input buffers for the current half.
4. Call the host's `bufferSwitch` (or `bufferSwitchTimeInfo` with sample
   position + system time, if the host opted in) — this is the moment REAPER
   "receives" the audio and records it.
5. After the callback returns, read what the host wrote to **outputs 1–2** and
   push it to the monitor.
6. Publish playhead/peaks/heartbeat to shared memory.
7. Sleep until the next buffer boundary using a high-resolution waitable
   timer, paced by `QueryPerformanceCounter` with an **absolute** schedule
   (`next += period`), so timing errors never accumulate — measured jitter is
   ~5.34 ms average against a 5.33 ms ideal at 256/48k.

Because REAPER records whatever arrives in step 3-4, and step 1 is fed by a
buffered, lossless pipeline, the recorded audio is sample-accurate even if the
monitoring path glitches.

### 2.3 The session playback engine ([driver/session.cpp](driver/session.cpp))

Turns "a folder of stems / an X-Live multichannel file / a manifest" into a
steady stream of 32-channel float frames.

**Inputs it accepts** (all resolved in `Session::load`):

- **Directory** — scans `*.wav/*.flac/*.mp3/*.w64/*.rf64`, natural-sorts the
  names (`2` before `10`), assigns channels sequentially; mono file → 1
  channel, stereo → 2.
- **Single audio file** — all its channels map to inputs 1..N (X-Live style).
- **Manifest** (`.txt`, written by the control app or by hand) — lines of
  `N|path` (explicit channel), `+|path` (next free), `*|path` (map all).

Decoding uses the public-domain **dr_libs** single-header decoders (`dr_wav`,
`dr_flac`, `dr_mp3`), all normalized to float32. Decoder-reported properties
are sanity-checked (8 kHz–384 kHz, ≤32 channels) because files are untrusted.

**The pipeline is a classic producer/consumer:**

```
 disk ──► prefetch thread ──► SPSC ring buffer ──► render() ◄── clock thread
          (decode, resample,   32768 frames ×          (memcpy out,
           map to 32 ch,        32 ch float,            lock-free)
           loop/seek logic)     ~0.68 s @ 48k)
```

- The **prefetch thread** owns the decoders. It produces 1024-frame blocks:
  zeroes the block, lets each source write its channels (with per-source
  linear-interpolation resampling when file rate ≠ driver rate), and copies
  the block into the ring. It alone handles seeks, loop wraps (whole-session
  or A/B region), and end-of-session.
- The **ring** uses monotonic 64-bit head/tail atomics (acquire/release) — the
  standard single-producer/single-consumer scheme, safe without locks. Seeking
  never resets indices (that would race the consumer); instead the producer
  fast-forwards the consumer (`head = tail`) and refills with post-seek audio.
- `render()` (clock thread) only memcpys frames out of the ring. A
  try-entered critical section protects against the one dangerous overlap —
  `unload()` freeing memory mid-render — by making render fall back to
  silence for that single buffer instead of blocking.

Because the producer pre-fills whether or not playback is running, pressing
Play starts instantly, and the pipeline absorbs disk hiccups up to ~0.7 s.

### 2.4 Monitoring ([driver/monitor_wasapi.cpp](driver/monitor_wasapi.cpp))

So the engineer can *hear* the mix: whatever the DAW writes to ASIO outputs
1–2 is converted to float and pushed into a second small SPSC ring; a
dedicated thread renders that ring to the **default Windows output device**
via WASAPI shared mode (event-driven).

Two clocks are involved — the driver's QPC clock and the sound card's own
clock — and they drift. The monitor absorbs drift by design: linear-resampling
between the ASIO rate and the device mix rate, dropping ring content if it
backs up past 75%, and emitting silence on underrun. Any correction is audible
at worst as a tiny blip **in the speakers only** — the recorded path (§2.2)
is upstream of it and unaffected. If the device disappears (default device
change, unplug), the thread tears down and retries once a second.

### 2.5 The shared-memory control surface ([driver/shm_protocol.h](driver/shm_protocol.h))

The driver lives inside the DAW; the control app is a separate process. They
meet in a **3560-byte named shared-memory block** (`Local\XUSBSimShm`) with a
fixed C layout mirrored byte-for-byte by the Python side:

```
┌─ header ──────┐  magic 'XUSB', version
├─ command area ┤  written by the control app:
│               │    cmdSeq / cmdAck handshake, command id,
│               │    manifest path (utf-8), seek target
│               │  live settings (no handshake, re-read continuously):
│               │    loop on/off, loop A/B, auto-play
├─ status area ─┤  written by the driver:
│               │    heartbeat, engine running, session loaded,
│               │    play state, channels, warnings, sample rate,
│               │    length, playhead, 32 peak values,
│               │    32 channel names, last load error
└───────────────┘
```

- **Commands** use a sequence/ack pair: the app fills the fields, then bumps
  `cmdSeq`; the driver's control thread (50 ms poll) sees `cmdSeq != cmdAck`,
  copies the fields out, acks, and executes (load/play/stop/pause/seek/unload).
- **Live settings** (loop, auto-play) skip the handshake — the driver simply
  re-applies them every tick, so toggling loop mid-playback is instant.
- **Status** flows the other way continuously; `heartbeat` increments let the
  app detect whether a driver instance is alive at all ("Driver not active"
  banner when the DAW isn't running).
- Either side may start first: both use *create-or-open* semantics, and the
  driver discards any commands queued before it existed.

Everything crossing this boundary is treated as untrusted (see
[SECURITY.md](SECURITY.md)): NaN/range checks on doubles, forced NUL
termination on strings, unknown commands ignored.

Two consumers use this surface: the tkinter control app, and the headless test
host (§2.7) — which is exactly the point of putting the contract in shared
memory rather than inside the GUI.

### 2.6 The control app ([control/xusb_sim_control.py](control/xusb_sim_control.py))

A single-file tkinter app (shipped as a PyInstaller one-file exe so end users
need no Python). It is deliberately **stateless about audio** — it never
touches the audio files' contents. It:

- lets the user pick a session folder/file, shows the channel list, and lets
  them reorder/remove entries (▲/▼/✕);
- on **Load**, writes a manifest (`_xusbsim_manifest.txt`, `+|path` lines in
  the chosen order) into the session folder and sends a load command with the
  manifest path — so the *driver* does all parsing and decoding;
- drives the transport (play/pause/stop/seek slider/spacebar) and loop A/B by
  writing commands and live settings;
- polls the status area at ~30 Hz to draw the time display, the 32-channel
  peak meter bridge, warnings (resampling, load errors), and the heartbeat-
  based driver status;
- persists per-session settings (file order, loop, auto-play) in
  `_xusbsim_session.json` next to the audio, and a recent-sessions list in
  `%APPDATA%\XUSBSim\recent.json`.

### 2.7 Test tooling ([tools/](tools))

The driver is guest code inside someone's DAW, so it must be provable without
a DAW:

- **`asio_host_test.cpp`** — a miniature ASIO host. It loads the DLL
  *directly* (`LoadLibrary` + `DllGetClassObject`, no registration or COM
  activation needed), runs the full lifecycle, optionally loads and plays a
  session through the same shared-memory surface the GUI uses, captures all
  32 inputs to WAV files, and checks callback timing statistics.
- **`make_test_session.py`** — generates a deterministic session: channel N
  carries a sine at 110·N Hz at −9 dBFS, as 32 mono WAVs and as one
  interleaved 32-channel WAV.
- **`verify_capture.py`** — analyzes the captured WAVs: per channel it trims
  silence, estimates frequency from zero crossings and level from RMS, and
  asserts they match channel N's expected tone. This closes the loop:
  *generated file → decoder → ring → clock thread → host buffers → capture →
  analysis*, proving channel order, content, level, and timing end-to-end.

### 2.8 Packaging ([installer/](installer), `dist/`)

- **PyInstaller** bundles the control app into `XUSB-Sim-Control.exe`.
- **Inno Setup** (`installer/xusb_simulator.iss`) produces
  `XUSB-Simulator-Setup.exe`: installs DLL + control exe to Program Files
  (admin-only location — a deliberate security choice, see SECURITY.md),
  runs `regsvr32` silently, creates shortcuts, and unregisters on uninstall.
- A **portable zip** carries the exe, the DLL and register/unregister batch
  scripts for machines where an installer is unwanted.

## 3. Threading model (driver side)

| Thread | Created | Owns | Talks to |
|---|---|---|---|
| Host threads (DAW) | by the DAW | ASIO entry points | guarded by `stateMu_`; session ops via `sessionOpMu_` |
| Control thread | `init()` | shared memory, command dispatch, registry persistence | Session (under `sessionOpMu_`), status fields |
| Clock thread | `start()` / `stop()` | host buffers, peaks, sample position | Session ring (lock-free read), monitor ring (lock-free write), fast status fields |
| Prefetch thread | session load/unload | decoders, resamplers, ring writes | ring atomics, wake event |
| Monitor thread | `start()` / `stop()` | all WASAPI objects | monitor ring (lock-free read) |

Rule of thumb enforced throughout: **the clock thread never blocks and never
does I/O**; everything slow (disk, decoding, WASAPI setup, registry) happens
on the other threads, connected by lock-free rings.

## 4. Two walkthroughs

**"REAPER opens the device":** REAPER reads `HKLM\SOFTWARE\ASIO`, creates the
driver via COM, calls `init()` → the control thread starts, maps shared
memory, and auto-loads the last session from `HKCU\Software\X-USB Simulator`
(so channel names are already correct when REAPER queries them). REAPER then
negotiates rate/buffers (`createBuffers`) and calls `start()` → the clock
thread begins delivering buffers (silence until playback), and the monitor
thread opens the default output device.

**"The engineer presses Play":** the control app writes `CMD_PLAY` + bumps
`cmdSeq` → within 50 ms the driver's control thread acks and calls
`session_.play()` → the ring is already pre-filled, so the very next clock
cycle's `render()` returns session audio → it lands in REAPER's input buffers
at the next `bufferSwitch`, indistinguishable from a live console feed →
REAPER's armed tracks record it; its master bus output comes back through
outputs 1–2 → monitor thread → speakers. Meanwhile playhead and peaks flow
back through shared memory and the app's meters move.

## 5. Design decisions worth knowing

- **Why a real ASIO driver instead of a REAPER extension?** Works in *any*
  ASIO DAW, and exercises the exact code path (device selection, input
  arming, monitoring) the engineer will use with the real console.
- **Why the driver decodes, not the app?** The audio must originate inside
  the DAW process to be a real-time input; shipping PCM over IPC at 32×48k
  would just recreate an audio driver badly. Sending a manifest path is the
  minimal, robust contract.
- **Why int32 samples?** `ASIOSTInt32LSB` is universally supported by hosts
  and matches what the real X-USB reports.
- **Why polling (50 ms) instead of events for commands?** Transport commands
  are human-initiated; 50 ms is imperceptible, and polling keeps the protocol
  crash-proof (no orphaned handles or missed signals if either side dies).
- **Why separate rings for playback and monitoring?** The recorded path must
  be lossless; the audible path must be drift-tolerant. Coupling them would
  force one requirement onto the other. Separation is why monitor glitches
  can never corrupt a recording.
