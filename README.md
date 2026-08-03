# X-USB Multitrack Simulator

A **virtual 32-channel ASIO driver** for practicing live mixing without the console.
It appears in REAPER (or any ASIO DAW) as an audio device called **"X-USB Simulator"**
with 32 inputs and 32 outputs — no hardware needed. Load a pre-recorded multitrack
session in the control app and it streams into the DAW's inputs **in real time**,
exactly like a live recording from an X32/X-USB. Whatever the DAW plays to outputs
1–2 is monitored on your default Windows speakers/headphones.

```
┌───────────── REAPER ─────────────┐        ┌── XUSB Sim Control app ──┐
│  ASIO device: "X-USB Simulator"  │        │  session picker, mapping │
│  32 in  <== session playback  <──┼─ shm ──┤  play/stop/seek, loop,   │
│  32 out ==> speakers (WASAPI)    │        │  A/B, meters, auto-play  │
└──────────────────────────────────┘        └──────────────────────────┘
```

Requirements: 64-bit Windows 10/11 and a 64-bit ASIO DAW. Nothing else — the
installer ships everything (no Python, no compilers, no runtimes).

## Install

### Option A — installer (recommended, no tools needed)

Run **`dist\XUSB-Simulator-Setup.exe`** (one UAC prompt). It installs the driver
and the control app into Program Files, registers the ASIO driver, and adds
Start-Menu shortcuts. Uninstall from Windows "Apps" as usual — it unregisters
the driver and leaves the real X-USB driver untouched. No Python or compiler
required on the target machine.

> The bundled control app is an unsigned PyInstaller one-file exe, which some
> antivirus products flag as "unknown". That is a false positive inherent to
> unsigned single-file bundles; code-signing would remove it.

### Option B — portable (no installer)

Unzip **`dist\XUSB-Simulator-Portable.zip`** anywhere and run
**`REGISTER-DRIVER.bat`** once (asks for admin). `XUSB-Sim-Control.exe` in the
same folder is the control app. Remove with `UNREGISTER-DRIVER.bat`. Don't
move or delete the folder while the driver is registered.

### Option C — build from source (developers)

1. **Fetch the ASIO SDK headers** (not in the repo — Steinberg's license
   forbids redistributing them), then **build** (MinGW-w64 + CMake):

   ```
   powershell -ExecutionPolicy Bypass -File scripts\fetch_deps.ps1
   cmake -G "MinGW Makefiles" -B build -DCMAKE_BUILD_TYPE=Release
   cmake --build build -j
   ```

2. **Register the freshly built DLL** for development (one UAC prompt):

   ```
   powershell -ExecutionPolicy Bypass -File scripts\install.ps1
   ```

   This registers the DLL *in place* from `build\` — fine for development,
   but end users should get the installer instead (it keeps the DLL in an
   admin-protected folder). Remove with `scripts\uninstall.ps1`.

3. **Repackage** (optional):

   ```
   python -m pip install pyinstaller
   python -m PyInstaller --onefile --windowed --name XUSB-Sim-Control --distpath dist control\xusb_sim_control.py
   ISCC.exe installer\xusb_simulator.iss
   ```

   The first command produces `dist\XUSB-Sim-Control.exe`; the second
   (Inno Setup 6) produces `dist\XUSB-Simulator-Setup.exe`.

Whichever option you used, the real X-USB driver is never touched — both can
be installed side by side and you switch between them in the DAW's preferences.

## DAW setup (REAPER)

Preferences → Audio → Device → Audio system **ASIO** → ASIO Driver
**X-USB Simulator**. Enable inputs 1–32 and outputs 1–2. Insert 32 tracks
(Track menu → *Insert multiple tracks*), assign inputs 1–32 (right-click a
record-arm button → *Assign inputs sequentially*), arm, and record. Any other
ASIO DAW works the same way — pick the device, enable the inputs.

## Use

Start the control app (the DAW can be running already — the driver picks up
commands live): launch **XUSB Sim Control** from the Start Menu (installer) or
run `dist\XUSB-Sim-Control.exe`. From source:

```
python control\xusb_sim_control.py
```

- **Open Folder…** — a folder of per-channel files (`01_Kick.wav`, `02_Snare.wav`, …).
  WAV / FLAC / MP3 mix freely; mono files take one channel, stereo files two.
  Natural filename order = channel order; reorder with ▲/▼ before pressing **Load**.
- **Open File…** — a single interleaved multichannel WAV (e.g. an X-Live recording),
  or a hand-written manifest (`.txt`, lines of `channel|path`, `+|path`, `*|path`).
- **Load**, then **▶ Play** — the tracks stream into the DAW's inputs as if the
  console were live. Spacebar = play/pause.
- **Loop / Set A / Set B** — loop the whole session or just a section (practice one
  chorus over and over). **Auto-play** starts playback whenever the DAW starts the
  audio engine.
- Channel names from your file names appear as the ASIO input names in REAPER
  (visible after the device is [re]opened) and in the app's list.
- Per-folder settings (order, loop, auto-play) are saved next to the session in
  `_xusbsim_session.json` and restored automatically. The driver also remembers the
  last session and reloads it when the DAW opens the device.

Notes:

- The driver runs at 44.1/48/88.2/96 kHz. If the session's rate differs, it is
  resampled on the fly and the app shows a warning (fine for practice; for exact
  playback match the DAW rate to the session).
- 32-bit int samples (`ASIOSTInt32LSB`), buffer sizes 64–2048 (default 256).
- With no session loaded/playing, all 32 inputs are live but silent.

## Verify without a DAW

```
python tools\make_test_session.py --out %TEMP%\ts
build\asio_host_test.exe --dll build\x_usb_sim_asio.dll --session %TEMP%\ts --seconds 6 --outdir %TEMP%\cap
python tools\verify_capture.py %TEMP%\cap
```

The test host loads the DLL directly (no registration needed), runs a full ASIO
cycle, records the 32 inputs to WAVs and checks timing; the verifier confirms each
channel carries the right tone at the right level. (This is a developer check —
the two Python scripts need a Python install; end users never need this.)

See **[ARCHITECTURE.md](ARCHITECTURE.md)** for how everything works internally
(threads, ring buffers, the shared-memory protocol, design rationale) and
**[SECURITY.md](SECURITY.md)** for the threat model and hardening notes.

## Layout

- `driver/` — the ASIO driver DLL: COM glue ([com_glue.cpp](driver/com_glue.cpp)),
  IASIO implementation + clock thread ([asio_driver.cpp](driver/asio_driver.cpp)),
  playback engine ([session.cpp](driver/session.cpp)), WASAPI monitoring
  ([monitor_wasapi.cpp](driver/monitor_wasapi.cpp)), shared-memory protocol
  ([shm_protocol.h](driver/shm_protocol.h)).
- `control/` — the control app source (tkinter; shipped as a PyInstaller exe).
- `tools/` — headless test host, test-session generator, capture verifier.
- `installer/` — Inno Setup script and the portable-zip batch files.
- `scripts/` — developer register/unregister scripts for in-place builds.
- `dist/` — build outputs: `XUSB-Simulator-Setup.exe` (installer),
  `XUSB-Sim-Control.exe` (portable control app), `XUSB-Simulator-Portable.zip`.
- `third_party/` — Steinberg ASIO SDK headers (fetched, not redistributed) and
  the public-domain dr_libs decoders.

## Troubleshooting

- **Driver not listed in REAPER** — re-run the installer (or
  `REGISTER-DRIVER.bat` / `scripts\install.ps1`, matching how you installed);
  check `HKLM\SOFTWARE\ASIO\X-USB Simulator` exists. Restart the DAW — it
  scans the list at startup.
- **Windows SmartScreen / antivirus warns about the exe** — expected for
  unsigned, freshly built binaries ("More info" → "Run anyway"). See the note
  under Install.
- **Control app says "Driver not active"** — the driver only runs while a DAW has
  the device open. Start REAPER (with X-USB Simulator selected) first.
- **No sound on speakers** — the DAW must send audio to outputs **1–2**; the
  monitor follows the *default* Windows output device.
- **Channel names show "In NN"** — names refresh when the DAW reopens the device
  (REAPER: toggle the device in Preferences, or restart REAPER after loading).
